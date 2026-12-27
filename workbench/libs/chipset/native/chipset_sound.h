#ifndef CHIPSET_SOUND_H
#define CHIPSET_SOUND_H

#include <exec/types.h>
#include <stdint.h>

/* Plays sound through unit 0 of ahi.device, shared with other programs, from a
 * process of its own: the caller is busy running the 68k program. */
struct ChipsetSound;

#define CHIPSET_SOUND_RATE 44100    /* to begin with */

struct ChipsetSoundTotals {
    ULONG played;           /* milliseconds */
    ULONG gaps;             /* times the sound ran out and began again */
    ULONG dropped;          /* milliseconds never played */
    ULONG lowest, highest;  /* rates asked for */
    LONG error;             /* AHI's, when it stopped playing; or 0 */
};

/* NULL when there is no sound output; *reason says why. Without a sound card AHI
 * falls back to a driver that plays nothing. That counts as none, unless the
 * caller (a test) accepts silence. */
struct ChipsetSound *chipset_sound_open(BOOL silence, const char **reason);
/* One video frame's sound. Never waits. Returns the rate to go on with. */
ULONG chipset_sound_write(struct ChipsetSound *sound, const int16_t *frames, ULONG count);
/* Microseconds of silence in all the gaps that have ended; it wraps. It grows inside
 * chipset_sound_write(), when that has filled the queue again. */
uint32_t chipset_sound_silence(const struct ChipsetSound *sound);
BOOL chipset_sound_playing(const struct ChipsetSound *sound);
/* Returns after ahi.device was given back. */
void chipset_sound_close(struct ChipsetSound *sound, struct ChipsetSoundTotals *totals);

#endif
