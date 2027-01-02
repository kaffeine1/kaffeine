#!/usr/bin/env python3
"""Check whose View LoadView(), RemakeDisplay() and RethinkDisplay() load for a 68k program."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import shlex
import subprocess  # nosec B404 - the developer selects a test compiler
import sys
import tempfile

sys.dont_write_bytecode = True
from run_closescreen_refused import definitions
from run_execbase_private import extract_function

HERE = Path(__file__).resolve().parent
FUNCTIONS = (
    'note_screen_in_bases',
    'program_view',
    'native_view',
    'thunk_gfx_LoadView_m',
    'screens_view_loaded',
    'thunk_intuition_RemakeDisplay_m',
    'thunk_intuition_RethinkDisplay_m',
)


def prepare(root, output):
    bridge = root / 'rom/m68kemu'
    thunks = bridge / 'm68kemu_thunks.c'
    text = thunks.read_text()
    names = ('M68K_IB_ACTIVESCREEN', 'M68K_IB_FIRSTSCREEN', 'M68K_GB_ACTIVIEW', 'M68K_SIZEOF_VIEW')
    defs = definitions(text, names)
    defs += definitions((bridge / 'm68kemu_offsets.h').read_text(), ('M68K_SCR_VIEWPORT',))
    (output / 'constants.inc').write_text(defs)
    (output / 'view.inc').write_text('\n'.join(extract_function(thunks, name) for name in FUNCTIONS))
    # The two tables must send the three calls to these thunks.
    rows = ''
    for table, lvo, thunk in (('intuition', 384, 'thunk_intuition_RemakeDisplay_m'),
                              ('intuition', 390, 'thunk_intuition_RethinkDisplay_m'),
                              ('graphics', 222, 'thunk_gfx_LoadView_m')):
        body = text.split(f'const struct M68KThunkEntry m68kemu_thunks_{table}_manual[] = {{', 1)[1].split('};', 1)[0]
        rows += f'    {{ "{thunk}", {int(f"{{ {lvo}, {thunk} }}" in body)} }},\n'
    (output / 'tables.inc').write_text(rows)


def run(args, output):
    output.mkdir(parents=True, exist_ok=True)
    prepare(args.source_root.resolve(), output)
    binary = output / 'test_program_view'
    command = shlex.split(args.cc) + [
        '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function',
        '-g', '-O1', '-I' + str(output), str(HERE / 'test_program_view.c'), '-o', str(binary),
    ]
    if args.sanitize:
        command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    subprocess.run(command, check=True)  # nosec B603
    env = os.environ.copy()
    env.setdefault('ASAN_OPTIONS', 'detect_leaks=0')
    return subprocess.run([str(binary)], env=env, timeout=30).returncode  # nosec B603


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', default=HERE.parents[4], type=Path)
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    if args.build_dir:
        return run(args, args.build_dir.resolve())
    with tempfile.TemporaryDirectory(prefix='m68kemu-program-view-') as scratch:
        return run(args, Path(scratch))


if __name__ == '__main__':
    raise SystemExit(main())
