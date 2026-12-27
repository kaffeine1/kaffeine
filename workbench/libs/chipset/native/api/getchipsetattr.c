#include "api.h"

/*****************************************************************************

    NAME
	GetChipsetAttr

    SYNOPSIS
	BOOL GetChipsetAttr(struct Chipset *chipset, ULONG attribute, UQUAD *value)

    LOCATION
	chipset.library

    FUNCTION
	Asks for one attribute of a chipset.

    INPUTS
	chipset   - from CreateChipsetA().
	attribute - CHIPSETA_Model, _Video, _ChipRAM, _ChipRAMSize, _SoundRate, _Time,
		    _ClockRate or _InterruptLevel.
	value     - where to put it. A pointer is stored as a number.

    RESULT
	FALSE, and *value unchanged, for another attribute.

    SEE ALSO
	CreateChipsetA()

*****************************************************************************/
BOOL GetChipsetAttr(struct Chipset *chipset, ULONG attribute, UQUAD *value)
{
    struct ChipsetState state = chipset_state(chipset->core);

    switch (attribute) {
    case CHIPSETA_Model:            *value = CHIPSET_ECS; break;
    case CHIPSETA_Video:            *value = CHIPSET_PAL; break;
    case CHIPSETA_ChipRAM:          *value = (IPTR)chipset->ram; break;
    case CHIPSETA_ChipRAMSize:      *value = chipset->ram_size; break;
    case CHIPSETA_SoundRate:        *value = chipset->sound_rate; break;
    case CHIPSETA_Time:             *value = state.time_cck; break;
    case CHIPSETA_ClockRate:        *value = chipset_clock_rate(chipset->core); break;
    case CHIPSETA_InterruptLevel:   *value = state.ipl; break;
    default:                        return FALSE;
    }
    return TRUE;
}
