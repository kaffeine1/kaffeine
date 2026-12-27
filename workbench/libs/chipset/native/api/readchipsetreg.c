#include "api.h"

/*****************************************************************************

    NAME
	ReadChipsetReg

    SYNOPSIS
	UWORD ReadChipsetReg(struct Chipset *chipset, ULONG offset)

    LOCATION
	chipset.library

    FUNCTION
	Reads a register now, with every side effect it has on an Amiga.

    INPUTS
	chipset - from CreateChipsetA().
	offset  - CREG_... or another even offset below 0x200.

    RESULT
	The register, or 0 for a wrong offset.

    NOTES
	No time passes.

    SEE ALSO
	WriteChipsetReg(), RunChipset()

*****************************************************************************/
UWORD ReadChipsetReg(struct Chipset *chipset, ULONG offset)
{
    uint32_t value = 0;

    if (offset >= 0x200 || (offset & 1) != 0)
        return 0;
    chipset_read(chipset->core, chipset_state(chipset->core).time_cck, 0xdff000 + offset, 2, &value);
    return value;
}
