/* Copyright (C) 2026, The AROS Development Team. All rights reserved.

   Guest Exec heap alignment, partial frees and pins through the production
   allocation thunks. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t UBYTE;
typedef uint32_t ULONG;
typedef uintptr_t IPTR;
typedef int BOOL;
#define TRUE 1
#define FALSE 0
#define bug(...) ((void)0)

#include "constants.inc"
#include "heap_constants.inc"
#include "heap_records.inc"

struct M68KHeapRegion { ULONG start, end, free, avail, mh; };
struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size, heap_start, heap_end;
    struct M68KHeapRegion rgn[2];
    void *chips;
    BOOL low_guard, stubs_in_rom, trace_calls;
    unsigned num_gobjs;
    unsigned num_own_rps;
    unsigned num_port_twins;
    struct M68KHeapAlloc *heap_allocs;
    ULONG heap_alloc_cap, heap_alloc_live, heap_alloc_used;
    struct M68KHeapPin *heap_pins;
    ULONG heap_pin_hint;
};
struct Regs { ULONG d[2], a[2]; };
#define THUNK_D(n) (((struct Regs *)cpu)->d[n])
#define THUNK_A(n) (((struct Regs *)cpu)->a[n])

static void m68k_low_write_trap(struct M68KEmuContext *ctx, ULONG addr, const char *who)
{
    (void)ctx;
    (void)addr;
    (void)who;
}

static struct Freed { ULONG start, end, calls; } freed[3];
static BOOL fail_tracking;

static void M68KEmu_GuestObjectsFreed(struct M68KEmuContext *ctx, ULONG start, ULONG end)
{
    (void)ctx;
    freed[0] = (struct Freed){start, end, freed[0].calls + 1};
}

static void m68k_own_rps_freed(struct M68KEmuContext *ctx, ULONG start, ULONG end)
{
    (void)ctx;
    freed[1] = (struct Freed){start, end, freed[1].calls + 1};
}

static void m68k_port_twins_freed(struct M68KEmuContext *ctx, ULONG start, ULONG end)
{
    (void)ctx;
    freed[2] = (struct Freed){start, end, freed[2].calls + 1};
}

static void *AllocVec(size_t size, ULONG flags)
{
    (void)flags;
    return fail_tracking ? NULL : calloc(1, size);
}

static void FreeVec(void *block)
{
    free(block);
}

static void imsg_copy_freed(struct M68KEmuContext *ctx, ULONG addr)
{
    (void)ctx;
    (void)addr;
}

#include "accessors.inc"
#include "memheader.inc"
static void M68KEmu_HeapFree(struct M68KEmuContext *ctx, ULONG addr, ULONG size);
#include "heap.inc"

#define CHIP_START 0x1000u
#define CHIP_BYTES 0x8000u
#define FAST_BYTES 0x8000u

static UBYTE arena[M68KEMU_CHIP_END + FAST_BYTES];
static struct M68KEmuContext ctx;
static unsigned checks, failures;

static void check(BOOL condition, const char *label)
{
    ++checks;
    if (!condition)
    {
        ++failures;
        printf("FAIL: %s\n", label);
    }
}

static void region(int index, ULONG start, ULONG bytes, ULONG mh)
{
    ctx.rgn[index] = (struct M68KHeapRegion){start, start + bytes, start, bytes, mh};
    m68k_write32(&ctx, start + FB_NEXT, 0);
    m68k_write32(&ctx, start + FB_SIZE, bytes);
    heap_publish(&ctx, &ctx.rgn[index]);
}

static void reset(void)
{
    m68k_heap_track_done(&ctx);
    fail_tracking = FALSE;
    memset(freed, 0, sizeof(freed));
    memset(arena, 0xa5, sizeof(arena));
    ctx = (struct M68KEmuContext){.mem = arena, .mem_size = sizeof(arena),
        .heap_start = CHIP_START, .heap_end = sizeof(arena)};
    region(RGN_CHIP, CHIP_START, CHIP_BYTES, 0x400);
    region(RGN_FAST, M68KEMU_CHIP_END, FAST_BYTES, 0x440);
}

static ULONG exec_call(IPTR (*thunk)(struct M68KEmuContext *, void *),
                      ULONG d0, ULONG d1, ULONG a0, ULONG a1)
{
    struct Regs regs = {{d0, d1}, {a0, a1}};
    return (ULONG)thunk(&ctx, &regs);
}

static ULONG available(ULONG flags)
{
    return exec_call(thunk_exec_AvailMem, 0, flags, 0, 0);
}

static void private_pool_in_allocmem(void)
{
    const ULONG bytes = 0x4000;
    ULONG first, mh, chunk, block;

    reset();
    first = exec_call(thunk_exec_AllocMem, 4, MEMF_FAST, 0, 0);
    mh = exec_call(thunk_exec_AllocMem, bytes, MEMF_FAST | MEMF_CLEAR, 0, 0);
    check(first && !(first & 7), "four-byte AllocMem payload is eight-byte aligned");
    check(mh && !(mh & 7), "AllocMem backing a private MemHeader is eight-byte aligned");
    if (!first || !mh)
        return;

    chunk = mh + M68K_SIZEOF_MEMHEADER;
    m68k_write32(&ctx, mh + M68K_MH_FIRST, chunk);
    m68k_write32(&ctx, mh + M68K_MH_FREE, bytes - M68K_SIZEOF_MEMHEADER);
    m68k_write32(&ctx, chunk + FB_NEXT, 0);
    m68k_write32(&ctx, chunk + FB_SIZE, bytes - M68K_SIZEOF_MEMHEADER);
    block = exec_call(thunk_exec_Allocate_m, 16, 0, mh, 0);
    check(block == chunk && m68k_read32(&ctx, mh + M68K_MH_FIRST) == chunk + 16,
          "Allocate splits the chunk in the AllocMem-backed MemHeader");
    if (block)
        exec_call(thunk_exec_Deallocate_m, 16, 0, mh, block);
    check(m68k_read32(&ctx, mh + M68K_MH_FIRST) == chunk &&
          m68k_read32(&ctx, mh + M68K_MH_FREE) == bytes - M68K_SIZEOF_MEMHEADER,
          "private pool accounting is restored");
    exec_call(thunk_exec_FreeMem, bytes, 0, 0, mh);
    exec_call(thunk_exec_FreeMem, 4, 0, 0, first);
    check(available(MEMF_FAST) == FAST_BYTES, "FreeMem restores Fast RAM accounting");
}

static void vec_and_pooled(void)
{
    ULONG vec, pool, p, q;

    reset();
    vec = exec_call(thunk_exec_AllocVec, 4, MEMF_CHIP | MEMF_CLEAR, 0, 0);
    pool = exec_call(thunk_exec_CreatePool, MEMF_CHIP, 0, 0, 0);
    p = exec_call(thunk_exec_AllocPooled, 4, 0, pool, 0);
    q = exec_call(thunk_exec_AllocPooled, 7, 0, pool, 0);
    check(vec && !(vec & 7) && !m68k_read32(&ctx, vec),
          "AllocVec returns an aligned and cleared payload");
    check(p && q && !((p | q) & 7), "AllocPooled returns aligned payloads");
    exec_call(thunk_exec_FreePooled, 4, 0, pool, p);
    exec_call(thunk_exec_FreeVec, 0, 0, 0, vec);
    exec_call(thunk_exec_DeletePool, 0, 0, pool, 0);
    check(available(MEMF_CHIP) == CHIP_BYTES &&
          available(MEMF_CHIP | MEMF_LARGEST) == CHIP_BYTES - M68KEMU_HEAP_HDR,
          "FreePooled, FreeVec and DeletePool restore one Chip RAM chunk");
}

static void absolute_allocation(void)
{
    const ULONG addr = CHIP_START + 21;
    const ULONG bytes = 9;
    ULONG mh, result;

    reset();
    mh = ctx.rgn[RGN_CHIP].mh;
    result = exec_call(thunk_exec_AllocAbs_m, bytes, 0, 0, addr);
    check(result == addr, "AllocAbs returns the exact requested address");
    check(available(MEMF_CHIP) == CHIP_BYTES - 24 &&
          available(MEMF_CHIP | MEMF_LARGEST) == CHIP_BYTES - 32 - M68KEMU_HEAP_HDR &&
          available(MEMF_CHIP | MEMF_TOTAL) == CHIP_BYTES,
          "AvailMem accounts for the padded absolute allocation");
    check(m68k_read32(&ctx, mh + M68K_MH_FIRST) == CHIP_START &&
          m68k_read32(&ctx, mh + M68K_MH_FREE) == CHIP_BYTES - 24 &&
          m68k_read32(&ctx, CHIP_START + FB_SIZE) == 8 &&
          m68k_read32(&ctx, CHIP_START + FB_NEXT) == CHIP_START + 32,
          "AllocAbs publishes both aligned fragments including the leading MemChunk");
    exec_call(thunk_exec_FreeMem, bytes, 0, 0, result);
    check(available(MEMF_CHIP) == CHIP_BYTES &&
          m68k_read32(&ctx, mh + M68K_MH_FREE) == CHIP_BYTES &&
          m68k_read32(&ctx, CHIP_START + FB_SIZE) == CHIP_BYTES &&
          !m68k_read32(&ctx, CHIP_START + FB_NEXT),
          "FreeMem finds the absolute block header and coalesces both fragments");
}

static ULONG alloc_mem(ULONG size, ULONG flags)
{
    return exec_call(thunk_exec_AllocMem, size, flags, 0, 0);
}

static void free_mem(ULONG addr, ULONG size)
{
    exec_call(thunk_exec_FreeMem, size, 0, 0, addr);
}

/* Walk the list a program sees, including the links between holes. */
static BOOL chip_list(ULONG chunks, ULONG bytes)
{
    const struct M68KHeapRegion *r = &ctx.rgn[RGN_CHIP];
    ULONG cur = m68k_read32(&ctx, r->mh + M68K_MH_FIRST);
    ULONG end = 0, total = 0, largest = 0;

    if (cur != r->free || m68k_read32(&ctx, r->mh + M68K_MH_FREE) != bytes)
        return FALSE;
    while (cur)
    {
        ULONG size;
        if (!chunks || cur <= end || cur < r->start || cur > r->end - MEM_BLOCKSIZE ||
            (cur & MEM_BLOCKMASK))
            return FALSE;
        size = m68k_read32(&ctx, cur + FB_SIZE);
        if (size < MEM_BLOCKSIZE || (size & MEM_BLOCKMASK) || size > r->end - cur)
            return FALSE;
        end = cur + size;
        total += size;
        if (size > largest)
            largest = size;
        cur = m68k_read32(&ctx, cur + FB_NEXT);
        --chunks;
    }
    return !chunks && total == bytes && r->avail == bytes &&
           available(MEMF_CHIP | MEMF_LARGEST) ==
               (largest ? largest - M68KEMU_HEAP_HDR : 0);
}

static void chip_allocation_order(void)
{
    const ULONG low = CHIP_START + M68KEMU_HEAP_HDR;
    const ULONG top = CHIP_START + CHIP_BYTES;
    ULONG a, b, fixed, c, fast;

    reset();
    a = alloc_mem(13, MEMF_CHIP);
    b = alloc_mem(32, MEMF_CHIP);
    check(a == top - 16 && b == top - 24 - 32 && chip_list(1, CHIP_BYTES - 64),
          "internal chips still take the high end of each chunk");

    reset();
    ctx.chips = &ctx;  /* only the presence of the library matters here */
    a = alloc_mem(84, MEMF_CHIP | MEMF_REVERSE);
    b = alloc_mem(13, MEMF_CHIP);
    check(a == top - 88 && b == low && ctx.rgn[RGN_CHIP].free == CHIP_START + 24 &&
          chip_list(1, CHIP_BYTES - 96 - 24),
          "MEMF_REVERSE takes the high end and the next Chip request takes the low end");
    free_mem(a, 84);
    free_mem(b, 13);
    check(chip_list(1, CHIP_BYTES) && !ctx.heap_alloc_live,
          "freeing both ends restores one Chip chunk");

    a = alloc_mem(13, MEMF_CHIP | MEMF_CLEAR);
    b = alloc_mem(32, MEMF_CHIP);
    check(a == low && b == low + 24 && m68k_read32(&ctx, CHIP_START) == 24 &&
          !m68k_read32(&ctx, a) && !m68k_read32(&ctx, a + 12),
          "library chips take the first two blocks from the bottom and clear the first");
    check(ctx.rgn[RGN_CHIP].free == CHIP_START + 64 && chip_list(1, CHIP_BYTES - 64),
          "the remainder follows both payloads");
    free_mem(a, 13);
    check(chip_list(2, CHIP_BYTES - 40) && ctx.heap_alloc_live == 1,
          "the first block is free below the second");

    /* Leave a 64-byte hole between b and the fixed block. A 48-byte
       allocation skips the first hole and leaves the minimum split. */
    fixed = exec_call(thunk_exec_AllocAbs_m, 8, 0, 0, low + 128);
    c = alloc_mem(40, MEMF_CHIP);
    check(fixed == low + 128 && c == low + 64 && chip_list(3, CHIP_BYTES - 104),
          "splitting a middle chunk preserves both links and the 16-byte remainder");
    a = alloc_mem(13, MEMF_CHIP);
    check(a == low && chip_list(2, CHIP_BYTES - 128) && ctx.heap_alloc_live == 4,
          "the same request reuses the whole first hole");
    free_mem(c, 40);
    free_mem(fixed, 8);
    free_mem(a, 13);
    free_mem(b, 32);
    check(chip_list(1, CHIP_BYTES) && !ctx.heap_alloc_live,
          "freeing both neighbours and the middle block restores one chunk");

    fast = alloc_mem(16, MEMF_FAST);
    check(fast == M68KEMU_CHIP_END + FAST_BYTES - 16,
          "Fast RAM still comes from the high end with library chips");
    free_mem(fast, 16);
    fast = alloc_mem(FAST_BYTES - M68KEMU_HEAP_HDR, MEMF_FAST);
    a = alloc_mem(16, MEMF_ANY);
    check(fast && a == low, "a fallback to Chip RAM also takes the low end");
    free_mem(a, 16);
    free_mem(fast, FAST_BYTES - M68KEMU_HEAP_HDR);

    a = alloc_mem(CHIP_BYTES - M68KEMU_HEAP_HDR - 8, MEMF_CHIP);
    check(a == low && m68k_read32(&ctx, CHIP_START) == CHIP_BYTES && chip_list(0, 0),
          "an eight-byte remainder is part of the allocation");
    free_mem(a, CHIP_BYTES - M68KEMU_HEAP_HDR - 8);
    check(chip_list(1, CHIP_BYTES), "free restores the whole Chip chunk");
}

static BOOL hooks_saw(ULONG start, ULONG end, ULONG calls)
{
    for (unsigned i = 0; i < 3; i++)
        if (freed[i].start != start || freed[i].end != end || freed[i].calls != calls)
            return FALSE;
    return TRUE;
}

static void segment_header_first(void)
{
    static UBYTE data[0x3000];
    ULONG header, segment, other, before;

    reset();
    ctx.chips = &ctx;
    ctx.num_gobjs = ctx.num_own_rps = ctx.num_port_twins = 1;
    before = available(MEMF_CHIP);
    header = alloc_mem(sizeof(data) + 8, MEMF_CHIP);
    check(header == CHIP_START + M68KEMU_HEAP_HDR, "the segment starts in low Chip RAM");
    if (!header)
        return;
    segment = header + 8;
    memset(data, 0x5a, sizeof(data));
    memcpy(arena + segment, data, sizeof(data));
    free_mem(header, 8);
    check(chip_list(2, before - sizeof(data) - M68KEMU_HEAP_HDR) &&
          m68k_read32(&ctx, CHIP_START + FB_SIZE) == 8 &&
          m68k_read32(&ctx, header) == sizeof(data) + M68KEMU_HEAP_HDR &&
          ctx.heap_alloc_live == 1 && M68KEmu_HeapIsExact(&ctx, segment, sizeof(data)) &&
          hooks_saw(header, segment, 1),
          "only the segment header is gone and the data has its own heap header");
    free_mem(header, 8);
    check(chip_list(2, before - sizeof(data) - M68KEMU_HEAP_HDR) &&
          hooks_saw(header, segment, 1), "a second header free changes nothing");
    other = alloc_mem(sizeof(data), MEMF_CHIP | MEMF_CLEAR);
    check(other >= segment + sizeof(data) + M68KEMU_HEAP_HDR &&
          !memcmp(arena + segment, data, sizeof(data)),
          "a cleared Chip allocation skips the eight-byte chunk and leaves all segment bytes intact");
    free_mem(segment, sizeof(data));
    free_mem(other, sizeof(data));
    check(chip_list(1, before) && !ctx.heap_alloc_live,
          "freeing the data and the next allocation restores all Chip RAM");
}

static void tail_and_padding(void)
{
    ULONG a, guard, before, avail;

    reset();
    ctx.chips = &ctx;
    ctx.num_gobjs = ctx.num_own_rps = ctx.num_port_twins = 1;
    before = available(MEMF_CHIP);
    a = alloc_mem(45, MEMF_CHIP);
    guard = alloc_mem(16, MEMF_CHIP);
    avail = available(MEMF_CHIP);
    /* A plausible size just before the tail belongs to the live prefix. */
    m68k_write32(&ctx, a + 24, 16);
    free_mem(a + 1, 8);
    free_mem(a + 32, 24);
    free_mem(a + 32, 0xffffffffu);
    check(available(MEMF_CHIP) == avail && hooks_saw(0, 0, 0) &&
          M68KEmu_HeapIsExact(&ctx, a, 45), "reject unaligned, crossing and wrapping ranges");
    free_mem(a + 32, 13);
    check(chip_list(2, avail + 16) && M68KEmu_HeapIsExact(&ctx, a, 32) &&
          m68k_read32(&ctx, a + 24) == 16 && m68k_read32(&ctx, a - 8) == 40 &&
          hooks_saw(a + 32, a + 48, 1), "a rounded tail leaves the prefix intact");
    free_mem(a + 32, 13);
    check(chip_list(2, avail + 16) && hooks_saw(a + 32, a + 48, 1),
          "the tail cannot be freed twice");
    free_mem(guard, 16);
    free_mem(a, 32);
    check(chip_list(1, before) && !ctx.heap_alloc_live, "tail and prefix coalesce");

    a = alloc_mem(before - 19, MEMF_CHIP);
    check(a && chip_list(0, 0) && m68k_read32(&ctx, a - 8) == before,
          "rounding and an unsplit eight-byte remainder pad the allocation");
    free_mem(a, before - 19);
    check(chip_list(1, before) && !ctx.heap_alloc_live,
          "the original request frees the padding too");

    memset(freed, 0, sizeof(freed));
    a = alloc_mem(before - 19, MEMF_CHIP);
    free_mem(a + before - 32, 13);
    check(chip_list(1, 24) && M68KEmu_HeapIsExact(&ctx, a, before - 32) &&
          hooks_saw(a + before - 32, a + before - 16, 1),
          "a tail returns the spare unit but the hooks see only the rounded range");
    free_mem(a, before - 32);
    check(chip_list(1, before), "a padded tail and its prefix restore the full region");

    a = alloc_mem(16, MEMF_CHIP);
    free_mem(a, 8);
    check(M68KEmu_HeapIsExact(&ctx, a + 8, 8) && chip_list(2, before - 16),
          "the last eight requested bytes are live even when they look like padding");
    free_mem(a + 8, 0);
    check(chip_list(1, before), "zero at the surviving address frees the whole block");
    a = alloc_mem(40, MEMF_CHIP);
    M68KEmu_HeapFree(&ctx, a, 8);
    check(chip_list(1, before) && !ctx.heap_alloc_live,
          "an internal free with a short size still frees the whole block");
}

static void middle_free(void)
{
    ULONG a, next, avail;

    reset();
    ctx.chips = &ctx;
    ctx.num_gobjs = ctx.num_own_rps = ctx.num_port_twins = 1;
    a = alloc_mem(61, MEMF_CHIP);
    avail = available(MEMF_CHIP);
    memset(arena + a, 0x3c, 61);
    free_mem(a + 16, 24);
    check(chip_list(2, avail + 16) && ctx.heap_alloc_live == 2 &&
          M68KEmu_HeapIsExact(&ctx, a, 16) && M68KEmu_HeapIsExact(&ctx, a + 40, 21) &&
          hooks_saw(a + 16, a + 40, 1), "a middle free spends one unit on the right header");
    free_mem(a + 16, 24);
    check(chip_list(2, avail + 16) && hooks_saw(a + 16, a + 40, 1),
          "a second middle free leaves both blocks alone");
    next = alloc_mem(8, MEMF_CHIP | MEMF_CLEAR);
    check(next == a + 24 && m68k_read32(&ctx, a + 12) == 0x3c3c3c3cu &&
          m68k_read32(&ctx, a + 40) == 0x3c3c3c3cu,
          "the middle chunk can be reused without touching either neighbour");
    free_mem(a + 40, 21);
    free_mem(a, 16);
    free_mem(next, 8);
    check(chip_list(1, CHIP_BYTES) && !ctx.heap_alloc_live, "both sides free independently");

    a = alloc_mem(32, MEMF_CHIP);
    avail = available(MEMF_CHIP);
    free_mem(a + 8, 8);
    check(chip_list(1, avail) && M68KEmu_HeapIsExact(&ctx, a, 8) &&
          M68KEmu_HeapIsExact(&ctx, a + 16, 16),
          "a one-unit middle free makes a header and no empty chunk");
    free_mem(a, 8);
    free_mem(a + 16, 16);
    check(chip_list(1, CHIP_BYTES) && !ctx.heap_alloc_live, "the extra header is recovered");
}

static void untracked_free(void)
{
    ULONG a, b;

    reset();
    fail_tracking = TRUE;
    a = alloc_mem(32, MEMF_FAST);
    b = alloc_mem(24, MEMF_FAST);
    check(a && b && !ctx.heap_alloc_cap, "allocation can succeed without host records");
    free_mem(a + 24, 8);
    free_mem(b, 8);
    check(available(MEMF_FAST) == FAST_BYTES - 56 && m68k_read32(&ctx, a - 8) == 32 &&
          m68k_read32(&ctx, b) == 24, "the region walk finds an untracked tail and head");
    free_mem(b + 8, 16);
    free_mem(a, 24);
    check(available(MEMF_FAST) == FAST_BYTES, "untracked survivors free normally");
    a = alloc_mem(CHIP_BYTES - 16, MEMF_CHIP);
    free_mem(a, CHIP_BYTES - 16);
    check(chip_list(1, CHIP_BYTES), "an untracked whole free still recovers unsplit padding");
}

static void pinned_free(void)
{
    struct M68KHeapPin pin;
    ULONG before, block, after, avail, next;

    reset();
    before = alloc_mem(40, MEMF_CHIP);
    block = alloc_mem(200, MEMF_CHIP);
    after = alloc_mem(40, MEMF_CHIP);
    avail = available(MEMF_CHIP);
    check(m68k_heap_pin(&ctx, &pin, block, 200), "a whole block can be pinned");
    free_mem(block, 200);
    check(pin.free_pending && available(MEMF_CHIP) == avail,
          "FreeMem of a pinned block is kept for later");
    free_mem(block, 200);
    check(available(MEMF_CHIP) == avail, "a second FreeMem changes nothing");
    next = alloc_mem(200, MEMF_CHIP);
    check(next && (next >= block + 200 || next + 200 <= block),
          "the next allocation does not get the pinned block");
    free_mem(next, 200);
    free_mem(before, 40);
    free_mem(after, 40);
    check(available(MEMF_CHIP) == avail + 2 * (40 + M68KEMU_HEAP_HDR),
          "the neighbours of a pinned block are freed at once");
    m68k_heap_unpin(&ctx, &pin);
    check(!ctx.heap_pins && available(MEMF_CHIP) == CHIP_BYTES &&
          available(MEMF_CHIP | MEMF_LARGEST) == CHIP_BYTES - M68KEMU_HEAP_HDR,
          "the unpin carries the free out once");

    block = alloc_mem(200, MEMF_CHIP);
    avail = available(MEMF_CHIP);
    check(m68k_heap_pin(&ctx, &pin, block + 16, 64), "an interior span can be pinned");
    free_mem(block, 8);
    free_mem(block + 192, 8);
    check(!pin.free_pending && available(MEMF_CHIP) == avail &&
          M68KEmu_HeapIsExact(&ctx, block, 200), "a pinned head or tail never queues a whole free");
    /* Data being written can look like a block header */
    m68k_write32(&ctx, block + 24, 16);
    free_mem(block + 24 + M68KEMU_HEAP_HDR, 8);
    check(!pin.free_pending && available(MEMF_CHIP) == avail,
          "FreeMem inside a pinned block is ignored");
    m68k_heap_unpin(&ctx, &pin);
    check(available(MEMF_CHIP) == avail, "an unpin without a free keeps the block");
    free_mem(block, 200);
    check(available(MEMF_CHIP) == CHIP_BYTES, "the block can be freed after the unpin");
}

static void pinned_vec_and_pool(void)
{
    struct M68KHeapPin first, second;
    ULONG vec, pool, p, q;

    reset();
    vec = exec_call(thunk_exec_AllocVec, 100, MEMF_CHIP, 0, 0);
    check(m68k_heap_pin(&ctx, &first, vec + 4, 20) && m68k_heap_pin(&ctx, &second, vec + 40, 8),
          "two spans of one block can be pinned");
    exec_call(thunk_exec_FreeVec, 0, 0, 0, vec);
    m68k_heap_unpin(&ctx, &first);
    check(available(MEMF_CHIP) != CHIP_BYTES, "the other pin keeps a block given to FreeVec");
    m68k_heap_unpin(&ctx, &second);
    check(available(MEMF_CHIP) == CHIP_BYTES, "the last unpin frees it");

    pool = exec_call(thunk_exec_CreatePool, MEMF_CHIP, 0, 0, 0);
    p = exec_call(thunk_exec_AllocPooled, 64, 0, pool, 0);
    q = exec_call(thunk_exec_AllocPooled, 64, 0, pool, 0);
    check(m68k_heap_pin(&ctx, &first, p, 64) && m68k_heap_pin(&ctx, &second, q, 64),
          "pool blocks can be pinned");
    exec_call(thunk_exec_FreePooled, 64, 0, pool, p);
    exec_call(thunk_exec_DeletePool, 0, 0, pool, 0);
    check(first.free_pending && second.free_pending,
          "FreePooled and DeletePool wait for the pinned blocks");
    m68k_heap_unpin(&ctx, &second);
    m68k_heap_unpin(&ctx, &first);
    check(!ctx.heap_pins && available(MEMF_CHIP) == CHIP_BYTES,
          "pool blocks are freed once without their pool");
}

static void pin_lookup(void)
{
    enum { BLOCKS = 400, BYTES = 20 };
    static ULONG blocks[BLOCKS];
    struct M68KHeapPin pin, early;
    BOOL found = TRUE, refused = TRUE;
    ULONG first;

    reset();
    check(!m68k_heap_pin(&ctx, &pin, CHIP_START + 64, 4), "an empty table has nothing to pin");
    first = alloc_mem(BYTES, MEMF_CHIP);
    check(m68k_heap_pin(&ctx, &early, first, BYTES), "pin a block before the table grows");
    for (unsigned i = 0; i < BLOCKS; i++)
        blocks[i] = alloc_mem(BYTES, MEMF_CHIP);
    free_mem(first, BYTES);
    m68k_heap_unpin(&ctx, &early);
    check(!m68k_heap_pin(&ctx, &pin, first, 1), "the growth of the table does not lose the pin");
    for (unsigned i = 0; i < BLOCKS; i += 2)
        free_mem(blocks[i], BYTES);
    for (unsigned i = 0; i < BLOCKS; i++)
    {
        for (ULONG at = 0; at < BYTES; at += 9)
        {
            if (!m68k_heap_pin(&ctx, &pin, blocks[i] + at, BYTES - at))
            {
                found = found && !(i & 1);
                continue;
            }
            found = found && (i & 1) && pin.allocation == blocks[i];
            m68k_heap_unpin(&ctx, &pin);
        }
        refused = refused && !m68k_heap_pin(&ctx, &pin, blocks[i], BYTES + 1) &&
            !m68k_heap_pin(&ctx, &pin, blocks[i] + 4, 0xFFFFFFFEu) &&
            !m68k_heap_pin(&ctx, &pin, blocks[i] - 1, 2);
    }
    check(found, "only live blocks are found, from their start or inside");
    check(refused, "a span that leaves its block is refused");
    check(!m68k_heap_pin(&ctx, &pin, 0, 4) && !m68k_heap_pin(&ctx, &pin, sizeof(arena), 4) &&
          !ctx.heap_pins, "addresses outside the heap are refused");
}

int main(void)
{
    private_pool_in_allocmem();
    vec_and_pooled();
    absolute_allocation();
    chip_allocation_order();
    segment_header_first();
    tail_and_padding();
    middle_free();
    untracked_free();
    pinned_free();
    pinned_vec_and_pool();
    pin_lookup();
    m68k_heap_track_done(&ctx);
    printf("guest heap alignment: %u/%u checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
