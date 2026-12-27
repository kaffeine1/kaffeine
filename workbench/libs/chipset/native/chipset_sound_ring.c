#include "chipset_sound_ring.h"

#include <string.h>

void sound_ring_reset(struct SoundRing *ring)
{
    memset(ring, 0, sizeof(*ring));
}

static void clear(struct SoundRing *ring, uint32_t from, uint32_t to)
{
    if (to - from > SOUND_QUEUE)
        from = to - SOUND_QUEUE;
    for (; from != to; from++)
        ring->frames[from % SOUND_QUEUE][0] = ring->frames[from % SOUND_QUEUE][1] = 0;
}

void sound_ring_moved(struct SoundRing *ring, uint32_t position)
{
    uint32_t before = ring->position;

    if ((int32_t)(position - before) <= 0)
        return;
    clear(ring, ring->cleared, position);
    ring->cleared = ring->position = position;
    if ((int32_t)(position - ring->written) > 0) {
        uint32_t from = (int32_t)(ring->written - before) > 0 ? ring->written : before;
        ring->silent += position - from;
        ring->gaps += !ring->missing;
        ring->missing = true;
    }
}

void sound_ring_write(struct SoundRing *ring, const int16_t *frames, uint32_t count)
{
    int32_t late = (int32_t)(ring->position - ring->written);

    if (late > 0) {
        /* The time of these has passed. A program that catches up is soon back in
         * its place, with its reserve. One that does not gets a new place. */
        uint32_t lost = (uint32_t)late < count ? (uint32_t)late : count;

        ring->written += lost;
        ring->dropped += lost;
        ring->late += lost;
        frames += lost * 2u;
        count -= lost;
        if (ring->late > SOUND_TARGET || (uint32_t)late > SOUND_QUEUE) {
            ring->written = ring->position + SOUND_TARGET;
            ring->late = 0;
        }
    }
    if (count == 0)
        return;
    ring->late = 0;
    ring->missing = false;
    if (ring->written + count - ring->position > SOUND_LATE) {
        /* The card stood still. Go on with the present, not the past. */
        uint32_t end = ring->written;

        ring->written = ring->position + SOUND_TARGET - count;
        ring->dropped += end - ring->written;
        clear(ring, ring->written, end);
    }
    for (uint32_t i = 0; i < count; i++, ring->written++) {
        ring->frames[ring->written % SOUND_QUEUE][0] = frames[i * 2u];
        ring->frames[ring->written % SOUND_QUEUE][1] = frames[i * 2u + 1u];
    }
}

void sound_ring_take(struct SoundRing *ring, int16_t *frames, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        frames[i * 2u] = ring->frames[(ring->position + i) % SOUND_QUEUE][0];
        frames[i * 2u + 1u] = ring->frames[(ring->position + i) % SOUND_QUEUE][1];
    }
    sound_ring_moved(ring, ring->position + count);
}
