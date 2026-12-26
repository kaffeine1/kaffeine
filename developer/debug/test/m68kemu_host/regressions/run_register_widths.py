#!/usr/bin/env python3
"""Call the thunks of byte and word arguments with the rest of each register set."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - the developer selects the host compiler
import tempfile

from run_bitmap_result import extract_function

# manual table -> the vectors the fixture calls
TABLES = {
    'intuition_manual': (426, 432, 438, 444),
    'exec': (336,),
    'utility_manual': (174, 180),
    'dos': (414,),
    'layers_manual': (132, 210),
}


def table_entries(source, table):
    rows = re.search(r'^const struct M68KThunkEntry m68kemu_thunks_' + table +
                     r'\[\] = \{(.*?)^\};', source, re.M | re.S)[1]
    return {int(lvo): name for lvo, name in re.findall(r'\{\s*(\d+),\s*(\w+)\s*\}', rows)}


def prepare(source, output):
    m68k = source / 'rom/m68kemu'
    thunks = m68k / 'm68kemu_thunks.c'
    intern = m68k / 'm68kemu_intern.h'
    text = thunks.read_text()
    definitions = '\n'.join(path.read_text(encoding='latin1') for path in (
        intern, m68k / 'm68kemu_offsets.h', m68k / 'm68kemu_thunks.h', thunks,
        source / 'compiler/include/intuition/screens.h',
        source / 'compiler/include/intuition/intuition.h'))
    parts = [re.search(r'(?m)^[ \t]*(#define[ \t]+' + name + r'\b[^\n]*)', definitions)[1]
             for name in ('THUNK_A', 'THUNK_D', 'THUNK_PTR', 'M68K_SIZEOF_SCREEN',
                          'M68K_GAD_TYPE', 'WBENCHSCREEN', 'GTYP_REQGADGET')]
    parts += [extract_function(intern, name) for name in (
        'm68k_to_host', 'm68k_in_mem', 'm68k_read16')]
    for table, vectors in TABLES.items():
        entries = table_entries(text, table)
        parts += [extract_function(thunks, entries[lvo]) for lvo in vectors]
        parts.append(f'static const struct M68KThunkEntry {table}[] = {{')
        parts += [f'    {{ {lvo}, {entries[lvo]} }},' for lvo in vectors]
        parts += ['    { 0, NULL }', '};']
    output.mkdir(parents=True, exist_ok=True)
    (output / 'register-widths.inc').write_text('\n'.join(parts) + '\n')


def run(args, output):
    prepare(args.source_root.resolve(), output)
    if args.prepare_only:
        return 0
    binary = output / 'test_register_widths'
    command = shlex.split(args.cc) + [
        '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-O1', '-g',
        '-I' + str(output), str(Path(__file__).with_name('test_register_widths.c')),
        '-o', str(binary),
    ]
    if args.sanitize:
        command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-fno-omit-frame-pointer']
    subprocess.run(command, check=True)  # nosec B603 - developer-selected compiler argv
    return subprocess.run([str(binary)]).returncode  # nosec B603 - the fixture built above


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path, default=Path(__file__).resolve().parents[5])
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--prepare-only', action='store_true')
    args = parser.parse_args()
    if args.prepare_only and args.build_dir is None:
        parser.error('--prepare-only requires --build-dir')
    if args.build_dir:
        return run(args, args.build_dir.resolve())
    with tempfile.TemporaryDirectory(prefix='m68kemu-register-widths-') as name:
        return run(args, Path(name))


if __name__ == '__main__':
    raise SystemExit(main())
