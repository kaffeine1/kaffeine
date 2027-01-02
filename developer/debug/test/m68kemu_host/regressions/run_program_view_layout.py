#!/usr/bin/env python3
"""Check that the Views of a 68k program do not reach native code."""
# Copyright (C) 2026-2027, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - the developer selects the host compiler
import tempfile

from run_rastport_area_pattern import extract_function, graphics_table

CALLS = {'MRGCOP': '210', 'LOADVIEW': '222', 'INITVIEW': '360'}


def define(text, name):
    return re.search(r'(?m)^#define[ \t]+' + name + r'\b[^\n]*', text)[0]


def prepare(source, output):
    output.mkdir(parents=True)
    m68k = source / 'rom/m68kemu'
    header = m68k / 'm68kemu_intern.h'
    thunks = m68k / 'm68kemu_thunks.c'
    generated = m68k / 'm68kemu_thunks_gen.c'
    view = (source / 'compiler/include/graphics/view.h').read_text(encoding='latin-1')
    text = thunks.read_text(encoding='latin-1')
    parts = [define(view, name) for name in ('MCOP_OK', 'MCOP_NO_MEM', 'MCOP_NOP')]
    parts += [define(text, name) for name in ('M68K_GB_ACTIVIEW', 'M68K_SIZEOF_VIEW',
                                                 'M68K_VIEW_DYOFFSET', 'M68K_VIEW_DXOFFSET')]
    parts += [extract_function(header, name) for name in ('m68k_in_mem', 'm68k_read32', 'm68k_write16', 'm68k_write32')]
    parts.append(extract_function(thunks, 'program_view'))
    # A tree without it gives the program's View to native code.
    if 'native_view(struct M68KEmuContext' in text:
        parts.append(extract_function(thunks, 'native_view'))
    manual = graphics_table(text, 'manual')
    fallback = graphics_table(generated.read_text(encoding='latin-1'), 'gen')
    for api, vector in CALLS.items():
        name = manual.get(vector, fallback[vector])
        parts.append(extract_function(thunks if vector in manual else generated, name))
        parts.append(f'#define CALL_{api} {name}')
    (output / 'thunks.inc').write_text('\n'.join(parts) + '\n')


def run(args, output):
    prepare(args.source_root.resolve(), output)
    exe = output / 'test_program_view_layout'
    command = shlex.split(args.cc) + [
        '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
        '-O1', '-g', '-I' + str(output),
        str(Path(__file__).with_name('test_program_view_layout.c')), '-o', str(exe),
    ]
    if args.sanitize:
        command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-fno-omit-frame-pointer']
    subprocess.run(command, check=True)  # nosec B603
    return subprocess.run([str(exe)], timeout=30).returncode  # nosec B603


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
    with tempfile.TemporaryDirectory(prefix='m68kemu-program-view-layout-') as name:
        return run(args, Path(name) / 'case')


if __name__ == '__main__':
    raise SystemExit(main())
