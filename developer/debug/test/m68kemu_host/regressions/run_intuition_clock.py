#!/usr/bin/env python3
"""Check that a program sees the time in IntuitionBase go on."""
# Copyright (C) 2026, The AROS Development Team. All rights reserved.

import argparse
import os
from pathlib import Path
import shlex
import subprocess  # nosec B404 - the developer selects the test compiler
import tempfile

from run_bitmap_result import extract_function

START = 'intuition_clock_start'


def run(args, output):
    bridge = args.source_root / 'rom/m68kemu'
    moira = args.moira_root or bridge / 'Moira'
    core = moira / 'Moira'
    if not (core / 'Moira.cpp').is_file():
        raise ValueError('Provide the checked-out Moira core with --moira-root')
    thunks = bridge / 'm68kemu_thunks.c'
    output.mkdir(parents=True, exist_ok=True)
    # A tree without it copies the time once, when the library is opened.
    (output / 'clock.inc').write_text(
        '#define CLOCK_RUNS 1\n' + extract_function(thunks, START)
        if START in thunks.read_text(encoding='latin-1') else '')

    compiler = shlex.split(args.cxx)
    sanitizer = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if args.sanitize else []
    common = compiler + ['-std=c++20', '-g'] + sanitizer
    objects = []
    for name in ('Moira', 'MoiraDebugger'):
        obj = output / (name + '.o')
        subprocess.run(common + ['-O0', '-c', str(core / (name + '.cpp')),
                                 '-o', str(obj)], check=True)  # nosec B603
        objects.append(str(obj))
    binary = output / 'test_intuition_clock'
    here = Path(__file__).resolve().parent
    subprocess.run(common + ['-O1', '-Wall', '-Wextra', '-Wno-unused-parameter', '-pthread',
                             '-I' + str(output), '-I' + str(here.parent / 'stubs'), '-I' + str(bridge),
                             '-idirafter', str(args.source_root / 'compiler/include'),
                             '-isystem', str(moira), str(here / 'test_intuition_clock.cpp'),
                             *objects, '-o', str(binary)], check=True)  # nosec B603
    subprocess.run([str(binary)], check=True)  # nosec B603 - runs the fixture built above


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path, default=Path(__file__).resolve().parents[5])
    parser.add_argument('--moira-root', type=Path)
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    if args.build_dir:
        run(args, args.build_dir.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix='m68kemu-intuition-clock-') as path:
            run(args, Path(path))


if __name__ == '__main__':
    main()
