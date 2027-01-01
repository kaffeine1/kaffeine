#!/usr/bin/env python3
"""Check the fonts a 68k program builds in its own memory."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - the developer selects the host compiler
import tempfile

from run_rastport_area_pattern import extract_function, graphics_table

FIRST = '/* Fonts a program built in its own memory.'
LAST = 'static struct RastPort *own_rp_in('


def prepare(source, output):
    output.mkdir(parents=True)
    m68k = source / 'rom/m68kemu'
    header = m68k / 'm68kemu_intern.h'
    thunks = m68k / 'm68kemu_thunks.c'
    generated = m68k / 'm68kemu_thunks_gen.c'
    text = thunks.read_text(encoding='latin-1')
    defines = '\n'.join(path.read_text(encoding='latin-1')
                        for path in (header, m68k / 'm68kemu_offsets.h', thunks))
    constants = [re.search(r'(?m)^[ \t]*#define[ \t]+' + name + r'\b[^\n]*', defines)[0].lstrip()
                 for name in ('M68KEMU_MAX_SHADOWS', 'M68KEMU_HANDLE_BASE', 'SHADOW_OWNRP',
                              'SHADOW_NATIVE_RP', 'M68K_SIZEOF_RASTPORT', 'M68KEMU_RP_SEEN_SIZE',
                              'M68K_RP_FLAGS_PUBLIC')]
    parts = [extract_function(header, name) for name in (
        'm68k_to_host_or_shadow', 'm68k_in_mem', 'm68k_read16', 'm68k_read32',
        'm68k_write16', 'm68k_write32')]
    parts.append(extract_function(thunks, 'shadow_lookup'))
    parts.append(re.search(r'(?m)^struct M68KOwnRP\b[^\n]*', text)[0])
    # A tree without the twins gives its programs' fonts to native code.
    if FIRST in text:
        parts.append(text[text.index(FIRST):text.index(LAST)])
        parts.append('#define OWN_FONTS 1')
    parts += [extract_function(thunks, name) for name in (
        'own_rp_in', 'rp_state_out', 'own_rp_free', 'm68k_own_rps_cleanup')]
    manual = graphics_table(text, 'manual')
    fallback = graphics_table(generated.read_text(encoding='latin-1'), 'gen')
    for api, vector in (('SETFONT', '66'), ('CLOSEFONT', '78'), ('FONTEXTENT', '762')):
        path, name = (thunks, manual[vector]) if vector in manual else (generated, fallback[vector])
        parts.append(extract_function(path, name))
        parts.append(f'#define CALL_{api} {name}')
    (output / 'constants.inc').write_text('\n'.join(constants) + '\n')
    (output / 'thunks.inc').write_text('\n'.join(parts) + '\n')


def run(args, output):
    prepare(args.source_root.resolve(), output)
    exe = output / 'test_own_font'
    command = shlex.split(args.cc) + [
        '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
        '-O1', '-g', '-I' + str(output),
        str(Path(__file__).with_name('test_own_font.c')), '-o', str(exe),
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
    with tempfile.TemporaryDirectory(prefix='m68kemu-own-font-') as name:
        return run(args, Path(name) / 'case')


if __name__ == '__main__':
    raise SystemExit(main())
