#ifndef CHIPSET_SOUND_RING_H
#define CHIPSET_SOUND_RING_H

#include "chipset_sound_queue.h"

/* EXPERIMENT, see docs/sound-buffering.md. Memory that the mixer plays in a circle, or
 * takes from pass by pass. Every sample has its place in time; the writer puts it
 * there a little before the mixer arrives. What was played becomes silence, so that a
 * late writer is heard as silence for exactly the time that is missing, and nothing waits
 * for a block to end. No AROS code, so Linux can test it.
 *
 * Counters run freely. The caller sees to it that only one of these runs at a time. */
struct SoundRing {
    int16_t frames[SOUND_QUEUE][2];
    uint32_t written;           /* the place of the next sample */
    uint32_t cleared;           /* everything before it is silence again */
    uint32_t position;          /* the mixer's */
    uint32_t gaps, silent;      /* times that sound was missing, and samples of it */
    uint32_t dropped;           /* samples that came too late or were too many */
    uint32_t late;              /* dropped in a row for being late */
    bool missing;
};

void sound_ring_reset(struct SoundRing *ring);
/* The mixer has taken everything before this place. */
void sound_ring_moved(struct SoundRing *ring, uint32_t position);
void sound_ring_write(struct SoundRing *ring, const int16_t *frames, uint32_t count);
/* For a mixer that takes copies: the next samples, and moves on. */
void sound_ring_take(struct SoundRing *ring, int16_t *frames, uint32_t count);

#endif
