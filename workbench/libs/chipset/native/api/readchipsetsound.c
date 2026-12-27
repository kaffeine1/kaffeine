#include "api.h"

/*****************************************************************************

    NAME
	ReadChipsetSound

    SYNOPSIS
	ULONG ReadChipsetSound(struct Chipset *chipset, WORD *samples, ULONG count)

    LOCATION
	chipset.library

    FUNCTION
	Moves sound that has been made to your memory.

    INPUTS
	chipset - from CreateChipsetA().
	samples - room for count pairs, left then right, signed 16 bits.
	count   - pairs.

    RESULT
	How many pairs were moved; fewer when there are no more.

    NOTES
	The library keeps 8192 pairs and then loses the oldest. Read at least
	once for each picture.

    SEE ALSO
	SetChipsetSoundRate(), RunChipset()

*****************************************************************************/
ULONG ReadChipsetSound(struct Chipset *chipset, WORD *samples, ULONG count)
{
    return chipset_sound_read(chipset->core, samples, count);
}
