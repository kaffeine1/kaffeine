#!/usr/bin/env python3
"""Check that a program's LockIBase() does not outlive the task that took it."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess  # nosec B404 - the developer selects the host compiler
import tempfile

from run_bitmap_result import extract_function

END = 'm68k_ibase_task_end'
VECTORS = {'LOCK': 414, 'UNLOCK': 420}


def table(text, kind):
    """The vectors of intuition in one of the two thunk tables."""
    body = text.split(f'm68kemu_thunks_intuition_{kind}[] = {{', 1)[1].split('};', 1)[0]
    return {int(lvo): name for lvo, name in re.findall(r'\{\s*(\d+)\s*,\s*(\w+)\s*\}', body)}


def ends(source):
    """Where a task leaves the program, and whether it gives the lock back before its input handlers go."""
    count = given = 0
    for name in ('m68kemu_tasks.c', 'm68kemu_moira.cpp'):
        text = (source / name).read_text(encoding='latin-1')
        count += len(re.findall(r'(?m)^    m68k_input_task_end\(ctx\);', text))
        given += len(re.findall(r'(?m)^    ' + END + r'\(ctx\);\n    m68k_input_task_end\(ctx\);', text))
    return count, given


def run(args, output):
    bridge = args.source_root.resolve() / 'rom/m68kemu'
    manual_source, generated_source = bridge / 'm68kemu_thunks.c', bridge / 'm68kemu_thunks_gen.c'
    text = manual_source.read_text(encoding='latin-1')
    manual = table(text, 'manual')
    generated = table(generated_source.read_text(encoding='latin-1'), 'gen')
    parts = []
    for api, vector in VECTORS.items():
        name = manual.get(vector) or generated[vector]
        parts.append(extract_function(manual_source if vector in manual else generated_source, name))
        parts.append(f'#define CALL_{api} {name}')
    # A tree without it leaves the lock to a task that is gone.
    if re.search(r'(?m)^void ' + END + r'\(', text):
        parts.append(extract_function(manual_source, END))
    else:
        parts.append(f'static void {END}(struct M68KEmuContext *ctx) {{ (void)ctx; }}')
    count, given = ends(bridge)
    parts.append(f'#define TASK_ENDS {count}\n#define TASK_ENDS_WITH_RELEASE {given}')
    output.mkdir(parents=True, exist_ok=True)
    (output / 'ibase_lock.inc').write_text('\n'.join(parts) + '\n')
    exe = output / 'test_ibase_lock'
    command = shlex.split(args.cc) + [
        '-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
        '-O1', '-g', '-I' + str(output), str(Path(__file__).with_name('test_ibase_lock.c')), '-o', str(exe),
    ]
    if args.sanitize:
        command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    subprocess.run(command, check=True)  # nosec B603
    return subprocess.run([str(exe)]).returncode  # nosec B603


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path, default=Path(__file__).resolve().parents[5])
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    if args.build_dir:
        return run(args, args.build_dir.resolve())
    with tempfile.TemporaryDirectory(prefix='m68kemu-ibase-lock-') as name:
        return run(args, Path(name))


if __name__ == '__main__':
    raise SystemExit(main())
