/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    m68kjit engine: its memory, its code memory and its dead end on
    AROS (m68kjit_platform.h).
*/
#include <string.h>

#ifndef M68KJIT_TEST_SEAMS
#include <exec/alerts.h>
#include <exec/execbase.h>
#include <exec/memory.h>
#include <proto/exec.h>
#endif

#include "m68kjit_platform.h"

/* Assume 4 KiB pages. On a machine with larger pages the allocation
   still fits, but the first and last pages may be shared. */
#define MJ_PAGE_SIZE 4096u

/* The header just before the first whole page may share a page with
   someone else's code. It is written once, even for data the engine
   updates at every block exit. */
struct MJPageHead
{
    APTR raw;
    size_t total;
};

#define MJ_PAGE_EXTRA (sizeof(struct MJPageHead) + (MJ_PAGE_SIZE - 1))

static void *page_alloc(size_t size, ULONG flags)
{
    const size_t mask = MJ_PAGE_SIZE - 1;
    const size_t extra = MJ_PAGE_EXTRA;
    struct MJPageHead *head;
    size_t total;
    APTR raw;
    IPTR page;

    /* Round the available space down before rounding the request up. */
    if (!size || size > ((SIZE_MAX - extra) & ~mask))
        return NULL;
    total = ((size + mask) & ~mask) + extra;
    raw = AllocMem(total, flags);
    if (!raw)
        return NULL;

    /* First page boundary at or after raw + sizeof(*head). */
    page = ((IPTR)raw + extra) & ~(IPTR)mask;
    head = (struct MJPageHead *)(page - sizeof(*head));
    head->raw = raw;
    head->total = total;
    return (void *)page;
}

static void page_release(void *p, int clear)
{
    if (p)
    {
        struct MJPageHead *head = (struct MJPageHead *)((UBYTE *)p - sizeof(*head));
        APTR raw = head->raw;
        size_t total = head->total;

        /* Under QEMU, stores to a page that held running code can stay
           slow for its next owner. Overwrite just the whole code pages. */
        if (clear)
            memset(p, 0, total - MJ_PAGE_EXTRA);
        FreeMem(raw, total);
    }
}

static void page_free(void *p)
{
    page_release(p, 0);
}

static void page_code_free(void *p)
{
    page_release(p, 1);
}

void *m68kjit_plat_alloc(size_t size)
{
    return page_alloc(size, MEMF_ANY | MEMF_CLEAR);
}

void m68kjit_plat_free(void *p)
{
    page_free(p);
}

void *m68kjit_plat_code_alloc(size_t size)
{
    return page_alloc(size, MEMF_PUBLIC | MEMF_EXECUTABLE);
}

void m68kjit_plat_code_free(void *code, size_t size)
{
    (void)size;
    page_code_free(code);
}

#ifndef M68KJIT_TEST_SEAMS
/* Ordinary RAM of native AROS can be written and run. Code that was
   written still has to be published through the cache call. */
void m68kjit_plat_code_write_begin(void *code, size_t size)
{
    (void)code;
    (void)size;
}

void m68kjit_plat_code_write_end(void *code, size_t size, void *start, size_t len)
{
    (void)code;
    (void)size;
    CacheClearE((APTR)start, len, CACRF_ClearD | CACRF_ClearI);
}

/* The code generator asked for a constant it cannot encode. That
   is a defect of the translator; the host checks of its encodings are there
   to find it before the library is built. */
void m68kjit_plat_dead_end(void)
{
    Alert(AT_DeadEnd | AN_Unknown);
    for (;;)
        ;
}
#endif /* !M68KJIT_TEST_SEAMS */
