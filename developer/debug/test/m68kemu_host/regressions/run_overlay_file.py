#!/usr/bin/env python3
"""Run an overlaid program through the production RunFile(), up to its first instruction."""
# Copyright (C) 2027, The AROS Development Team. All rights reserved.
# RunFile(), the hunk loader, the file handles and the release of the context
# come verbatim from the bridge. The fixture stands for dos, the heap and the
# program. No AROS SDK, Moira checkout or emulated machine is needed.
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - the developer explicitly selects a compiler
import tempfile

from run_openlibrary_versions import extract_function


def prepare(args, output):
    bridge = args.source_root / 'rom/m68kemu'
    include = args.source_root / 'compiler/include'
    text = {name: (bridge / name).read_text() for name in (
        'm68kemu_intern.h', 'm68kemu_memory.c', 'm68kemu_offsets.h', 'm68kemu_run.c',
        'm68kemu_runtime.c', 'm68kemu_tasks.c', 'm68kemu_thunks.c')}
    parts = []

    def take(name, *functions):
        parts.extend(extract_function(text[name], function, name) for function in functions)

    def take_new(name, *functions):
        """What a tree without overlaid files lacks: there the cases fail, not the build."""
        take(name, *(f for f in functions if re.search(r'^\w.*\b' + f + r'\(', text[name], re.M)))

    take('m68kemu_intern.h', 'm68k_to_host', 'm68k_in_mem', 'm68k_read32', 'm68k_write_allowed', 'm68k_write32')
    take('m68kemu_memory.c', 'rd32', 'M68KEmu_LoadHunksFromMemory')
    take('m68kemu_runtime.c', 'fh_refused_line', 'm68k_fh_in', 'm68k_fh_project', 'm68k_fh_close')
    take_new('m68kemu_runtime.c', 'm68k_overlay_attach', 'm68k_overlay_close')
    take('m68kemu_tasks.c', 'm68k_context_release')
    take('m68kemu_thunks.c', 'thunk_dos_Close', 'thunk_dos_Seek')
    take_new('m68kemu_run.c', 'trace_select')
    start = text['m68kemu_run.c'].index('        AROS_LH4(LONG, RunFile,')
    parts.append(text['m68kemu_run.c'][start:])

    headers = '\n'.join(list(text.values()) + [(include / name).read_text(encoding='latin-1') for name in (
        'dos/dos.h', 'dos/dosasl.h', 'dos/doshunks.h', 'exec/nodes.h', 'exec/ports.h')])
    record = re.search(r'^struct M68KFileHandle\s*\{.*?^\};', text['m68kemu_intern.h'], re.M | re.S)
    used = ''.join(parts) + Path(__file__).with_name('test_overlay_file.cpp').read_text()
    defined = {m[1]: m[0] for m in re.finditer(r'^[ \t]*#define[ \t]+(\w+)[ \t]+[^\n/]+', headers, re.M)}
    names = sorted(name for name in set(re.findall(r'\b[A-Z][A-Z0-9_]+\b', used)) if name in defined and re.match(
        r'HUNK_|OVERLAY_|M68K_|M68KEMU_(HANDLE_BASE|MAX_HANDLES)|ERROR_|DOS(TRUE|FALSE)|OFFSET_|'
        r'MODE_OLDFILE|SHARED_LOCK|NT_MSGPORT|PA_IGNORE', name))
    output.mkdir(parents=True, exist_ok=True)
    (output / 'constants.inc').write_text(
        ''.join(defined[name].strip() + '\n' for name in names) + record[0] + '\n')
    (output / 'production.inc').write_text('\n'.join(parts))


def run(args, output):
    prepare(args, output)
    if args.prepare_only:
        return
    sanitizer = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if args.sanitize else []
    command = shlex.split(args.cxx) + [
        '-std=c++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
        '-Wno-unused-parameter', '-g', '-O1', '-I' + str(output),
        str(Path(__file__).with_name('test_overlay_file.cpp')),
        '-o', str(output / 'test_overlay_file')] + sanitizer
    subprocess.run(command, check=True)  # nosec B603 - developer-selected compiler argv
    env = os.environ.copy()
    env.setdefault('ASAN_OPTIONS', 'detect_leaks=0')
    subprocess.run([str(output / 'test_overlay_file')], check=True, env=env)  # nosec B603 - binary built above


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path, default=Path(__file__).resolve().parents[5])
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--prepare-only', action='store_true',
                        help='write the extracted sources and stop: no compiler, no run')
    args = parser.parse_args()
    if args.build_dir:
        run(args, args.build_dir.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix='m68kemu-overlay-file-') as path:
            run(args, Path(path))


if __name__ == '__main__':
    main()
