/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Run the AROS page helpers with a known allocation address.
*/

static UBYTE *page_raw;
static size_t page_total;
static unsigned page_calls, page_frees;

static APTR AllocMem(IPTR size, ULONG flags)
{
    CHECK(flags == 123);
    page_calls++;
    page_total = size;
    return page_raw;
}

static void FreeMem(APTR raw, IPTR size)
{
    CHECK(raw == page_raw && size == page_total);
    page_frees++;
}

/* The test build leaves out the Exec headers and the public functions. */
#include "m68kjit_platform.c"

static void t_pages(void)
{
    static const struct { size_t size, body; } cases[] = {
        { 1, 4096 }, { 4095, 4096 }, { 4096, 4096 }, { 4097, 8192 }
    };
    static const struct { size_t raw, page; } offsets[] = {
        { 0, 4096 },
        { 4096 - sizeof(struct MJPageHead), 4096 }, /* header just fits */
        { 4097 - sizeof(struct MJPageHead), 8192 }  /* one byte too little */
    };
    UBYTE *buf = malloc(6 * 4096);
    UBYTE *base;

    CHECK(buf != NULL);
    if (!buf)
        return;
    base = buf + 4096 - (uintptr_t)buf % 4096;
    page_calls = page_frees = 0;
    page_free(NULL);
    CHECK(page_frees == 0);
    page_raw = NULL;
    CHECK(page_alloc(0, 123) == NULL);
    CHECK(page_alloc(SIZE_MAX, 123) == NULL);
    CHECK(page_alloc(SIZE_MAX - 4095, 123) == NULL);
    CHECK(page_calls == 0);
    /* The largest body that fits must reach the allocator, which fails. */
    CHECK(page_alloc(SIZE_MAX - 8191, 123) == NULL && page_calls == 1);
    CHECK(page_total > SIZE_MAX - 4095);

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        for (unsigned j = 0; j < sizeof(offsets) / sizeof(offsets[0]); j++)
        {
            UBYTE *p;
            page_raw = base + offsets[j].raw;
            memset(buf, 0, 6 * 4096);
            p = page_alloc(cases[i].size, 123);
            CHECK(p == base + offsets[j].page);
            if (!p)
                continue;
            CHECK(p + cases[i].body <= page_raw + page_total);
            CHECK(p[0] == 0 && p[cases[i].size - 1] == 0);
            memset(p, 0x55, cases[i].body);
            page_free(p);
        }
    }
    CHECK(page_calls == page_frees + 1);
    free(buf);
    page_raw = NULL;
}
