#include "api.h"

/*****************************************************************************

    NAME
	ReadChipsetCIA

    SYNOPSIS
	UBYTE ReadChipsetCIA(struct Chipset *chipset, ULONG cia, ULONG reg)

    LOCATION
	chipset.library

    FUNCTION
	Reads a register of one of the two CIAs, with its side effects.

    INPUTS
	chipset - from CreateChipsetA().
	cia     - 0 for CIA A, 1 for CIA B.
	reg     - 0 to 15.

    RESULT
	The register, or 0 for a wrong number.

    SEE ALSO
	WriteChipsetCIA()

*****************************************************************************/
UBYTE ReadChipsetCIA(struct Chipset *chipset, ULONG cia, ULONG reg)
{
    uint32_t value = 0;

    if (cia > 1 || reg > 15)
        return 0;
    chipset_read(chipset->core, chipset_state(chipset->core).time_cck, (cia == 0 ? 0xbfe001 : 0xbfd000) + (reg << 8), 1, &value);
    return value;
}
