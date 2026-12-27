#ifndef CHIPSET_MIDI_H
#define CHIPSET_MIDI_H

#include <exec/types.h>
#include <stdint.h>
#include "chipset.h"

/* Sends what a program writes to its serial port to a CAMD cluster, as complete MIDI
 * messages, unchanged and in the program's own rhythm. From a process of its own:
 * CAMD may wait, and the caller is busy running the 68k program. */
struct ChipsetMidi;

struct ChipsetMidiTotals {
    ULONG messages, sysex;  /* sent */
    ULONG lost;             /* bytes for which there was no room */
    ULONG stray, cut;       /* bytes outside messages, and SysEx without an end */
    ULONG latest;           /* microseconds by which a message was late at most */
};

/* Delay is the milliseconds from a byte's place in emulated time to its sending: at
 * least a video frame and its variations. NULL when it cannot be; *reason says why.
 * *heard is FALSE when nothing receives on that cluster yet. */
struct ChipsetMidi *chipset_midi_open(CONST_STRPTR cluster, ULONG delay, BOOL *heard, const char **reason);
/* The words that were sent up to the emulated time time_cck, which is now. Never waits. */
void chipset_midi_write(struct ChipsetMidi *midi, const struct ChipsetSerialWord *words,
    ULONG count, uint64_t time_cck);
/* Sends what is left, ends all notes on the channels used, and gives CAMD back. */
void chipset_midi_close(struct ChipsetMidi *midi, struct ChipsetMidiTotals *totals);

#endif
