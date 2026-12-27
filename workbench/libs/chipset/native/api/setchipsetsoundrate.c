#include "api.h"

/*****************************************************************************

    NAME
	SetChipsetSoundRate

    SYNOPSIS
	BOOL SetChipsetSoundRate(struct Chipset *chipset, ULONG rate)

    LOCATION
	chipset.library

    FUNCTION
	Sets how many pairs of samples make a second of the chipset's time. It
	takes effect at once and without a break, so a program can follow its
	sound card by small changes.

    INPUTS
	chipset - from CreateChipsetA().
	rate    - 8000 to 192000, or 0 for no sound.

    RESULT
	FALSE, and nothing changed, for another rate.

    SEE ALSO
	ReadChipsetSound()

*****************************************************************************/
BOOL SetChipsetSoundRate(struct Chipset *chipset, ULONG rate)
{
    if (!chipset_sound_rate(chipset->core, rate))
        return FALSE;
    chipset->sound_rate = rate;
    return TRUE;
}
