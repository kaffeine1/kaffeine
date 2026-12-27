#include "api.h"

/*****************************************************************************

    NAME
	ResetChipset

    SYNOPSIS
	void ResetChipset(struct Chipset *chipset)

    LOCATION
	chipset.library

    FUNCTION
	Puts the chipset in the state after power-on. Its time starts again at
	0. Chip RAM and the sound rate are kept.

    INPUTS
	chipset - from CreateChipsetA().

    SEE ALSO
	CreateChipsetA(), RunChipset()

*****************************************************************************/
void ResetChipset(struct Chipset *chipset)
{
    chipset_reset(chipset->core);
    chipset_sound_rate(chipset->core, chipset->sound_rate);
}
