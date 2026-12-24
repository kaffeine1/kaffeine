#!/usr/bin/env python3
# Copyright (C) 2026, The AROS Development Team. All rights reserved.
"""Exercise the exec SetExcept, AllocSignal and CreateMsgPort vectors against native doubles."""

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - developer-selected compiler
import tempfile

from run_trapalloc import extract_function, extract_layout_rows


def exec_vector(rom, lvo):
    # Dispatch searches the manual exec table before the generated table.
    for suffix in ('', '_gen'):
        path = rom / f'm68kemu_thunks{suffix}.c'
        table = path.read_text().split(
            f'const struct M68KThunkEntry m68kemu_thunks_exec{suffix}[] = {{', 1)[1].split('};', 1)[0]
        row = re.search(rf'\{{\s*{lvo},\s*(\w+)\s*\}}', table)
        if row:
            return extract_function(path, row[1])
    raise ValueError(f'Missing exec vector -{lvo}')


def run(args, output):
    rom = args.source_root / 'rom/m68kemu'
    fixture = Path(__file__).resolve().parent
    output.mkdir(parents=True, exist_ok=True)
    offsets = (rom / 'm68k_offsets.txt').read_text()
    field = re.search(r'^OFF\|Task\|tc_SigExcept\|(\d+)\|4\|', offsets, re.M)[1]
    layouts = (rom / 'm68kemu_shadow_layouts.h').read_text()
    parts = [f'enum {{ SIGEXCEPT_OFFSET = {field} }};\n']
    for name in ('Task', 'Process'):
        rows = extract_layout_rows(layouts, name)
        parts.append(f'static const struct Field {name}_fields[] = {{\n' +
                     ''.join('    {%s, %s},\n' % row for row in rows) + '};\n')
    parts.extend(extract_function(rom / 'm68kemu_intern.h', name) for name in
                 ('m68k_in_mem', 'm68k_read32', 'm68k_write_allowed', 'm68k_write32'))
    parts.append(extract_function(rom / 'm68kemu_tasks.c', 'm68k_task_shadow'))
    source = rom / 'm68kemu_thunks.c'
    parts.extend(extract_function(source, name) for name in
                 ('set_sig_except', 'm68k_signal_allocated'))
    parts.append(extract_function(rom / 'm68kemu_shadow.c', 'm68k_msgport_own'))
    parts.extend(exec_vector(rom, lvo) for lvo in (312, 330, 666))
    (output / 'setexcept.inc').write_text(''.join(parts))

    binary = output / 'test_setexcept'
    command = shlex.split(args.cc) + [
        '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
        '-Wno-unused-parameter', '-g', '-O1', '-I' + str(output),
        '-I' + str(fixture.parent / 'stubs'), '-I' + str(rom),
        str(fixture / 'test_setexcept.c'), '-o', str(binary)]
    if args.sanitize:
        command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    subprocess.run(command, check=True)  # nosec B603 - explicit compiler argument list
    subprocess.run([str(binary)], check=True)  # nosec B603 - fixture built above


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path, default=Path(__file__).resolve().parents[5])
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    if args.build_dir:
        run(args, args.build_dir.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix='m68kemu-setexcept-') as path:
            run(args, Path(path))


if __name__ == '__main__':
    main()
