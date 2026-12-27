#include "api.h"

/*****************************************************************************

    NAME
	RunChipset

    SYNOPSIS
	ULONG RunChipset(struct Chipset *chipset, ULONG events, UQUAD until)

    LOCATION
	chipset.library

    FUNCTION
	Lets the chipset's time pass. Copper, Blitter, display, sound, timers
	and interrupts happen in their proper order. Real time plays no part.

    INPUTS
	chipset - from CreateChipsetA().
	events  - CHIPSETEV_FRAME and CHIPSETEV_INTERRUPT: stop there. 0 stops
		  at none.
	until   - a time in colour clocks since the last reset, or CHIPSET_FOREVER,
		  which needs at least one event.

    RESULT
	The wanted events that happened at the time now reached, or 0 when
	"until" was reached without any. CHIPSETEV_FAULT is reported unasked.

    NOTES
	A time in the past does nothing, nor does CHIPSET_FOREVER without an
	event. An interrupt counts when it is raised, not while it stays
	raised: one raised by WriteChipsetReg(), or during a call that did not
	ask for it, is not reported later. Waiting for interrupts costs more
	while the Copper or the Blitter is busy.

    SEE ALSO
	GetChipsetFrame(), ReadChipsetSound(), GetChipsetAttr()

*****************************************************************************/
ULONG RunChipset(struct Chipset *chipset, ULONG events, UQUAD until)
{
    uint32_t wanted = (events & CHIPSETEV_FRAME ? CHIPSET_RUN_FRAME : 0) |
        (events & CHIPSETEV_INTERRUPT ? CHIPSET_RUN_INTERRUPT : 0);

    if (until == CHIPSET_FOREVER && wanted == 0)
        return 0;
    uint32_t happened = chipset_run(chipset->core, until, wanted);
    return (happened & CHIPSET_RUN_FRAME ? CHIPSETEV_FRAME : 0) |
        (happened & CHIPSET_RUN_INTERRUPT ? CHIPSETEV_INTERRUPT : 0) |
        (happened & CHIPSET_RUN_FAULT ? CHIPSETEV_FAULT : 0);
}
