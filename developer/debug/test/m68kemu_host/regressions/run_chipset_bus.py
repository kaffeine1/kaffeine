#!/usr/bin/env python3
"""Check the chipset bus trace and custom control register behavior."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.
# Author: Michele Dipace (@kaffeine1)

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - the developer selects a test compiler
import sys
import tempfile

sys.dont_write_bytecode = True
from run_memory_bounds import extract_function

HERE = Path(__file__).resolve().parent
BRIDGE = Path('rom/m68kemu')
INPUT_GUARDS = ' inputBlocksChipset inputBlocksPlaneWrite'


def sections(path, names):
    return ''.join(extract_function(path, name) for name in names.split())


def device_methods(path, names):
    # These fixtures call the bus methods directly and never stack CPU frames.
    return sections(path, names).replace(
        '        if (trap_frame_blocked)\n            return;\n', '\n\n')


def between(path, start, end):
    source = path.read_text()
    start_at = source.index(start)
    return source[start_at:source.index(end, start_at)]


def prepare(root, output):
    output.mkdir(parents=True, exist_ok=True)
    bridge = root / BRIDGE
    moira = bridge / 'm68kemu_moira.cpp'
    thunks = bridge / 'm68kemu_thunks.c'
    constants = [line for line in moira.read_text().splitlines()
                 if re.match(r'^#define (NEST_SENTINEL|SENTINEL_ADDR)\s', line)]
    assert len(constants) == 2
    (output / 'constants.inc').write_text('\n'.join(constants) + '\n')
    methods = 'taskRemoved customRead16 customWrite16 read8 read16 write8 write16'
    methods += INPUT_GUARDS + ' didJumpToVector stepChipsetIRQ pollChipsetIRQ'
    (output / 'methods.inc').write_text(device_methods(moira, methods))
    (output / 'irq_stub.inc').write_text(sections(moira, 'install_chipset_irq'))
    (output / 'wait_irqs.inc').write_text(sections(moira, 'M68KEmu_ServiceWaitIRQs'))
    (output / 'engine.inc').write_text(sections(moira, 'M68KEmu_EngineRead M68KEmu_EngineWrite'))
    thunk_code = sections(thunks, 'cia_vector thunk_exec_SetIntVector thunk_exec_AddIntServer '
                                  'thunk_exec_RemIntServer thunk_exec_Cause ciaa_AddICRVector '
                                  'ciaa_RemICRVector ciaa_AbleICR ciab_AddICRVector ciab_AbleICR '
                                  'ciaa_SetICR ciab_SetICR')
    # Keep the actual Exec table offsets and function names.
    exec_table = between(thunks, 'const struct M68KThunkEntry m68kemu_thunks_exec[]', 'const ULONG m68kemu_thunks_exec_count')
    entries = re.findall(r'^[ \t]*(\{ (?:162|168|174), \w+ \},)$', exec_table, re.M)
    if len(entries) != 3:
        raise ValueError('The Exec table must hold the three interrupt vector entries')
    thunk_code += '\nstatic const struct M68KThunkEntry irq_thunks[] = {\n'
    thunk_code += '\n'.join('    ' + entry for entry in entries)
    thunk_code += '\n    { 0, nullptr }\n};\n'
    (output / 'thunks.inc').write_text(thunk_code)
    (output / 'chipset.inc').write_text('#include "m68kemu_chipset.c"\n')


def run(args, output, dma_enable=False):
    root = args.source_root.resolve()
    prepare(root, output)
    if args.prepare_only:
        print(f'Prepared chipset bus fixture in {output}')
        return 0

    executable = output / 'test_chipset_bus'
    command = shlex.split(args.cxx) + [
        '-std=c++20', '-Wall', '-Wextra', '-Werror',
        '-Wno-unused-parameter', '-Wno-unused-function', '-g', '-pthread',
        '-I' + str(output), '-I' + str(HERE.parent / 'stubs'),
        '-I' + str(root / BRIDGE), '-idirafter', str(root / 'compiler/include'),
        str(HERE / 'test_chipset_bus.cpp'), '-o', str(executable),
    ]
    if args.sanitize:
        command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    subprocess.run(command, check=True)  # nosec B603
    test = [str(executable)]
    if dma_enable:
        test.append('dma-enable')
    elif args.paula_only:
        test.append('paula')
    return subprocess.run(test, timeout=15).returncode  # nosec B603


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path, default=HERE.parents[4])
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--paula-only', action='store_true',
                        help='run the Paula I/O cases only')
    parser.add_argument('--prepare-only', action='store_true')
    args = parser.parse_args()
    if args.prepare_only and args.build_dir is None:
        parser.error('--prepare-only requires --build-dir')
    if args.build_dir:
        return run(args, args.build_dir.resolve())
    with tempfile.TemporaryDirectory(prefix='m68kemu-chipset-') as scratch:
        return run(args, Path(scratch))


if __name__ == '__main__':
    raise SystemExit(main())
