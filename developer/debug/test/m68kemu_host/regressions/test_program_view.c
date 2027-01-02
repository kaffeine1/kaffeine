/*
    Copyright (C) 2026-2027, The AROS Development Team. All rights reserved.

    Whose View a 68k program loads. A program on m68kemu's own chips is shown
    by AROS, and its LoadView() is the native call for NULL and for the View
    of its screens, which is AROS's there. A
    program whose chips are a library's has a display of its own: LoadView()
    changes its ActiView and nothing of AROS, RemakeDisplay() and
    RethinkDisplay() bring back the View of its screens, and closing a screen
    finds that View whatever the program has loaded since.
*/
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t   UBYTE;
typedef uint16_t  UWORD;
typedef uint32_t  ULONG;
typedef int32_t   LONG;
typedef uintptr_t IPTR;
typedef void     *APTR;
typedef int       BOOL;

#define TRUE  1
#define FALSE 0

#include "constants.inc"

struct M68KEmuContext {
    UBYTE *mem;
    ULONG mem_size;
    ULONG intuition_base;
    ULONG gfx_base;
    APTR  chips;
    ULONG screen_view;
};

struct FakeCpu { ULONG a[8]; };
#define THUNK_A(n) (((struct FakeCpu *)cpu)->a[(n)])

static unsigned checks, failures, loads, rethinks, remakes, logs, chip_loads;
static ULONG chip_view;
static APTR loaded;
static LONG display_failure;
static ULONG next_block = 0x5000;

static void check(int ok, const char *what)
{
    checks++;
    if (!ok)
    {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static ULONG m68k_read32(struct M68KEmuContext *ctx, ULONG a)
{
    return ((ULONG)ctx->mem[a] << 24) | ((ULONG)ctx->mem[a + 1] << 16) |
           ((ULONG)ctx->mem[a + 2] << 8) | (ULONG)ctx->mem[a + 3];
}

static void m68k_write32(struct M68KEmuContext *ctx, ULONG a, ULONG v)
{
    ctx->mem[a]     = (UBYTE)(v >> 24);
    ctx->mem[a + 1] = (UBYTE)(v >> 16);
    ctx->mem[a + 2] = (UBYTE)(v >> 8);
    ctx->mem[a + 3] = (UBYTE)v;
}

static BOOL m68k_in_mem(struct M68KEmuContext *ctx, ULONG addr, ULONG len)
{
    return addr >= 0x400 && addr <= ctx->mem_size && len <= ctx->mem_size - addr;
}

static void m68k_log(struct M68KEmuContext *ctx, const char *fmt, ...)
{
    (void)ctx;
    (void)fmt;
    logs++;
}

static void m68k_log_info(struct M68KEmuContext *ctx, const char *fmt, ...)
{
    (void)ctx;
    (void)fmt;
    logs++;
}

static ULONG M68KEmu_HeapAlloc(struct M68KEmuContext *ctx, ULONG size, ULONG flags)
{
    ULONG a = next_block;

    (void)ctx;
    (void)flags;
    next_block += (size + 15U) & ~15U;
    return a;
}

static ULONG M68KEmu_FindLibBase(struct M68KEmuContext *ctx, const char *name)
{
    if (!strcmp(name, "intuition.library"))
        return ctx->intuition_base;
    if (!strcmp(name, "graphics.library"))
        return ctx->gfx_base;
    return 0;
}

struct View { int unused; };
static struct View view_lord;

static void LoadView(APTR view) { loads++; loaded = view; }
static struct View *ViewAddress(void) { return &view_lord; }
static void *m68k_to_host_or_shadow(struct M68KEmuContext *ctx, ULONG addr) { (void)ctx; (void)addr; return NULL; }
static LONG RemakeDisplay(void) { remakes++; return display_failure; }
static LONG RethinkDisplay(void) { rethinks++; return display_failure; }

/* The chips' side of a View (m68kemu_chipsview.c), which test_chips_library.cpp checks */
static void m68k_view_load(struct M68KEmuContext *ctx, ULONG view) { (void)ctx; chip_loads++; chip_view = view; }

#include "view.inc"

static UBYTE mem[0x8000];
enum { IB = 0x1000, GB = 0x1400, SCREEN = 0x2000, SECOND = 0x2400, OWN = 0x3000 };

static void start(struct M68KEmuContext *ctx, APTR chips)
{
    memset(ctx, 0, sizeof(*ctx));
    memset(mem, 0, sizeof(mem));
    ctx->mem = mem;
    ctx->mem_size = sizeof(mem);
    ctx->intuition_base = IB;
    ctx->gfx_base = GB;
    ctx->chips = chips;
    loads = rethinks = remakes = logs = chip_loads = 0;
    chip_view = ~0U;
    loaded = NULL;
    display_failure = 0;
}

static ULONG actiview(struct M68KEmuContext *ctx)
{
    return m68k_read32(ctx, GB + M68K_GB_ACTIVIEW);
}

static void load(struct M68KEmuContext *ctx, ULONG view)
{
    struct FakeCpu cpu = { { 0, view } };

    check(thunk_gfx_LoadView_m(ctx, &cpu) == 0, "LoadView() returns nothing");
}

/* On m68kemu's own chips: the native call for what AROS can show, and the
   View of the screens read from ActiView. */
static void test_shown_by_aros(void)
{
    struct M68KEmuContext ctx;
    ULONG view;

    start(&ctx, NULL);
    note_screen_in_bases(&ctx, SCREEN, TRUE);
    view = actiview(&ctx);
    check(view && m68k_read32(&ctx, view) == SCREEN + M68K_SCR_VIEWPORT, "a screen gives the program a View");
    load(&ctx, 0);
    check(loads == 1 && loaded == NULL && actiview(&ctx) == view, "LoadView(NULL) is the native call");
    load(&ctx, OWN);
    check(loads == 1 && actiview(&ctx) == view && logs == 1,
          "a View of the program's own does not reach it, with a line");
    load(&ctx, view);
    check(loads == 2 && loaded == &view_lord && actiview(&ctx) == view && logs == 1,
          "the View of its screens is AROS's for the native call");
    check(thunk_intuition_RethinkDisplay_m(&ctx, NULL) == 0 && rethinks == 1 &&
          thunk_intuition_RemakeDisplay_m(&ctx, NULL) == 0 && remakes == 1 && actiview(&ctx) == view,
          "RethinkDisplay() and RemakeDisplay() are the native calls");
    check(!chip_loads, "and no chips of a library hear of them");
    /* a View found in ActiView is the one of the screens, as before */
    m68k_write32(&ctx, GB + M68K_GB_ACTIVIEW, OWN);
    ctx.screen_view = 0;
    note_screen_in_bases(&ctx, SECOND, TRUE);
    check(actiview(&ctx) == OWN && m68k_read32(&ctx, OWN) == SECOND + M68K_SCR_VIEWPORT,
          "the View in ActiView shows the next screen");
    /* and what the program itself put in ActiView stays there */
    m68k_write32(&ctx, GB + M68K_GB_ACTIVIEW, SCREEN);
    check(thunk_intuition_RethinkDisplay_m(&ctx, NULL) == 0 && thunk_intuition_RemakeDisplay_m(&ctx, NULL) == 0 &&
          actiview(&ctx) == SCREEN && ctx.screen_view == OWN,
          "RethinkDisplay() and RemakeDisplay() leave the program's ActiView alone");
    m68k_write32(&ctx, GB + M68K_GB_ACTIVIEW, OWN);
    note_screen_in_bases(&ctx, SECOND, FALSE);
    check(!m68k_read32(&ctx, OWN) && actiview(&ctx) == OWN, "and loses it when the screen closes");
}

/* With a display of its own the program's Views are its own. */
static void test_own_display(void)
{
    struct M68KEmuContext ctx;
    ULONG view;

    start(&ctx, &ctx);
    load(&ctx, OWN);
    check(!loads && actiview(&ctx) == OWN, "a View loaded before any screen is the ActiView");
    check(chip_loads == 1 && chip_view == OWN, "and goes to the chips");
    note_screen_in_bases(&ctx, SCREEN, TRUE);
    view = actiview(&ctx);
    check(view && view != OWN && view == ctx.screen_view && !m68k_read32(&ctx, OWN) &&
          m68k_read32(&ctx, view) == SCREEN + M68K_SCR_VIEWPORT,
          "a screen has a View of its own, not the one the program loaded");

    load(&ctx, 0);
    check(!loads && !actiview(&ctx), "LoadView(NULL) clears ActiView and does not reach AROS");
    check(chip_loads == 2 && !chip_view, "but reaches the chips");
    load(&ctx, 0);
    check(!loads && !actiview(&ctx), "also when repeated");
    load(&ctx, view);
    check(!loads && actiview(&ctx) == view, "the saved View comes back");
    load(&ctx, OWN);
    check(!loads && actiview(&ctx) == OWN && !logs, "a View of the program's own becomes the ActiView");

    load(&ctx, sizeof(mem) - M68K_SIZEOF_VIEW + 1);
    check(!loads && actiview(&ctx) == OWN && logs == 1 && chip_loads == 5,
          "a View outside the program's memory is refused, with a line");
    load(&ctx, sizeof(mem) - M68K_SIZEOF_VIEW);
    check(actiview(&ctx) == sizeof(mem) - M68K_SIZEOF_VIEW && logs == 1, "the last View that fits is taken");

    load(&ctx, 0);
    check(thunk_intuition_RethinkDisplay_m(&ctx, NULL) == 0 && rethinks == 1 && actiview(&ctx) == view,
          "RethinkDisplay() brings back the View of the screens");
    check(chip_view == view, "for the chips as well");
    load(&ctx, OWN);
    check(thunk_intuition_RemakeDisplay_m(&ctx, NULL) == 0 && remakes == 1 && actiview(&ctx) == view,
          "and so does RemakeDisplay()");
    load(&ctx, OWN);
    display_failure = 7;
    check(thunk_intuition_RethinkDisplay_m(&ctx, NULL) == 7 && thunk_intuition_RemakeDisplay_m(&ctx, NULL) == 7 &&
          actiview(&ctx) == OWN, "a failed call returns its failure and loads nothing");
    display_failure = 0;

    /* a second screen is noted in the same View, whatever is loaded */
    note_screen_in_bases(&ctx, SECOND, TRUE);
    check(actiview(&ctx) == view && ctx.screen_view == view && m68k_read32(&ctx, view) == SECOND + M68K_SCR_VIEWPORT &&
          !m68k_read32(&ctx, OWN), "opening a screen loads the View of the screens");

    /* closing must not bring a View back, or leave the ViewPort in it */
    load(&ctx, 0);
    note_screen_in_bases(&ctx, SCREEN, FALSE);
    check(m68k_read32(&ctx, view) == SECOND + M68K_SCR_VIEWPORT && !actiview(&ctx),
          "closing another screen leaves the View alone");
    note_screen_in_bases(&ctx, SECOND, FALSE);
    check(!m68k_read32(&ctx, view) && !actiview(&ctx) && !loads,
          "closing the shown screen clears its ViewPort and loads nothing");
    check(thunk_intuition_RethinkDisplay_m(&ctx, NULL) == 0 && actiview(&ctx) == view,
          "the View of the screens outlives them");
}

/* Before any screen there is no View to bring back. */
static void test_no_screen(void)
{
    struct M68KEmuContext ctx;

    start(&ctx, &ctx);
    load(&ctx, OWN);
    check(thunk_intuition_RethinkDisplay_m(&ctx, NULL) == 0 && thunk_intuition_RemakeDisplay_m(&ctx, NULL) == 0 &&
          actiview(&ctx) == OWN && rethinks == 1 && remakes == 1,
          "without a screen RethinkDisplay() and RemakeDisplay() load nothing");
    ctx.gfx_base = 0;
    load(&ctx, SECOND);
    check(m68k_read32(&ctx, GB + M68K_GB_ACTIVIEW) == OWN && !m68k_read32(&ctx, M68K_GB_ACTIVIEW) && !loads,
          "a program that has not opened graphics.library has no ActiView to change");
}

static const struct { const char *thunk; int present; } tables[] = {
#include "tables.inc"
};

int main(void)
{
    test_shown_by_aros();
    test_own_display();
    test_no_screen();
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++)
        check(tables[i].present, tables[i].thunk);
    printf("program view: %u checks, %u failed\n", checks, failures);
    return failures ? 1 : 0;
}
