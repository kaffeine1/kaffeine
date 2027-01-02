#!/usr/bin/env python3
"""Check the chips of a library: how one is opened, lent memory, told the time and closed."""
# Copyright (C) 2026-2027, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - the developer selects a test compiler
import sys
import tempfile

sys.dont_write_bytecode = True
from run_chipset_bus import INPUT_GUARDS, device_methods, sections

HERE = Path(__file__).resolve().parent


def run(args, output):
    root = args.source_root.resolve()
    bridge = root / 'rom/m68kemu'
    moira = bridge / 'm68kemu_moira.cpp'
    output.mkdir(parents=True, exist_ok=True)
    definitions = [line for line in moira.read_text().splitlines()
                   if line.startswith(('#define SENTINEL_ADDR ', '#define NEST_SENTINEL '))]
    if len(definitions) != 2:
        raise ValueError('Could not extract both CPU return sentinel definitions')
    (output / 'chips_methods.inc').write_text('\n'.join(definitions) + '\n' + device_methods(
        moira, 'taskRemoved chipsTime chipsBeforeWrite execute customRead16 customWrite16'
        ' read8 read16 write8 write16' + INPUT_GUARDS, chips_time=True))
    # Everything but the call into the library, which the fixture answers.
    library = (bridge / 'm68kemu_chips.c').read_text()
    (output / 'chips_library.inc').write_text(
        library[library.index("/* CPU cycles in one of the chips' clocks"):])
    # The Copper lists of the program's Views, all after the includes
    view = (bridge / 'm68kemu_chipsview.c').read_text()
    graphics = ''.join((root / 'compiler/include/graphics' / name).read_text(encoding='latin-1')
                       for name in ('copper.h', 'view.h'))
    constants = [re.search(r'(?m)^#define[ \t]+' + name + r'\b[^\n]*', graphics)[0] + '\n' for name in (
        'COPPER_MOVE', 'COPPER_WAIT', 'CPRNXTBUF', 'MCOP_OK', 'MCOP_NO_MEM', 'MCOP_NOP',
        'PFBA', 'DUALPF', 'HAM', 'VP_HIDE', 'HIRES')]
    (output / 'chips_view.inc').write_text(''.join(constants) + view[view.index("/* The program's structures */"):])
    (output / 'chips_launch.inc').write_text(
        sections(bridge / 'm68kemu_run.c', 'm68k_chipset_select'))
    (output / 'chips_engine.inc').write_text(
        sections(bridge / 'm68kemu_engine.c', 'eng_select'))
    if args.prepare_only:
        print(f'Prepared chips library fixture in {output}')
        return 0

    binary = output / 'test_chips_library'
    command = shlex.split(args.cxx) + [
        '-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-g',
        '-I' + str(output), '-I' + str(HERE), '-I' + str(HERE.parent / 'stubs'), '-I' + str(bridge),
        '-idirafter', str(root / 'compiler/include'),
        str(HERE / 'test_chips_library.cpp'), '-o', str(binary),
    ]
    if args.sanitize:
        command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    subprocess.run(command, check=True)  # nosec B603
    return subprocess.run([binary], timeout=15).returncode  # nosec B603


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path, default=HERE.parents[4])
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--prepare-only', action='store_true')
    args = parser.parse_args()
    if args.prepare_only and args.build_dir is None:
        parser.error('--prepare-only requires --build-dir')
    if args.build_dir:
        return run(args, args.build_dir.resolve())
    with tempfile.TemporaryDirectory(prefix='m68kemu-chips-library-') as scratch:
        return run(args, Path(scratch))


if __name__ == '__main__':
    raise SystemExit(main())
