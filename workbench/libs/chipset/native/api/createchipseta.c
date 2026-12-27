#include "api.h"
#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/utility.h>
#include <utility/hooks.h>

static void memory_changed(void *opaque, uint32_t offset, uint32_t length)
{
    struct Chipset *chipset = opaque;
    struct ChipsetMemoryMsg message = {offset, length};

    if (chipset->memory != NULL)
        CallHookPkt(chipset->memory, chipset, &message);
}

static void level_changed(void *opaque, uint8_t level)
{
    struct Chipset *chipset = opaque;
    struct ChipsetInterruptMsg message = {level};

    if (chipset->interrupt != NULL)
        CallHookPkt(chipset->interrupt, chipset, &message);
}

/*****************************************************************************

    NAME
	CreateChipsetA

    SYNOPSIS
	struct Chipset *CreateChipsetA(ULONG *error, struct TagItem *tags)

    LOCATION
	chipset.library

    FUNCTION
	Creates a complete chipset with its own Chip RAM and its own clock, at
	time 0 and in the state after power-on. Nothing happens until
	RunChipset(), and no real hardware is touched.

    INPUTS
	error - where to put a CHIPSETERR_ code, or NULL.
	tags  - CHIPSETA_Model: CHIPSET_ECS (default). Others are not supported yet.
		CHIPSETA_Video: CHIPSET_PAL (default). Others are not supported yet.
		CHIPSETA_ChipRAMSize: 524288 (default) or 1048576.
		CHIPSETA_ChipRAM: UBYTE *, your own memory of that size. It must outlast
		    the chipset and is not cleared. By default the library
		    allocates cleared memory; ask for it with GetChipsetAttr().
		CHIPSETA_SoundRate: 8000 to 192000, or 0 for no sound (default).
		CHIPSETA_InterruptHook: struct Hook *, called with a struct
		    ChipsetInterruptMsg when the interrupt level changes.
		CHIPSETA_MemoryHook: struct Hook *, called with a struct
		    ChipsetMemoryMsg after DMA has written to Chip RAM.

    RESULT
	The chipset, or NULL and a reason in *error. A tag in the library's
	range that it does not know is an error, never ignored.

    NOTES
	Hooks run inside the call that causes them and must not call the
	library for that chipset. Use a chipset from one task at a time.

    SEE ALSO
	DeleteChipset(), RunChipset(), GetChipsetAttr()

*****************************************************************************/
struct Chipset *CreateChipsetA(ULONG *error, struct TagItem *tags)
{
    struct TagItem *state = tags, *tag;
    struct ChipsetConfig config = {.profile = CHIPSET_PROFILE_RIGEL, .dma_changed = memory_changed, .set_ipl = level_changed};
    struct Chipset *chipset = AllocVec(sizeof(*chipset), MEMF_PUBLIC | MEMF_CLEAR);
    ULONG reason = CHIPSETERR_None;

    if (chipset == NULL) {
        reason = CHIPSETERR_NoMemory;
        goto out;
    }
    chipset->ram_size = 0x80000;
    while (reason == CHIPSETERR_None && (tag = NextTagItem(&state)) != NULL) {
        switch (tag->ti_Tag) {
        case CHIPSETA_Model:
            reason = tag->ti_Data == CHIPSET_ECS ? CHIPSETERR_None :
                tag->ti_Data == CHIPSET_OCS ? CHIPSETERR_Unsupported : CHIPSETERR_BadValue;
            break;
        case CHIPSETA_Video:
            reason = tag->ti_Data == CHIPSET_PAL ? CHIPSETERR_None :
                tag->ti_Data == CHIPSET_NTSC ? CHIPSETERR_Unsupported : CHIPSETERR_BadValue;
            break;
        case CHIPSETA_ChipRAMSize:
            chipset->ram_size = tag->ti_Data;
            if (tag->ti_Data != 0x80000 && tag->ti_Data != 0x100000)
                reason = CHIPSETERR_BadValue;
            break;
        case CHIPSETA_ChipRAM:
            chipset->ram = (UBYTE *)tag->ti_Data;
            if (chipset->ram == NULL)
                reason = CHIPSETERR_BadValue;
            break;
        case CHIPSETA_SoundRate:
            chipset->sound_rate = tag->ti_Data;
            if (tag->ti_Data != 0 && (tag->ti_Data < 8000 || tag->ti_Data > 192000))
                reason = CHIPSETERR_BadValue;
            break;
        case CHIPSETA_InterruptHook:
            chipset->interrupt = (struct Hook *)tag->ti_Data;
            break;
        case CHIPSETA_MemoryHook:
            chipset->memory = (struct Hook *)tag->ti_Data;
            break;
        default:
            if (tag->ti_Tag >= CHIPSETA_Dummy && tag->ti_Tag < CHIPSETA_End)
                reason = CHIPSETERR_Unsupported;
        }
    }
    if (reason != CHIPSETERR_None)
        goto out;
    if (chipset->ram == NULL) {
        chipset->ram = AllocVec(chipset->ram_size, MEMF_PUBLIC | MEMF_CLEAR);
        chipset->ram_owned = TRUE;
        if (chipset->ram == NULL) {
            reason = CHIPSETERR_NoMemory;
            goto out;
        }
    }
    config.chip_ram = chipset->ram;
    config.chip_ram_size = chipset->ram_size;
    config.opaque = chipset;
    chipset->core = chipset_open(&config);
    if (chipset->core == NULL || !chipset_sound_rate(chipset->core, chipset->sound_rate)) {
        reason = CHIPSETERR_NoMemory;
        goto out;
    }
    if (!chipset_api_enter(chipset))
        reason = CHIPSETERR_InUse;
out:
    if (error != NULL)
        *error = reason;
    if (reason != CHIPSETERR_None && chipset != NULL) {
        chipset_close(chipset->core);
        if (chipset->ram_owned)
            FreeVec(chipset->ram);
        FreeVec(chipset);
        chipset = NULL;
    }
    return chipset;
}
