#include "chipset_sound_queue.h"

#include <string.h>

/* The emulated clock is the reference: sound follows it, never the reverse. The
 * card has a clock of its own, and the emulation may run a little slow, so the
 * number of samples made from one emulated second is adjusted until as much is
 * written as is played. The limits are about half a semitone. Beyond them the
 * emulation is too slow for sound, and gaps are honest. */
#define UNIT 100000000          /* the whole rate */
#define LIMIT (UNIT / 40)       /* 2.5% */
#define PULL 1000               /* for each frame too many: 1% for 20 ms */
#define LEARN 2                 /* the same, added up at each video frame */
#define SMOOTH 16               /* video frames */

void sound_queue_reset(struct SoundQueue *queue)
{
    memset(queue, 0, sizeof(*queue));
    queue->block = SOUND_BLOCK;
    queue->rate = queue->lowest = queue->highest = SOUND_RATE;
}

void sound_queue_write(struct SoundQueue *queue, const int16_t *frames, uint32_t count)
{
    uint32_t written = queue->written;
    uint32_t space = SOUND_QUEUE - (written - __atomic_load_n(&queue->taken, __ATOMIC_ACQUIRE));

    if (count > space) {
        queue->dropped += count - space;
        count = space;
    }
    for (uint32_t i = 0; i < count; i++, written++) {
        queue->frames[written % SOUND_QUEUE][0] = frames[i * 2u];
        queue->frames[written % SOUND_QUEUE][1] = frames[i * 2u + 1u];
    }
    __atomic_store_n(&queue->written, written, __ATOMIC_RELEASE);
}

static int64_t limited(int64_t value)
{
    return value > LIMIT ? LIMIT : value < -LIMIT ? -LIMIT : value;
}

uint32_t sound_queue_steer(struct SoundQueue *queue, uint32_t now)
{
    int32_t unplayed = (int32_t)(queue->written - __atomic_load_n(&queue->played, __ATOMIC_ACQUIRE));
    uint32_t since = now - __atomic_load_n(&queue->played_at, __ATOMIC_ACQUIRE);
    /* Whole blocks alone would be too coarse to steer by. */
    uint32_t part = since < queue->block * 1000u * 10u / (SOUND_RATE / 100u) ?
        since / 100u * SOUND_RATE / 10000u : queue->block;
    return sound_queue_steer_by(queue, (int64_t)unplayed - (int64_t)part - (int64_t)SOUND_TARGET);
}

uint32_t sound_queue_steer_by(struct SoundQueue *queue, int64_t excess)
{
    queue->average += (excess * PULL - queue->average) / SMOOTH;
    /* A card that stands still says nothing about its speed. What was learned
     * from it would slow the sound for long afterwards, and cause gaps. */
    if (excess < (int64_t)SOUND_TARGET)
        queue->drift = limited(queue->drift + excess * LEARN);
    queue->rate = (uint32_t)(SOUND_RATE -
        (int64_t)SOUND_RATE * limited(queue->average + queue->drift) / UNIT);
    if (queue->rate < queue->lowest)
        queue->lowest = queue->rate;
    if (queue->rate > queue->highest)
        queue->highest = queue->rate;
    return queue->rate;
}

uint32_t sound_queue_waiting(const struct SoundQueue *queue)
{
    return __atomic_load_n(&queue->written, __ATOMIC_ACQUIRE) - queue->taken;
}

bool sound_queue_take(struct SoundQueue *queue, int16_t *block)
{
    uint32_t waiting = sound_queue_waiting(queue);
    uint32_t taken = queue->taken;

    if (waiting < queue->block)
        return false;
    if (waiting > SOUND_LATE) {
        /* The card stood still. Go on with the present, not the past. */
        uint32_t old = waiting - (SOUND_TARGET - queue->block);

        queue->skipped += old;
        taken += old;
        __atomic_store_n(&queue->played, queue->played + old, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 0; i < queue->block; i++, taken++) {
        block[i * 2u] = queue->frames[taken % SOUND_QUEUE][0];
        block[i * 2u + 1u] = queue->frames[taken % SOUND_QUEUE][1];
    }
    __atomic_store_n(&queue->taken, taken, __ATOMIC_RELEASE);
    return true;
}

void sound_queue_block_started(struct SoundQueue *queue, uint32_t now)
{
    __atomic_store_n(&queue->played_at, now, __ATOMIC_RELEASE);
}

void sound_queue_block_played(struct SoundQueue *queue, uint32_t now)
{
    __atomic_store_n(&queue->played_at, now, __ATOMIC_RELEASE);
    __atomic_store_n(&queue->played, queue->played + queue->block, __ATOMIC_RELEASE);
}
