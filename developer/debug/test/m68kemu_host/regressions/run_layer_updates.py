#!/usr/bin/env python3
# Copyright (C) 2026, The AROS Development Team. All rights reserved.
"""Exercise the installed layers.library update vectors."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess  # nosec B404 - developer-selected compiler
import tempfile

from run_callbacks import installed, prepare_common
from run_bitmap_result import extract_function


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[5]
    emu = root / 'rom/m68kemu'
    table = installed(emu, 'layers')
    with tempfile.TemporaryDirectory(prefix='m68kemu-layer-updates-') as tmp:
        out = Path(tmp)
        prepare_common(root, emu, out)
        parts = []
        for slot in (48, 54, 60, 66, 72, 78, 84, 126, 168, 174, 180, 222, 228, 246):
            path, name = table[slot]
            parts.append(extract_function(path, name))
            parts.append(f'#define layers_{slot} {name}\n')
        (out / 'updates.inc').write_text(''.join(parts))
        fixture = Path(__file__).with_name('test_layer_updates.c')
        binary = out / 'updates'
        command = shlex.split(os.environ.get('CC', 'cc'))
        command += ['-std=c99', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                    '-Wno-unused-function', '-g', '-O1', '-I' + tmp]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
        subprocess.run(command + [str(fixture), '-o', str(binary)], check=True)  # nosec B603
        subprocess.run([str(binary)], check=True)  # nosec B603


if __name__ == '__main__':
    main()
