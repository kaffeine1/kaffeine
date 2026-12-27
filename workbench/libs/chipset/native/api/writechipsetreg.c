#include "api.h"

/*****************************************************************************

    NAME
	WriteChipsetReg

    SYNOPSIS
	BOOL WriteChipsetReg(struct Chipset *chipset, ULONG offset, UWORD value)

    LOCATION
	chipset.library

    FUNCTION
	Writes a register now, with the effect it has on an Amiga.

    INPUTS
	chipset - from CreateChipsetA().
	offset  - CREG_... or another even offset below 0x200.
	value   - the word to write.

    RESULT
	FALSE for an offset that cannot be written.

    NOTES
	Pointers take two writes, the high word first. No time passes.

    SEE ALSO
	ReadChipsetReg(), RunChipset()

*****************************************************************************/
BOOL WriteChipsetReg(struct Chipset *chipset, ULONG offset, UWORD value)
{
    return offset < 0x200 && (offset & 1) == 0 &&
        chipset_write(chipset->core, chipset_state(chipset->core).time_cck, 0xdff000 + offset, 2, value) == CHIPSET_ACCESS_HANDLED;
}
