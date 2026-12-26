#!/usr/bin/env python3
"""Check classic gadget list calls at the Intuition boundary."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - developer-selected compiler
import tempfile

from run_bitmap_result import extract_function
from run_request_classic import definitions, struct_definition


def prepare(root, output):
    emu = root / 'rom/m68kemu'
    intern = emu / 'm68kemu_intern.h'
    thunks = emu / 'm68kemu_thunks.c'
    source = thunks.read_text()
    include = root / 'compiler/include'
    intuition = (include / 'intuition/intuition.h').read_text(encoding='latin-1')
    layout = []
    for path, names in (
        (intern, r'M68KEMU_(?:MAX_GADGETS|MAX_BOBJS|MAX_SHADOWS|VECTORS_SIZE|ROM_\w+)'),
        (thunks, r'M68K_GAD_\w+'),
        (emu / 'm68kemu_shadow.h', 'M68K_SHADOW_WINDOW|M68K_SHADOW_SCREEN'),
        (emu / 'm68kemu_offsets.h', r'M68K_SI_\w+|M68K_WIN_FIRSTGADGET|M68K_SIZEOF_INTUITEXT'),
        (include / 'intuition/intuition.h',
         r'GTYP_\w+|GFLG_\w+|GACT_STRINGEXTEND|AUTOKNOB|PREDRAWN|USEREQIMAGE|REQACTIVE'),
        (include / 'libraries/gadtools.h', 'GENERIC_KIND'),
        (include / 'exec/memory.h', 'MEMB_CLEAR|MEMF_CLEAR|MEMF_ANY'),
    ):
        layout.append(definitions(path.read_text(encoding='latin-1'),
                                  r'^[ \t]*#define[ \t]+(?:' + names + r')\b.*'))
    layout.extend(struct_definition(intuition, name) for name in
                  ('IntuiText', 'Gadget', 'Image', 'PropInfo', 'StringInfo', 'Requester'))
    field = re.search(r'^\s*(struct \{[^\n]*\} gadmap\[M68KEMU_MAX_GADGETS\];)',
                      intern.read_text(), re.M)
    layout.append('#define GADMAP_DECL ' + field[1])
    (output / 'lists_layout.inc').write_text('\n'.join(layout) + '\n')

    body = [extract_function(intern, name) for name in (
        'm68k_in_mem', 'm68k_read16', 'm68k_read32', 'm68k_write_allowed',
        'm68k_write16', 'm68k_write32')]
    body.extend(extract_function(thunks, name) for name in (
        'shadow_register', 'shadow_lookup', 'shadow_remove'))
    body.extend(extract_function(emu / 'm68kemu_shadow.c', name) for name in (
        'is_window_shadow', 'm68k_windowptr_in'))
    # Include private helpers with their callers. Leave out input handling.
    start = source.index('static struct Gadget *gadget_native(')
    body.append(source[start:source.index('static void requester_release(', start)])
    for previous, following in (
        ('static void requester_wait_input(', 'static BOOL requester_gadget_ended('),
        ('static void requester_end_on_gadgetup(', 'static void requester_sync('),
        ('static void gadget_strinfo_sync(', '/* -432: RefreshGList'),
    ):
        start = source.index('\n}', source.index(previous, start)) + 2
        body.append(source[start:source.index(following, start)])
    body.append(extract_function(thunks, 'gt_generic_in'))
    (output / 'lists_thunks.inc').write_text('\n'.join(body))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix='m68kemu-gadget-lists-') as path:
        output = Path(path)
        prepare(here.parents[4], output)
        binary = output / 'test_gadget_lists'
        command = shlex.split(os.environ.get('CC', 'cc')) + [
            '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-g', '-O1',
            '-I' + path, str(here / 'test_gadget_lists.c'), '-o', str(binary)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
        subprocess.run(command, check=True)  # nosec B603 - developer-selected compiler argv
        subprocess.run([str(binary)], check=True)  # nosec B603 - binary built above


if __name__ == '__main__':
    main()
