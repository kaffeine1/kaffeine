#include "api.h"

/*****************************************************************************

    NAME
	ChipsetKey

    SYNOPSIS
	BOOL ChipsetKey(struct Chipset *chipset, UBYTE code, BOOL down)

    LOCATION
	chipset.library

    FUNCTION
	Presses or releases a key of the emulated keyboard.

    INPUTS
	chipset - from CreateChipsetA().
	code    - raw key code, 0 to 0x77.
	down    - TRUE for pressed.

    RESULT
	FALSE for another code, or while 32 keys wait: try again later.

    SEE ALSO
	ReadChipsetCIA()

*****************************************************************************/
BOOL ChipsetKey(struct Chipset *chipset, UBYTE code, BOOL down)
{
    return chipset_key(chipset->core, code, down);
}
