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
from device_commands import device_commands
from run_memory_bounds import extract_function

HERE = Path(__file__).resolve().parent
BRIDGE = Path('rom/m68kemu')
INPUT_GUARDS = ' inputBlocksChipset inputBlocksPlaneWrite'


def sections(path, names):
    return ''.join(extract_function(path, name) for name in names.split())


# What the bus methods do for chips that keep the program's time
# (m68kemu_chips.c); run_chips_library.py checks it.
CHIPS_TIME = (
    '        if (m68k_chipset_mapped(addr))\n            chipsTime();\n',
    '        chipsTime();\n',
    '        chipsBeforeWrite(addr);\n',
)


def device_methods(path, names, chips_time=False):
    # These fixtures call the bus methods directly and never stack CPU frames.
    methods = sections(path, names).replace(
        '        if (trap_frame_blocked)\n            return;\n', '\n\n')
    if not chips_time:
        # Their program has m68kemu's own chips, on the host's clock.
        for line in CHIPS_TIME:
            if line not in methods and ('read8' in names or 'write8' in names):
                raise ValueError(f'{path}: the bus methods no longer tell the chips the time: {line!r}')
            methods = methods.replace(line, '')
    return methods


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
                                  'thunk_exec_RemIntServer exec_cause thunk_exec_Cause ciaa_AddICRVector '
                                  'ciaa_RemICRVector ciaa_AbleICR ciab_AddICRVector ciab_AbleICR '
                                  'ciaa_SetICR ciab_SetICR thunk_exec_Disable_m thunk_exec_Enable_m')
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
    gfxbase = (root / 'compiler/include/graphics/gfxbase.h').read_text(encoding='latin-1')
    (output / 'audio_period.inc').write_text(
        re.search(r'^#define[ \t]+PAL[ \t]+.*$', gfxbase, re.M)[0] + '\n' +
        'static struct { UWORD DisplayFlags; } gfx_base = { PAL }, *const GfxBase = &gfx_base;\n' +
        sections(bridge / 'm68kemu_shadow.c', 'm68k_audio_period'))
    devices = bridge / 'm68kemu_devices.c'
    layout = between(devices, '#define IO_MSGTYPE', 'static struct M68KIoMap *io_find')
    for header, name in (('input', 'IND_ADDHANDLER'), ('input', 'IND_REMHANDLER'),
                         ('trackdisk', 'TD_REMOVE')):
        commands = (root / f'compiler/include/devices/{header}.h').read_text(encoding='latin-1')
        layout += re.search(r'^#define ' + name + r'\s+[^\n]+', commands, re.M)[0] + '\n'
    layout += device_commands(root)
    copyout = sections(devices, 'io_slot_done m68k_ioreq_of input_handler_command '
                                'io_takes_time clip_id_fits '
                                'audio_mirror_unported_start m68k_ioreq_out '
                                'audio_write_prepare audio_begin io_find m68k_ioreq_getmsg io_in '
                                'port_shadow_type io_port_usable m68k_port_has_twin io_port_signal '
                                'io_port_task io_bind_reply_port io_soft_reply_port '
                                'io_reply_port io_wait_drained '
                                'io_wait_polls io_wait_done io_in_flight io_collect io_wait_cancel '
                                'io_wait io_release io_unlink_reply '
                                'audio_drain audio_copy_idle m68k_release_copy '
                                'io_copy_idle io_holds_clip io_free_slot io_open_slot m68k_OpenDevice '
                                'audio_copy_done m68k_WaitIO m68k_AbortIO '
                                'io_resolve_reply_port audio_open_owner io_refresh_reply_port '
                                'io_copies io_copy_owner io_new_copy io_submit_map '
                                'io_port_wakes_me audio_close_finish audio_copy_is_bound audio_close '
                                'port_targets_other input_reply_may_be_linked io_disarm_reply_ports '
                                'io_drain_bounded io_task_takes_hold io_task_end_tag '
                                'io_task_end_proc_port m68k_devices_task_end')
    # C++ scopes the nested tag and requires an explicit conversion from APTR.
    copyout = copyout.replace('struct M68KIoMap', 'M68KEmuContext::M68KIoMap')
    copyout = copyout.replace('IORequest *io = native;', 'IORequest *io = static_cast<IORequest *>(native);')
    copyout = copyout.replace('m68k_to_host(ctx, data)', 'static_cast<UBYTE *>(m68k_to_host(ctx, data))')
    copyout = copyout.replace('fresh = {0};', 'fresh = {};')
    (output / 'audio_result.inc').write_text(layout + copyout)


def run(args, output, dma_enable=False, vector_only=False):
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
    elif vector_only:
        test.append('vector')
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
