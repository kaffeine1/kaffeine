#!/usr/bin/env python3
# Copyright (C) 2026, The AROS Development Team. All rights reserved.
"""Run the device softint cases from the shared host fixture."""

import argparse
import os
from pathlib import Path
import sys
import tempfile

sys.dont_write_bytecode = True
from run_device_ioreqs_cleanup import run


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    args.source_root = Path(__file__).resolve().parents[5]
    args.cc = os.environ.get('CC', 'cc')
    args.prepare_only = False
    with tempfile.TemporaryDirectory(prefix='m68kemu-device-softint-') as scratch:
        return run(args, Path(scratch), soft_only=True)


if __name__ == '__main__':
    raise SystemExit(main())
