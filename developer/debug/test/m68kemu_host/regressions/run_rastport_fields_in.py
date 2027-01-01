#!/usr/bin/env python3
"""Check that the fields a program writes into a RastPort reach native calls."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.
# Author: Michele Dipace (@kaffeine1)

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - the developer selects the host compiler
import tempfile

from own_font_stub import OWN_FONT_STUB
from run_callbacks import installed
from run_rastport_area_pattern import extract_function, graphics_table
from stub_addresses import stub_addresses


def prepare(source, output):
    output.mkdir(parents=True)
    m68k = source / 'rom/m68kemu'
    header = m68k / 'm68kemu_intern.h'
    thunks = m68k / 'm68kemu_thunks.c'
    generated = m68k / 'm68kemu_thunks_gen.c'
    thunk_text = thunks.read_text()
    defines = '\n'.join((header.read_text(), (m68k / 'm68kemu_offsets.h').read_text(),
                         thunk_text))
    constants = []
    for name in ('M68KEMU_MAX_SHADOWS', 'M68KEMU_MAX_TASKS', 'M68KEMU_HANDLE_BASE', 'SHADOW_OWNRP',
                 'M68K_SIZEOF_RASTPORT', 'SHADOW_NATIVE_RP', 'M68KEMU_RP_SEEN_SIZE',
                 'M68KEMU_RP_SEEN_MAX', 'M68K_RP_FLAGS_PUBLIC'):
        match = re.search(r'(?m)^[ \t]*#define[ \t]+' + name + r'\b[^\n]*', defines)
        if not match:
            raise ValueError(f'Missing constant {name}')
        constants.append(match[0].lstrip())
    for name in ('M68KEMU_MAX_HANDLES', 'M68KEMU_FAULT_STUB', 'M68K_DEFAULT_TRAPALLOC',
                 'M68K_TC_TRAPCODE', 'M68K_TC_TRAPALLOC', 'SIGB_M68KEMU', 'SIGF_M68KEMU'):
        constants.append(re.search(r'(?m)^[ \t]*#define[ \t]+' + name + r'\b[^\n]*',
                                   defines)[0].lstrip())
    constants += stub_addresses((m68k / 'm68kemu_chipset.h').read_text())
    # What open_screen() needs, as backfill's fixture takes them
    native = source / 'compiler/include'
    bptr = (native / 'dos/bptr.h').read_text(encoding='latin-1')
    fast = bptr.split('#ifdef AROS_FAST_BPTR')[1].split('#else')[0]
    constants.append(re.search(r'(?m)^#\s+define BNULL\b.*', fast)[0])
    constants.append(re.search(r'(?m)^#\s+define MKBADDR\b.*', fast)[0])
    for path, names in (
        (native / 'utility/tagitem.h', r'TAG_(DONE|IGNORE|MORE|SKIP|USER)'),
        (native / 'intuition/screens.h', r'SA_\w+|SHOWTITLE|CUSTOMBITMAP|CUSTOMSCREEN|WBENCHSCREEN'),
        (native / 'reaction/reaction.h', r'REACTION_Dummy'),
        (native / 'classes/window.h', r'WINDOW_(Dummy|Window)|WM_(CLOSE|ICONIFY)'),
        (native / 'intuition/classusr.h', r'OM_(Dummy|DISPOSE|GET)'),
        (native / 'graphics/gfx.h', r'BMA_DEPTH|BMF_(INTERLEAVED|SPECIALFMT)'),
        (native / 'graphics/clip.h', r'LAYERCOMPOSITED'),
        (native / 'graphics/layers.h', r'LAYER(REFRESH|UPDATING|SUPER)'),
        (native / 'intuition/intuition.h', r'WA_(Dummy|IDCMP|Flags)|IDCMP_(NEWSIZE|CHANGEWINDOW|REFRESHWINDOW)|WFLG_(BACKDROP|GIMMEZEROZERO|WINDOWREFRESH|RMBTRAP|REPORTMOUSE)'),
        (m68k / 'm68kemu_offsets.h', r'M68K_CR_\w+|M68K_SIZEOF_CLIPRECT'),
        (native / 'graphics/layersext.h', r'LA_(AROS|Dummy|ShapeHook|BackfillHook|SuperBitMap|InFrontOf|Behind|ChildOf)'),
        (native / 'graphics/modeid.h', r'INVALID_ID|BIDTAG_(SourceID|MonitorID|DIPFMustHave|DIPFMustNotHave)'),
        (native / 'libraries/asl.h', r'ASL_TB|ASLSM_(InitialDisplayID|PropertyFlags|PropertyMask)'),
        (native / 'graphics/text.h', r'FS_NORMAL|FP[BF]_(ROMFONT|DESIGNED)'),
        (m68k / 'm68kemu_offsets.h', r'M68K_SCR_\w+|M68K_SIZEOF_SCREEN'),
        (m68k / 'm68kemu_offsets.h', r'M68K_(WIN|LAYER)_\w+|M68K_RP_(LAYER|BITMAP)|'
                                     r'M68K_SIZEOF_(WINDOW|LAYER)_SHADOW'),
        (m68k / 'm68kemu_shadow.h', r'M68K_SHADOW_(SCREEN|WINDOW|LAYER)'),
        (m68k / 'm68kemu_thunks.h', r'THUNK_PTR'),
    ):
        for line in path.read_text(encoding='latin-1').splitlines():
            if re.match(r'^[ \t]*#define[ \t]+(?:' + names + r')\b', line):
                constants.append(line.split('/*', 1)[0].strip())

    tasks = m68k / 'm68kemu_tasks.c'
    constants.extend(re.findall(r'(?m)^#define (?:LN_TYPE|SS_\w+|SR_\w+|SEM_SHADOW_\w+) +\d+',
                                tasks.read_text()))
    shadow = m68k / 'm68kemu_shadow.c'
    layouts = (m68k / 'm68kemu_shadow_layouts.h').read_text()
    types = (m68k / 'm68kemu_shadow.h').read_text()
    constants.append(types.split('/* Field types */')[1].split('struct M68KEmuContext;')[0])
    gfx = (native / 'graphics/gfx.h').read_text(encoding='latin-1')
    constants.append(re.search(r'(?m)^typedef .*\bPLANEPTR;', gfx)[0])
    for text, name in ((gfx, 'BitMap'), (header.read_text(), 'M68KFileHandle'),
                       (header.read_text(), 'M68KProgramLayer'),
                       (header.read_text(), 'M68KProgramList'),
                       (thunk_text, 'M68KBitMapView')):
        constants.append(re.search(r'(?m)^struct ' + name + r'\s*\{[^}]*\};', text)[0])
    # Use the generated rp field and its real pointer conversion on the small copy.
    fields = layouts[layouts.index('#define SHADOW_FIELD_TYPE'):].split('\n\n', 1)[0]
    rp = re.search(r'(?m)^ +SHADOW_FIELD\(\s*\d+, 4, Layer, rp\),$', layouts)[0]
    parts = [fields, 'static const struct M68KFieldMap shadow_fields_Layer[] = {',
             rp, '    {.type = SF_END}', '};',
             'static const struct M68KFieldMap empty_fields[] = {{.type = SF_END}};',
             'static const struct M68KStructLayout shadow_gen_layouts[] = {']
    for name in ('Layer', 'Layer_Info', 'BitMap', 'Screen', 'Window', 'ColorMap', 'MsgPort'):
        row = re.search(rf'(?m)^ +\{{ "{name}",.*\}},$', layouts)[0]
        parts.append(row if name == 'Layer' else row.replace('shadow_fields_' + name, 'empty_fields'))
    parts.extend(['    { NULL, 0, 0, NULL }', '};', extract_function(shadow, 'shadow_find_layout')])
    parts += [extract_function(header, name) for name in (
        'm68k_to_host', 'm68k_to_host_or_shadow', 'host_to_m68k',
        'm68k_in_mem', 'm68k_read16', 'm68k_read32', 'm68k_write_allowed',
        'm68k_write16', 'm68k_write32')]
    runtime = m68k / 'm68kemu_runtime.c'
    parts.append(extract_function(runtime, 'm68k_bptr_in'))
    parts.append(OWN_FONT_STUB)
    parts.append(re.search(r'(?m)^struct M68KOwnRP\b[^\n]*', thunk_text)[0])
    for name in ('m68k_layer_release', 'm68k_layer_disown', 'm68k_screen_bar', 'm68k_same_screen'):
        parts.append(re.search(r'(?m)^(?:void|BOOL) ' + name + r'\([^;]+;', types)[0])
    parts.append(re.search(r'(?m)^void +m68k_layer_answer_forget\([^;]+;', header.read_text())[0])
    parts.extend(extract_function(header, name) for name in (
        'm68k_layer_answer_end', 'm68k_layer_answer_call'))
    parts.extend(extract_function(thunks, name) for name in (
        'shadow_register', 'shadow_lookup', 'shadow_remove'))
    parts.extend(extract_function(tasks, name) for name in (
        'list_remhead', 'sem_count', 'sem_me', 'sem_handover', 'sem_at_boopsi', 'sem_native',
        'm68k_sem_init', 'm68k_sem_obtain', 'm68k_sem_release'))
    parts.extend(extract_function(thunks, name) for name in (
        'bitmap_view', 'bitmap_native', 'm68k_bitmap_in', 'own_rp_layer'))
    parts.extend(extract_function(thunks, name) for name in
                 ('rp_seen', 'rp_fields_in', 'own_rp_in', 'resolve_rp', 'rp_state_out'))
    parts.extend(extract_function(thunks, name) for name in (
        'own_rp_free', 'm68k_own_rps_freed',
        'layer_retire', 'm68k_layer_pair',
        'm68k_layer_borrowed', 'child_window_copy', 'layer_bounds_out', 'layer_links_out', 'layer_fields',
        'screen_bar_ref', 'm68k_rp_remove', 'layer_links_drop',
        'm68k_layer_release', 'm68k_layer_disown', 'm68k_method_rp', 'm68k_layer_refresh', 'layer_owned',
        'layer_supersede', 'layer_pair_new', 'm68k_layer_shadow',
        'm68k_program_layer_shadow', 'm68k_program_layers_dead',
        'window_layer_copy', 'window_refresh_flags', 'layer_clips_out', 'window_refresh',
        'window_layer_box_out', 'window_box_out', 'imsg_window_out',
        'setup_window_shadow', 'window_close_native', 'm68k_window_shadow', 'sync_window_box',
        'thunk_intuition_MoveWindow_w', 'thunk_intuition_SizeWindow_w', 'thunk_gfx_SetAPen'))
    boopsi = m68k / 'm68kemu_boopsi.c'
    parts.append(extract_function(boopsi, 'native_to_m68k'))
    attr = extract_function(boopsi, 'attr_out')
    parts.append(attr[:attr.index('    case STRINGA_TextVal:')] + '    }\n    (void)b;\n    return 0;\n}')
    parts.extend(extract_function(shadow, name) for name in (
        'sync_fields', 'screen_layerinfo_register',
        'm68k_same_screen', 'm68k_screen_bar',
        'm68k_screen_extras', 'shadow_destroy',
        'shadow_create', 'shadow_create_by_name'))
    parts.append(extract_function(boopsi, 'forget_object'))
    parts.append(re.search(r'(?m)^struct WindowClose\s*\{[^}]*\};', boopsi.read_text())[0])
    parts.extend(extract_function(boopsi, name) for name in (
        'window_closes_next', 'window_restore_port', 'window_close_prepare',
        'window_super_ready', 'window_unmap', 'window_super_finish',
        'window_close_method', 'window_close_finish'))
    method = extract_function(boopsi, 'do_method')
    cases = method[method.index('    case WM_CLOSE:'):method.index('    case WM_OPEN:')]
    parts.extend(['static IPTR class_close(struct M68KEmuContext *ctx, ULONG mo, APTR o, ULONG id)',
                  '{', '    IPTR r = 0;', '    switch (id)', '    {', cases, '    }', '    return r;', '}'])
    intuition = thunk_text.split('m68kemu_thunks_intuition_manual[] = {', 1)[1].split('};', 1)[0]
    entries = dict(re.findall(r'\{\s*(\d+),\s*(\w+)\s*\}', intuition))
    gadtools = thunk_text.split('m68kemu_thunks_gadtools_manual[] = {', 1)[1].split('};', 1)[0]
    gt = dict(re.findall(r'\{\s*(\d+),\s*(\w+)\s*\}', gadtools))
    for api, table, slot in (('BeginRefresh', entries, '354'), ('EndRefresh', entries, '366'),
                             ('GT_BeginRefresh', gt, '90'), ('GT_EndRefresh', gt, '96')):
        parts.append(extract_function(thunks, table[slot]))
        parts.append(f'#define CALL_{api} {table[slot]}')
    parts.append(extract_function(thunks, 'sysrequest_window'))
    parts.append(extract_function(thunks, 'layer_answer'))
    for slot in ('72', '282', '306', '312', '372', '510', '516'):
        parts.append(extract_function(thunks, entries[slot]))
    parts.extend(extract_function(thunks, name) for name in (
        'screen_forget', 'workbench_screen', 'thunk_intuition_CloseScreen',
        'thunk_intuition_CloseWorkBench_m', 'thunk_intuition_GetScreenData_m'))
    parts.append(extract_function(runtime, 'm68k_native_out'))
    parts.extend(extract_function(shadow, name) for name in (
        'm68k_to_native_taglist_typed', 'm68k_to_native_taglist'))
    parts.extend(extract_function(m68k / 'm68kemu_tags.c', name) for name in (
        'item_ok', 'next_item', 'm68k_next_tag'))
    parts.append(re.search(r'(?m)^struct M68KLayerBitMaps\b[^\n]*', thunk_text)[0])
    parts.extend(extract_function(thunks, name) for name in (
        'layer_program_hook', 'layer_backfill',
        'layer_info', 'layer_native_bitmap', 'layer_bitmap_screen', 'layer_screen_bitmap',
        'layer_bitmaps', 'layer_program_bytes', 'layer_own_list', 'layer_screen_list'))
    parts.append(re.search(r'(?m)^struct M68KNewLayer\s*\{[^}]*\};', thunk_text)[0])
    parts.extend(extract_function(thunks, name) for name in (
        'layer_list', 'layer_list_make', 'layer_list_used', 'layer_header', 'layer_own_bitmaps',
        'layer_begin', 'layer_start', 'layer_finish', 'layer_previous',
        'layer_hook_tag', 'layer_tag_begin', 'layer_tags'))
    for library, slots in (
        ('layers', (36, 42, 48, 54, 60, 66, 72, 78, 84, 90, 96, 102, 108, 114, 120, 132, 138,
                    150, 156, 162, 168, 174, 180, 186, 192, 198, 204, 210, 222, 228, 234, 240,
                    246, 258, 264)),
        ('graphics', (432, 438, 444, 450, 654))):
        table = installed(m68k, library)
        for slot in slots:
            path, name = table[slot]
            parts.append(extract_function(path, name))
            parts.append(f'#define {library}_{slot} {name}')
    parts.append(re.search(r'(?m)^struct screen_req\b[^}]*\};', thunk_text)[0])
    parts.append(extract_function(thunks, 'open_screen'))

    manual = graphics_table(thunk_text, 'manual')
    fallback = graphics_table(generated.read_text(), 'gen')
    for api, vector in (('DRAW', '246'), ('SETOUTLINEPEN', '978'),
                        ('SETWRITEMASK', '984')):
        path, name = (thunks, manual[vector]) if vector in manual else (
            generated, fallback[vector])
        parts.append(extract_function(path, name))
        parts.append(f'#define CALL_{api} {name}')

    (output / 'constants.inc').write_text('\n'.join(constants) + '\n')
    (output / 'thunks.inc').write_text('\n'.join(parts) + '\n')
    # Apart from the rest: it walks the task states, not the public screens.
    (output / 'answers.inc').write_text(extract_function(tasks, 'm68k_layer_answer_forget') + '\n')


def run(args, output):
    prepare(args.source_root.resolve(), output)
    if args.prepare_only:
        return 0
    exe = output / 'test_rastport_fields_in'
    command = shlex.split(args.cc) + [
        '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
        '-O1', '-g', '-I' + str(output),
        str(Path(__file__).with_name('test_rastport_fields_in.c')), '-o', str(exe),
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
    parser.add_argument('--prepare-only', action='store_true')
    args = parser.parse_args()
    if args.prepare_only and args.build_dir is None:
        parser.error('--prepare-only requires --build-dir')
    if args.build_dir:
        return run(args, args.build_dir.resolve())
    with tempfile.TemporaryDirectory(prefix='m68kemu-rastport-fields-in-') as name:
        return run(args, Path(name) / 'case')


if __name__ == '__main__':
    raise SystemExit(main())
