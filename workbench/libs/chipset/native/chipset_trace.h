#ifndef CHIPSET_TRACE_H
#define CHIPSET_TRACE_H

/* Times of frames and sound blocks, for scripts/measure-playback.py --trace.
 * Without -DCHIPSET_TRACE nothing is compiled in. The processor's counter is
 * read directly because hosted AROS's own clock advances in steps of 5 ms. */
#ifdef CHIPSET_TRACE
#include <stdint.h>
#include <x86intrin.h>

#define CHIPSET_TRACE_SIZE (1u << 18)
struct ChipsetTraceRecord { uint64_t time; uint32_t a, b; char kind; };
extern struct ChipsetTraceRecord chipset_trace[CHIPSET_TRACE_SIZE];
extern uint32_t chipset_trace_count;

static inline void chipset_trace_add(char kind, uint32_t a, uint32_t b)
{
    uint32_t i = __atomic_fetch_add(&chipset_trace_count, 1u, __ATOMIC_RELAXED);
    if (i < CHIPSET_TRACE_SIZE)
        chipset_trace[i] = (struct ChipsetTraceRecord){__rdtsc(), a, b, kind};
}

/* The same small calculation every time, about 0.1 ms. When it takes longer, the
 * processor itself has become slower, whatever AROS or the emulation is doing. */
static inline uint32_t chipset_trace_yardstick(void)
{
    uint64_t start = __rdtsc(), value = start | 1u;
    for (int i = 0; i < 60000; i++)
        __asm__ volatile("imulq %0, %0" : "+r"(value));
    return (uint32_t)(__rdtsc() - start);
}

#ifdef CHIPSET_TRACE_DELAYS
/* Holds one frame in a hundred up by 10 to 100 ms. CHIPSET_TRACE_DELAYS is the
 * number of counts in a millisecond, measured by the script. */
static inline void chipset_trace_delay(uint32_t frame)
{
    if (frame < 200 || frame % 100 != 0)
        return;
    uint32_t length = 10 + frame / 100 % 10 * 10;
    uint64_t start = __rdtsc();
    chipset_trace_add('I', length, 0);
    while (__rdtsc() - start < (uint64_t)CHIPSET_TRACE_DELAYS * length)
        ;
}
#endif
#define TRACE(kind, a, b) chipset_trace_add(kind, (uint32_t)(a), (uint32_t)(b))
#else
#define TRACE(kind, a, b) ((void)0)
#endif

#endif
