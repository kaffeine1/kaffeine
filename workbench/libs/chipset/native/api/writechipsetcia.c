#include "api.h"

/*****************************************************************************

    NAME
	WriteChipsetCIA

    SYNOPSIS
	BOOL WriteChipsetCIA(struct Chipset *chipset, ULONG cia, ULONG reg, UBYTE value)

    LOCATION
	chipset.library

    FUNCTION
	Writes a register of one of the two CIAs.

    INPUTS
	chipset - from CreateChipsetA().
	cia     - 0 for CIA A, 1 for CIA B.
	reg     - 0 to 15.
	value   - the byte to write.

    RESULT
	FALSE for a wrong number.

    SEE ALSO
	ReadChipsetCIA()

*****************************************************************************/
BOOL WriteChipsetCIA(struct Chipset *chipset, ULONG cia, ULONG reg, UBYTE value)
{
    return cia <= 1 && reg <= 15 &&
        chipset_write(chipset->core, chipset_state(chipset->core).time_cck,
            (cia == 0 ? 0xbfe001 : 0xbfd000) + (reg << 8), 1, value) == CHIPSET_ACCESS_HANDLED;
}
