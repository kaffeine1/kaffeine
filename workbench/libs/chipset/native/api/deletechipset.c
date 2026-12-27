#include "api.h"
#include <proto/exec.h>

/*****************************************************************************

    NAME
	DeleteChipset

    SYNOPSIS
	void DeleteChipset(struct Chipset *chipset)

    LOCATION
	chipset.library

    FUNCTION
	Ends a chipset and frees what the library allocated for it, its Chip
	RAM included.

    INPUTS
	chipset - from CreateChipsetA(), or NULL.

    NOTES
	Your own Chip RAM (CHIPSETA_ChipRAM) stays yours. An interrupt hook is
	called once more if the level was not 0.

    SEE ALSO
	CreateChipsetA()

*****************************************************************************/
void DeleteChipset(struct Chipset *chipset)
{
    if (chipset == NULL)
        return;
    chipset_api_leave(chipset);
    chipset_close(chipset->core);
    if (chipset->ram_owned)
        FreeVec(chipset->ram);
    FreeVec(chipset);
}
