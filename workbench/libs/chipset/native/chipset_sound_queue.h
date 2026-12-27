#ifndef CHIPSET_SOUND_QUEUE_H
#define CHIPSET_SOUND_QUEUE_H

#include <stdbool.h>
#include <stdint.h>

/* The sound on its way from the emulated chipset to the sound card, and the
 * control that keeps the two in step. No AROS code, so Linux can test it.
 *
 * One task writes and one reads; neither ever waits for the other. */

#define SOUND_RATE   44100u     /* what the card plays; AHI's own default */
#define SOUND_BLOCK  1323u      /* 30 ms: the reader takes blocks, two at a time */
#define SOUND_BLOCK_MOST 1764u  /* 40 ms, for the experiment in docs/sound-buffering.md */
#define SOUND_TARGET 4410u      /* 100 ms: written and not yet played */
#define SOUND_QUEUE  16384u     /* a power of two; 370 ms */
#define SOUND_LATE   6615u      /* 150 ms; more than this waiting is old sound */

struct SoundQueue {
    int16_t frames[SOUND_QUEUE][2];
    uint32_t block;             /* SOUND_BLOCK, unless changed after the reset */
    uint32_t written;           /* counters run freely; only the writer adds here */
    uint32_t taken, played;     /* and only the reader here */
    uint32_t played_at;         /* when, in microseconds */
    uint32_t dropped;           /* by the writer, when the queue was full */
    uint32_t skipped;           /* by the reader, when it was late */
    /* The writer's: hundredths of a millionth of the rate. */
    int64_t average, drift;
    uint32_t rate, lowest, highest;
};

void sound_queue_reset(struct SoundQueue *queue);
/* Writer. Drops what does not fit. */
void sound_queue_write(struct SoundQueue *queue, const int16_t *frames, uint32_t count);
/* Writer, after each video frame while the card plays: the rate to produce at.
 * Times are in microseconds, from any start, and may wrap. */
uint32_t sound_queue_steer(struct SoundQueue *queue, uint32_t now);
/* The same, for a caller that knows how much more than SOUND_TARGET is unplayed. */
uint32_t sound_queue_steer_by(struct SoundQueue *queue, int64_t excess);
/* Reader. */
uint32_t sound_queue_waiting(const struct SoundQueue *queue);
bool sound_queue_take(struct SoundQueue *queue, int16_t *block);
/* Reader: a block began to play, either the first or after another ended. */
void sound_queue_block_started(struct SoundQueue *queue, uint32_t now);
void sound_queue_block_played(struct SoundQueue *queue, uint32_t now);

#endif
