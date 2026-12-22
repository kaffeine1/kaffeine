/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Run the AROS allocation and release entry points with a known address.
*/

/* The flags from exec/memory.h used by the AROS allocator. */
enum { MEMF_ANY = 0, MEMF_PUBLIC = 1u, MEMF_EXECUTABLE = 1u << 4, MEMF_CLEAR = 1u << 16 };

static UBYTE *page_raw;
static size_t page_total;
static ULONG page_flags;
static unsigned page_calls, page_frees;
static UBYTE *page_start;
static size_t page_body;
static UBYTE page_value;

static APTR AllocMem(IPTR size, ULONG flags)
{
    page_calls++;
    page_total = size;
    page_flags = flags;
    if (page_raw && (flags & MEMF_CLEAR))
        memset(page_raw, 0, size);
    return page_raw;
}

static void FreeMem(APTR raw, IPTR size);

/* Keep the engine itself linked to m68kjit_platform_host.c. */
#define m68kjit_plat_alloc      aros_alloc
#define m68kjit_plat_free       aros_free
#define m68kjit_plat_code_alloc aros_code_alloc
#define m68kjit_plat_code_free  aros_code_free
#include "m68kjit_platform.c"
#undef m68kjit_plat_alloc
#undef m68kjit_plat_free
#undef m68kjit_plat_code_alloc
#undef m68kjit_plat_code_free

static void FreeMem(APTR raw, IPTR size)
{
    const struct MJPageHead *head = (const struct MJPageHead *)(page_start - sizeof(*head));
    size_t i;

    CHECK(raw == page_raw && size == page_total);
    CHECK(head->raw == page_raw && head->total == page_total);
    CHECK(((const UBYTE *)head)[-1] == 0x55);
    CHECK(page_start[page_body] == 0x55);
    for (i = 0; i < page_body && page_start[i] == page_value; i++)
        ;
    CHECK(i == page_body);
    page_frees++;
}

static void check_page_release(UBYTE *buf, UBYTE *expected, size_t size, size_t body, int code)
{
    unsigned calls = page_calls, frees = page_frees;
    UBYTE *p;

    memset(buf, 0x55, 6 * 4096);
    p = code ? aros_code_alloc(size) : aros_alloc(size);
    CHECK(page_calls == calls + 1);
    CHECK(page_flags == (code ? MEMF_PUBLIC | MEMF_EXECUTABLE : MEMF_ANY | MEMF_CLEAR));
    CHECK(page_total == body + 4095 + sizeof(struct MJPageHead));
    CHECK(p == expected);
    if (p != expected)
        return;
    CHECK(p + body <= page_raw + page_total);
    if (!code)
        CHECK(p[0] == 0 && p[size - 1] == 0);
    /* Dirty the rounded body and guard both ends after MEMF_CLEAR. */
    *(p - sizeof(struct MJPageHead) - 1) = 0x55;
    memset(p, 0x55, body);
    p[body] = 0x55;
    page_start = p;
    page_body = body;
    page_value = code ? 0 : 0x55;
    if (code)
        aros_code_free(p, size);
    else
        aros_free(p);
    CHECK(page_frees == frees + 1);
}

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
    aros_free(NULL);
    aros_code_free(NULL, 0);
    CHECK(page_frees == 0);
    page_raw = NULL;
    CHECK(aros_alloc(0) == NULL);
    CHECK(aros_alloc(SIZE_MAX) == NULL);
    CHECK(aros_alloc(SIZE_MAX - 4095) == NULL);
    CHECK(page_calls == 0);
    /* The largest body that fits must reach the allocator, which fails. */
    CHECK(aros_alloc(SIZE_MAX - 8191) == NULL && page_calls == 1);
    CHECK(page_total > SIZE_MAX - 4095);

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        for (unsigned j = 0; j < sizeof(offsets) / sizeof(offsets[0]); j++)
        {
            UBYTE *expected = base + offsets[j].page;
            page_raw = base + offsets[j].raw;
            check_page_release(buf, expected, cases[i].size, cases[i].body, 0);
            check_page_release(buf, expected, cases[i].size, cases[i].body, 1);
        }
    }
    CHECK(page_calls == page_frees + 1);
    free(buf);
    page_raw = NULL;
    page_start = NULL;
}
