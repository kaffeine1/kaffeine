#!/usr/bin/env python3
"""Check the user Copper lists of a 68k program."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - the developer selects the host compiler
import tempfile

from run_rastport_area_pattern import extract_function, graphics_table

FIRST = '/* User Copper lists.'
LAST = '/* struct bltnode in guest memory'
CALLS = {'CBUMP': '366', 'CMOVE': '372', 'CWAIT': '378', 'FREEVPORTCOPLISTS': '540',
         'FREECOPLIST': '546', 'UCOPPERLISTINIT': '594'}


def prepare(source, output):
    output.mkdir(parents=True)
    m68k = source / 'rom/m68kemu'
    header = m68k / 'm68kemu_intern.h'
    thunks = m68k / 'm68kemu_thunks.c'
    generated = m68k / 'm68kemu_thunks_gen.c'
    copper = (source / 'compiler/include/graphics/copper.h').read_text(encoding='latin-1')
    text = thunks.read_text(encoding='latin-1')
    parts = [re.search(r'(?m)^#define[ \t]+' + name + r'\b[^\n]*', copper)[0]
             for name in ('COPPER_MOVE', 'COPPER_WAIT', 'CPRNXTBUF')]
    parts += [extract_function(header, name) for name in (
        'm68k_in_mem', 'm68k_read16', 'm68k_read32', 'm68k_write16', 'm68k_write32')]
    # A tree without them gives the program's lists to native code.
    if FIRST in text:
        parts.append(text[text.index(FIRST):text.index(LAST)])
    manual = graphics_table(text, 'manual')
    fallback = graphics_table(generated.read_text(encoding='latin-1'), 'gen')
    for api, vector in CALLS.items():
        if vector not in manual:
            parts.append(extract_function(generated, fallback[vector]))
        elif FIRST not in text:
            parts.append(extract_function(thunks, manual[vector]))
        parts.append(f'#define CALL_{api} {manual.get(vector, fallback[vector])}')
    (output / 'thunks.inc').write_text('\n'.join(parts) + '\n')


def run(args, output):
    prepare(args.source_root.resolve(), output)
    exe = output / 'test_user_copper'
    command = shlex.split(args.cc) + [
        '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
        '-O1', '-g', '-I' + str(output),
        str(Path(__file__).with_name('test_user_copper.c')), '-o', str(exe),
    ]
    if args.sanitize:
        command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-fno-omit-frame-pointer']
    subprocess.run(command, check=True)  # nosec B603
    return subprocess.run([str(exe)]).returncode  # nosec B603


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path,
                        default=Path(__file__).resolve().parents[5])
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    if args.build_dir:
        return run(args, args.build_dir.resolve())
    with tempfile.TemporaryDirectory(prefix='m68kemu-user-copper-') as name:
        return run(args, Path(name) / 'case')


if __name__ == '__main__':
    raise SystemExit(main())
