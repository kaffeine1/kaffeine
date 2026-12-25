#!/usr/bin/env python3
"""Check gadget objects in the lists of a program's windows."""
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
    boopsi = emu / 'm68kemu_boopsi.c'
    source = thunks.read_text()
    include = root / 'compiler/include'
    intuition = (include / 'intuition/intuition.h').read_text(encoding='latin-1')
    layout = []
    for path, names in (
        (intern, r'M68KEMU_(?:MAX_(?:GADGETS|BOBJS|SHADOWS)|VECTORS_SIZE|HEAP_BASE|ROM_\w+)'),
        (thunks, r'M68K_GAD_\w+|M68K_NW_\w+|M68K_SIZEOF_GADGET|GT_MIRROR_FLAGS'),
        (boopsi, 'SHADOW_BOBJ'),
        (emu / 'm68kemu_chipset.h', r'M68KEMU_(?:CIA|CUSTOM)_(?:BASE|END)'),
        (emu / 'm68kemu_shadow.h', 'M68K_SHADOW_WINDOW'),
        (emu / 'm68kemu_offsets.h', r'M68K_SI_\w+|M68K_NW_\w+|M68K_WIN_FIRSTGADGET|M68K_SIZEOF_(?:INTUITEXT|STRINGINFO)'),
        (include / 'intuition/intuition.h',
         r'GTYP_\w+|GFLG_\w+|GACT_(?:STRINGEXTEND|TOGGLESELECT)|IDCMP_(?:GADGET(?:UP|DOWN)|MOUSEMOVE)|AUTOKNOB|WA_\w+'),
        (include / 'intuition/gadgetclass.h', 'GA_Dummy|GA_Previous|GA_ID'),
        (include / 'utility/tagitem.h', r'TAG_\w+'),
        (include / 'libraries/gadtools.h', r'\w+_KIND'),
        (include / 'exec/memory.h', 'MEMB_CLEAR|MEMF_CLEAR|MEMF_ANY'),
    ):
        layout.append(definitions(path.read_text(encoding='latin-1'),
                                  r'^[ \t]*#define[ \t]+(?:' + names + r')\b.*'))
    layout.extend(struct_definition(intuition, name) for name in
                  ('IntuiText', 'Gadget', 'ExtGadget', 'Border', 'Image', 'PropInfo', 'StringInfo'))
    field = re.search(r'^\s*(struct \{[^\n]*\} gadmap\[M68KEMU_MAX_GADGETS\];)',
                      intern.read_text(), re.M)
    layout.append('#define GADMAP_DECL ' + field[1])
    (output / 'objects_layout.inc').write_text('\n'.join(layout) + '\n')

    body = [extract_function(intern, name) for name in (
        'm68k_in_mem', 'm68k_read16', 'm68k_read32', 'm68k_write_allowed',
        'm68k_write16', 'm68k_write32')]
    body.extend(extract_function(thunks, name) for name in (
        'shadow_register', 'shadow_lookup', 'shadow_remove'))
    body.append(struct_definition(boopsi.read_text(), 'GadgetHead'))
    body.extend(extract_function(boopsi, name) for name in (
        'm68k_gadget_object', 'm68k_object_of_program', 'shadow_typed', 'm68k_tag_item', 'head_in_ram', 'previous_in', 'previous_out'))
    # Take the whole conversion and list-call sections, including private helpers.
    for start, end in (('static struct Gadget *gadget_native(', '/* Classic m68k Requester:'),
                       ('static void window_gadgets_sync(', '/* -156: ModifyProp')):
        begin = source.index(start)
        body.append(source[begin:source.index(end, begin)])
    body.extend(extract_function(thunks, name) for name in (
        'gadget_state_out', 'message_gadget_m68k', 'newwindow_tags', 'window_tags_gadget', 'program_window_shadow',
        'thunk_intuition_OpenWindow', 'thunk_intuition_OpenWindowTagList',
        'gadget_disabled_out', 'thunk_intuition_OnGadget_t', 'thunk_intuition_OffGadget_t',
        'gt_generic_in', 'gt_generic_free', 'gt_strinfo_stride', 'gt_mirror', 'thunk_gadtools_FreeGadgets_g'))
    (output / 'objects_thunks.inc').write_text('\n'.join(body))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix='m68kemu-gadget-objects-') as path:
        output = Path(path)
        prepare(here.parents[4], output)
        binary = output / 'test_gadget_objects'
        command = shlex.split(os.environ.get('CC', 'cc')) + [
            '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-g', '-O1',
            '-I' + path, str(here / 'test_gadget_objects.c'), '-o', str(binary)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
        subprocess.run(command, check=True)  # nosec B603 - developer-selected compiler argv
        env = os.environ.copy()
        env.setdefault('ASAN_OPTIONS', 'detect_leaks=0')
        subprocess.run([str(binary)], check=True, env=env, timeout=60)  # nosec B603 - binary built above


if __name__ == '__main__':
    main()
