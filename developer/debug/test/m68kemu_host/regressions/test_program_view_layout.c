/*
    Copyright (C) 2026-2027, The AROS Development Team. All rights reserved.

    Host regression for the Views a 68k program gives to InitView(),
    MrgCop() and LoadView(). A View in its memory has eighteen bytes and 32
    bit pointers in big endian byte order; native code must not get one.
*/
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t UBYTE;
typedef uint16_t UWORD;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uintptr_t IPTR;
typedef void *APTR;
typedef int BOOL;

#define TRUE 1
#define FALSE 0

struct View { APTR ViewPort; };
struct M68KEmuContext { UBYTE *mem; ULONG mem_size; APTR chips; ULONG screen_view; };

enum { MEM_SIZE = 0x8000, GB = 0x1400, SCREENS = 0x3000, OWN = 0x3100, SCREEN_VP = 0x2000,
       HANDLE = 0x7F000000, GUARD = 0xA5 };

static UBYTE memory[MEM_SIZE];
static struct M68KEmuContext ctx = { .mem = memory, .mem_size = MEM_SIZE };
static ULONG regs_a[8];
#define THUNK_A(n) regs_a[n]
#define THUNK_PTR(n) m68k_to_host_or_shadow(ctx, regs_a[n])

static struct View view_lord;           /* Intuition's */
static APTR last;
static int failures, raw_calls, inits, merges, loads, locks, unlocked_merges;
static ULONG merge_error;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

static void *m68k_to_host_or_shadow(struct M68KEmuContext *c, ULONG addr)
{
    return addr == HANDLE ? (void *)&view_lord : addr && addr < c->mem_size ? c->mem + addr : NULL;
}

/* A native function that got the program's View reads its pointers as native ones. */
static void native_call(APTR view)
{
    raw_calls += (UBYTE *)view >= memory && (UBYTE *)view < memory + MEM_SIZE;
    last = view;
}
static void InitView(APTR view) { native_call(view); inits++; }
static ULONG MrgCop(APTR view) { native_call(view); merges++; unlocked_merges += !locks; return merge_error; }
static void LoadView(APTR view) { native_call(view); loads++; }
static struct View *ViewAddress(void) { return &view_lord; }
static ULONG LockIBase(ULONG what) { (void)what; locks++; return 7; }
static void UnlockIBase(ULONG lock) { locks -= lock == 7; }
static ULONG M68KEmu_FindLibBase(struct M68KEmuContext *c, const char *name)
{ (void)c; return !strcmp(name, "graphics.library") ? GB : 0; }
static void m68k_log(struct M68KEmuContext *c, const char *fmt, ...) { (void)c; (void)fmt; }
static void m68k_log_info(struct M68KEmuContext *c, const char *fmt, ...) { (void)c; (void)fmt; }
static BOOL m68k_write_allowed(struct M68KEmuContext *c, ULONG addr) { (void)c; (void)addr; return TRUE; }
static void m68k_low_write_trap(struct M68KEmuContext *c, ULONG addr, const char *who)
{ (void)c; (void)addr; (void)who; }

/* The chips' side of a View (m68kemu_chipsview.c), which test_chips_library.cpp checks */
enum { MERGED = 77 };
static ULONG chip_view;
static LONG m68k_view_merge(struct M68KEmuContext *c, ULONG view) { (void)c; chip_view = view; return MERGED; }
static void m68k_view_load(struct M68KEmuContext *c, ULONG view) { (void)c; chip_view = view; }

#include "thunks.inc"

static IPTR call(IPTR (*thunk)(struct M68KEmuContext *, void *), ULONG view)
{
    regs_a[1] = view;
    return thunk(&ctx, NULL);
}

static void start(APTR chips)
{
    memset(memory, GUARD, sizeof(memory));
    m68k_write32(&ctx, SCREENS, SCREEN_VP);
    m68k_write32(&ctx, GB + M68K_GB_ACTIVIEW, SCREENS);
    ctx.chips = chips;
    ctx.screen_view = SCREENS;
    raw_calls = inits = merges = loads = unlocked_merges = 0;
    merge_error = MCOP_OK;
    last = NULL;
}

static void test_init(void)
{
    /* All zero but DyOffset and DxOffset, the corner of a usual display */
    const UBYTE expected[18] = { [13] = 0x2C, [15] = 0x81 };

    start(NULL);
    call(CALL_INITVIEW, OWN);
    check(!raw_calls && !inits && !memcmp(memory + OWN, expected, sizeof(expected)), "InitView() sets up the program's View");
    check(memory[OWN + 18] == GUARD && memory[OWN - 1] == GUARD, "and nothing around its eighteen bytes");
    call(CALL_INITVIEW, MEM_SIZE - 17);
    call(CALL_INITVIEW, 0);
    check(!raw_calls && !inits && memory[MEM_SIZE - 17] == GUARD, "a View that does not fit is left alone");
}

static void test_shown_by_aros(void)
{
    /* What the game Croak2 does for each frame, with the View of its GfxBase. */
    start(NULL);
    check(call(CALL_MRGCOP, m68k_read32(&ctx, GB + M68K_GB_ACTIVIEW)) == MCOP_OK && !raw_calls,
          "MrgCop(GfxBase->ActiView) does not give native code 68k memory");
    check(merges == 1 && last == &view_lord && !unlocked_merges && !locks,
          "it merges the View of AROS's screens, under the lock of IntuitionBase");
    merge_error = MCOP_NO_MEM;
    check(call(CALL_MRGCOP, SCREENS) == MCOP_NO_MEM && !locks, "and returns its error");
    call(CALL_LOADVIEW, 0);
    check(loads == 1 && !last, "LoadView(NULL) is the native call");
    call(CALL_LOADVIEW, SCREENS);
    check(loads == 2 && last == &view_lord && !raw_calls, "LoadView() of the saved ActiView brings AROS's View back");

    start(NULL);
    memset(memory + OWN, 0, 18);
    check(call(CALL_MRGCOP, OWN) == MCOP_NOP, "MrgCop() has nothing to do for a View without a ViewPort");
    m68k_write32(&ctx, OWN, 0x2400);
    check(call(CALL_MRGCOP, OWN) == MCOP_OK, "and succeeds for one with a ViewPort");
    call(CALL_LOADVIEW, OWN);
    check(!raw_calls && !merges && !loads, "a View of the program's own does not reach native code");
    call(CALL_MRGCOP, MEM_SIZE - 17);
    call(CALL_LOADVIEW, MEM_SIZE - 17);
    check(!raw_calls && !merges && !loads, "nor does one that does not fit");

    call(CALL_MRGCOP, HANDLE);
    check(merges == 1 && last == &view_lord, "MrgCop(ViewAddress()) is the native call");
    last = NULL;
    call(CALL_LOADVIEW, HANDLE);
    check(loads == 1 && last == &view_lord, "and so is LoadView(ViewAddress())");
}

/* With the chips of a library the display is the program's own. */
static void test_own_display(void)
{
    start(&ctx);
    check(call(CALL_MRGCOP, SCREENS) == MERGED && chip_view == SCREENS && !raw_calls && !merges,
          "with its own display MrgCop() is the chips' and leaves AROS alone");
    call(CALL_LOADVIEW, OWN);
    check(!raw_calls && !loads && m68k_read32(&ctx, GB + M68K_GB_ACTIVIEW) == OWN && chip_view == OWN,
          "and LoadView() sets its ActiView and goes to the chips");
}

int main(void)
{
    test_init();
    test_shown_by_aros();
    test_own_display();
    printf("program view layout: %d failed\n", failures);
    return failures != 0;
}
