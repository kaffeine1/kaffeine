#ifndef CHIPSET_WINDOW_H
#define CHIPSET_WINDOW_H

#include <exec/types.h>
#include "chipset_frames.h"

/* Presents frames in a window on the default public screen, from a process of
 * its own: the caller is busy running the 68k program. */
struct ChipsetWindow;

struct ChipsetWindowTotals {
    ULONG received, presented;
    BOOL closed;                    /* by the user */
};

/* NULL when there is no window; *reason says why. */
struct ChipsetWindow *chipset_window_open(CONST_STRPTR title, const char **reason);
/* Takes a copy. NULL shows nothing new. FALSE when the user closed the window. */
BOOL chipset_window_frame(struct ChipsetWindow *window, const struct ChipsetImage *frame);
/* For when no frames come. */
BOOL chipset_window_closed(const struct ChipsetWindow *window);
/* Appends keys pressed while the window was active, as ChipsetFrameSink has them.
 * Keys still held when it stops being active are released. */
void chipset_window_keys(struct ChipsetWindow *window, struct ChipsetFrameSink *sink);
/* Sets the controllers of the sink: the mouse over the active window in port 0,
 * and in port 1 a joystick made of the cursor keys and the right Alt key. */
void chipset_window_ports(struct ChipsetWindow *window, struct ChipsetFrameSink *sink);
/* Returns after the window and its process are gone. */
void chipset_window_close(struct ChipsetWindow *window, struct ChipsetWindowTotals *totals);

#endif
