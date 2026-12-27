#include "api.h"

/*****************************************************************************

    NAME
	GetChipsetFrame

    SYNOPSIS
	BOOL GetChipsetFrame(struct Chipset *chipset, struct ChipsetFrame *frame)

    LOCATION
	chipset.library

    FUNCTION
	Describes the last complete picture. Ask when RunChipset() has
	returned CHIPSETEV_FRAME.

    INPUTS
	chipset - from CreateChipsetA().
	frame   - set cf_Size to sizeof(struct ChipsetFrame) first.

    RESULT
	FALSE when there is no picture, or cf_Size is too small.

    NOTES
	The pixels belong to the library and are valid until the next call for
	this chipset.

    SEE ALSO
	RunChipset(), cybergraphics.library/WritePixelArray()

*****************************************************************************/
BOOL GetChipsetFrame(struct Chipset *chipset, struct ChipsetFrame *frame)
{
    struct ChipsetImage picture;

    if (frame->cf_Size < sizeof(*frame) || !chipset_frame(chipset->core, &picture) ||
        picture.format != CHIPSET_PIXEL_XRGB32)
        return FALSE;
    frame->cf_Width = picture.width;
    frame->cf_Height = picture.height;
    frame->cf_BytesPerRow = picture.pitch;
    frame->cf_Flags = (picture.hires ? CHIPSETFRAMEF_HIRES : 0) |
        (picture.field == CHIPSET_FIELD_ODD ? CHIPSETFRAMEF_ODD : 0) |
        (picture.field == CHIPSET_FIELD_EVEN ? CHIPSETFRAMEF_EVEN : 0);
    frame->cf_Pad = 0;
    frame->cf_Pixels = (const ULONG *)picture.pixels;
    frame->cf_Number = picture.number;
    return TRUE;
}
