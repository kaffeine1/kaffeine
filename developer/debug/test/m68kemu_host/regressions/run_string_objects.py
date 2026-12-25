#!/usr/bin/env python3
"""Check the StringInfo copy behind the stand-in of a string gadget object."""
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
    include = root / 'compiler/include'
    intuition = (include / 'intuition/intuition.h').read_text(encoding='latin-1')
    layout = []
    for path, names in (
        (intern, r'M68KEMU_MAX_(?:GADGETS|BOBJS|SHADOWS)'),
        (thunks, 'M68K_GADGET_WALK'),
        (boopsi, r'SHADOW_BOBJ|O_HEADER|O_BODY|G_\w+'),
        (emu / 'm68kemu_offsets.h', r'M68K_SI_\w+|M68K_SIZEOF_STRINGINFO'),
        (include / 'utility/tagitem.h', 'TAG_USER'),
        (include / 'reaction/reaction.h', 'REACTION_Dummy'),
        (include / 'classes/window.h', 'WINDOW_Dummy|WINDOW_Window|WM_HANDLEINPUT'),
        (include / 'intuition/classusr.h', 'OM_Dummy|OM_GET'),
        (include / 'exec/memory.h', 'MEMF_CLEAR|MEMB_CLEAR'),
    ):
        layout.append(definitions(path.read_text(encoding='latin-1'),
                                  r'^[ \t]*#define[ \t]+(?:' + names + r')\b.*'))
    layout.extend(struct_definition(intuition, name) for name in ('Gadget', 'StringInfo'))
    record = re.search(r'struct M68KBoopsiObj \{[^}]*\}', intern.read_text())
    layout.append(record[0] + ';')
    (output / 'strings_layout.inc').write_text('\n'.join(layout) + '\n')

    body = [extract_function(intern, name) for name in (
        'm68k_in_mem', 'm68k_read32', 'm68k_write_allowed', 'm68k_write16', 'm68k_write32')]
    body.extend(extract_function(thunks, name) for name in (
        'shadow_register', 'shadow_lookup', 'shadow_remove', 'gt_strinfo_stride',
        'strinfo_numbers_out', 'strinfo_text_out', 'm68k_string_object_out', 'm68k_string_objects_out'))
    body.extend(extract_function(boopsi, name) for name in (
        'native_to_m68k', 'mirror_free', 'class_body', 'string_info', 'm68k_object_of'))
    # The other methods of do_method have their own fixtures.
    method = extract_function(boopsi, 'do_method')
    start = method.index('    case WM_HANDLEINPUT:')
    body.append('static IPTR input_method(struct M68KEmuContext *ctx, ULONG mo, Object *o, ULONG mmsg)\n'
                '{\n    IPTR r = 0;\n    switch (m68k_read32(ctx, mmsg))\n    {\n' +
                method[start:method.index('    case WM_NEWPREFS:', start)] +
                '    }\n    return r;\n}\n')
    (output / 'strings_bridge.inc').write_text('\n'.join(body))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix='m68kemu-string-objects-') as path:
        output = Path(path)
        prepare(here.parents[4], output)
        binary = output / 'test_string_objects'
        command = shlex.split(os.environ.get('CC', 'cc')) + [
            '-std=gnu99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-g', '-O1',
            '-I' + path, str(here / 'test_string_objects.c'), '-o', str(binary)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
        subprocess.run(command, check=True)  # nosec B603 - developer-selected compiler argv
        env = os.environ.copy()
        env.setdefault('ASAN_OPTIONS', 'detect_leaks=0')
        # A walk without an end must fail, not hang.
        subprocess.run([str(binary)], check=True, env=env, timeout=60)  # nosec B603 - binary built above


if __name__ == '__main__':
    main()
