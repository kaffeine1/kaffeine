# Copyright (C) 2026, The AROS Development Team. All rights reserved.
"""Where m68kemu's own 68k stubs are, for fixtures that name one or its range."""

import re


def stub_addresses(chipset):
    """Return the definitions of m68kemu_chipset.h that place the stubs, given its text."""
    result = []
    for name in ('M68KEMU_LOW_STUBS', 'M68KEMU_ROM_STUBS', 'M68KEMU_STUBS_SIZE', 'M68KEMU_STUBS'):
        found = re.findall(rf'(?m)^#define[ \t]+{name}[ \t]+[^\n]+', chipset)
        if len(found) != 1:
            raise ValueError(f'Expected one definition of {name} in m68kemu_chipset.h')
        result.append(found[0].split('/*')[0].rstrip())
    return result
