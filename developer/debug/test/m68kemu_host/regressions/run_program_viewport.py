#!/usr/bin/env python3
"""Check that the ViewPorts and ColorMaps of a 68k program do not reach native code."""
# Copyright (C) 2026-2027, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import shlex
import subprocess  # nosec B404 - the developer selects the host compiler
import tempfile

from run_program_view_layout import define
from run_rastport_area_pattern import extract_function, graphics_table

CALLS = {
    'LOADRGB4': '192', 'INITVPORT': '204', 'MAKEVPORT': '216', 'SETRGB4': '288',
    'WAITBOVP': '402', 'CHANGESPRITE': '420', 'MOVESPRITE': '426', 'FREECPRLIST': '564',
    'FREECOLORMAP': '576', 'GETRGB4': '582', 'SCROLLVPORT': '588', 'SETRGB4CM': '630',
    'GETVPMODEID': '792', 'CALCIVG': '828', 'ATTACHPALEXTRA': '834', 'SETRGB32': '852',
    'LOADRGB32': '882', 'GETRGB32': '900', 'COERCEMODE': '936', 'ALLOCDBUFINFO': '966',
    'SETRGB32CM': '996', 'VBEAMPOS': '384', 'CHANGEEXTSPRITE': '1026',
}
VIEW = ('MVP_OK', 'MVP_NO_DISPLAY')
LAYOUT = ('M68K_VP_COLORMAP', 'M68K_VP_SPRITEPRI', 'M68K_SIZEOF_VP', 'M68K_CM_COUNT', 'M68K_CM_COLORTABLE')
HEADER = ('m68k_to_host_or_shadow', 'm68k_in_mem', 'm68k_read16', 'm68k_read32', 'm68k_write16', 'm68k_write32')
# A tree without these gives the program's structures to native code.
HELPERS = ('native_view', 'native_behind', 'native_viewport', 'native_colormap', 'colormap_word',
           'colormap_set', 'm68k_colormap_get', 'viewport_color')


def prepare(source, output):
    output.mkdir(parents=True)
    m68k = source / 'rom/m68kemu'
    header = m68k / 'm68kemu_intern.h'
    thunks = m68k / 'm68kemu_thunks.c'
    generated = m68k / 'm68kemu_thunks_gen.c'
    view = (source / 'compiler/include/graphics/view.h').read_text(encoding='latin-1')
    text = thunks.read_text(encoding='latin-1')
    parts = [define(view, name) for name in VIEW]
    parts += [define(text, name) for name in LAYOUT if f'#define {name} ' in text]
    parts += [extract_function(header, name) for name in HEADER]
    parts += [extract_function(thunks, name) for name in HELPERS if f'{name}(struct M68KEmuContext' in text]
    manual = graphics_table(text, 'manual')
    fallback = graphics_table(generated.read_text(encoding='latin-1'), 'gen')
    for api, vector in CALLS.items():
        name = manual.get(vector, fallback[vector])
        parts.append(extract_function(thunks if vector in manual else generated, name))
        parts.append(f'#define CALL_{api} {name}')
    (output / 'thunks.inc').write_text('\n'.join(parts) + '\n')


def run(args, output):
    prepare(args.source_root.resolve(), output)
    exe = output / 'test_program_viewport'
    command = shlex.split(args.cc) + [
        '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
        '-O1', '-g', '-I' + str(output),
        str(Path(__file__).with_name('test_program_viewport.c')), '-o', str(exe),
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
    with tempfile.TemporaryDirectory(prefix='m68kemu-program-viewport-') as name:
        return run(args, Path(name) / 'case')


if __name__ == '__main__':
    raise SystemExit(main())
