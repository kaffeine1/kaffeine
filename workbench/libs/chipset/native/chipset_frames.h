#ifndef CHIPSET_FRAMES_H
#define CHIPSET_FRAMES_H

#include <exec/tasks.h>
#include "chipset.h"

/* Private experiment: how pictures and sound leave the running program. The chips
 * only call output(); who presents them, and how, is the receiver's business.
 * m68kemu.library has no part in it: see src/chipset_m68kemu.c. */

/* What one video frame produced. Valid during the call only. */
struct ChipsetOutput {
    uint64_t time_cck;                  /* emulated time, in colour clocks */
    const struct ChipsetImage *frame;   /* NULL when nothing is displayed */
    const int16_t *sound;               /* pairs, left then right */
    uint32_t sound_frames;              /* the sound that ends at time_cck */
    const struct ChipsetSerialWord *serial; /* sent since the last output */
    uint32_t serial_words, serial_lost;     /* lost: since the program started */
};

struct ChipsetFrameSink {
    struct ChipsetFrameSink *next;  /* chipset.library's while registered */
    struct Task *task;              /* only programs this task runs */
    void *opaque;
    /* Samples a second, or 0 for no sound. Set when the program starts; output()
     * may change it to another rate, which applies from there on. */
    uint32_t sound_rate;
    /* Keys for the program, oldest first: raw codes, plus 0x80 when released.
     * output() may append some; those the chipset has taken are removed. */
    UBYTE keys[16];
    ULONG key_count;
    /* Runs on the task that executes 68k code, between two instructions, once
     * for each video frame. FALSE stops the program. NULL: nothing is shown. */
    BOOL (*output)(void *opaque, const struct ChipsetOutput *output);
    /* How many programs of the task were given chips of this library while the sink
     * was registered. Still 0 after a program has run: m68kemu.library did not ask
     * for them, and the program ran on other chips. */
    ULONG programs;
    /* The controllers in ports 0 and 1 as chipset_port() takes them: the
     * direction counters and the CHIPSET_BUTTON_ bits. output() may change
     * them; the chipset looks after every output(). */
    UWORD port_counters[2];
    UBYTE port_buttons[2];
};

/* chipset.library's private vector for the sinks: ChipsetExperimentFrames(sink, add). */
#define CHIPSET_EXPERIMENT_FRAMES 19

/* And the one for the programs of a registered sink: ChipsetExperimentPrograms(sink, what)
 * returns how many still have their chips. A program has them until the last of its
 * processes has ended, which may be long after its first one returned. */
#define CHIPSET_EXPERIMENT_PROGRAMS 20
#define CHIPSET_PROGRAMS_RETURNED   1   /* the first process of each has returned */
#define CHIPSET_PROGRAMS_END        2   /* they must end, as when output() returns FALSE */

#endif
