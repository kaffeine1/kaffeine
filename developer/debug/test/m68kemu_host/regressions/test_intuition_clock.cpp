/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    A program that waits for IntuitionBase->Seconds or Micros to change reads
    its own copy of the base in a loop, without a library call. The fixture
    runs such a loop on the real CPU loop while a host thread plays Intuition.
*/
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <math.h>
#include <unistd.h>

#include "m68kemu_intern.h"
#include "m68kemu_thunks.h"
#define M68KEMU_HOST_WITH_MOIRA
#define m68k_log fixture_unused_log
#include "m68kemu_host_stubs.inc"
#undef m68k_log

#include "m68kemu_memory.c"
#include "m68kemu_moira.cpp"

extern "C" {
ULONG M68KEmu_OpenLibrary(struct M68KEmuContext *, const char *) { return 0; }
ULONG M68KEmu_LoadM68KLibrary(struct M68KEmuContext *, const char *, ULONG) { return 0; }
void m68k_log(struct M68KEmuContext *, const char *, ...) {}
}

const struct M68KThunkEntry m68kemu_thunks_exec[] = { {0, nullptr} };
const ULONG m68kemu_thunks_exec_count = 0;
const struct M68KThunkEntry m68kemu_thunks_dos[] = { {0, nullptr} };
const ULONG m68kemu_thunks_dos_count = 0;

struct IntuitionBase { ULONG Seconds, Micros; };
static IntuitionBase native = { 1000, 40 };
#ifndef M68K_IB_SECONDS
#define M68K_IB_SECONDS 72
#endif
#include "clock.inc"

static int failures;

static void check(bool ok, const char *what)
{
    std::printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

static void no_end(int)
{
    static const char text[] = "FAIL: the program waits for ever for the time to change\n";
    (void)!write(1, text, sizeof(text) - 1);
    _exit(1);
}

/* A call that takes until the next second */
static IPTR passes_time(struct M68KEmuContext *, void *)
{
    native.Seconds++;
    native.Micros = 7;
    return 0;
}
static const M68KThunkEntry thunks[] = { {6, passes_time} };
static const M68KThunkEntry generated[] = { {12, passes_time} };

static ULONG run_guest(M68KEmuContext *ctx, ULONG code, ULONG base, ULONG a0)
{
    ULONG regs[15] = {};
    regs[8] = a0;
    regs[14] = base;
    return M68KEmu_Call68k(ctx, nullptr, code, regs);
}

int main()
{
    struct M68KEmuLibBase emu_base = {};
    auto *ctx = M68KEmu_CreateContext(&emu_base);
    if (!ctx)
        return 1;
    ctx->running = TRUE;
    ctx->orphan.running = TRUE;     /* The host task-state stub returns the orphan. */
    m68k_write16(ctx, M68KEMU_RTE_ADDR, M68K_OP_RTE);
    ctx->low_guard = TRUE;
    ctx->m68k_sysbase = M68KEmu_SetupLibBase(ctx, 0, "exec.library", 70, m68kemu_thunks_exec, 0, nullptr, 0);
    ULONG ib = M68KEmu_SetupLibBase(ctx, 1, "fixture.library", 3, thunks, 1, generated, 1);
    ULONG heap = M68KEmu_HeapAlloc(ctx, 256, MEMF_CLEAR);
    if (!ib || !heap)
        return 1;
    const ULONG code = heap, base = heap + 64, seconds = base + M68K_IB_SECONDS;

    /* before the program has the library nothing is written */
    m68k_write32(ctx, seconds, 1000);
    m68k_write32(ctx, seconds + 4, 40);
#ifdef CLOCK_RUNS
    m68k_intuition_clock(ctx);
    check(m68k_read32(ctx, seconds) == 1000 && m68k_read32(ctx, 0) == 0, "no time without the library");
    intuition_clock_start(ctx, base, &native);
#endif

    /* MOVE.L (A0),D0; loop: CMP.L (A0),D0; BEQ.S loop; MOVE.L (A0),D0; RTS */
    static const UWORD wait[] = { 0x2010, 0xB090, 0x67FC, 0x2010, 0x4E75 };
    for (ULONG i = 0; i < sizeof(wait) / sizeof(*wait); i++)
        m68k_write16(ctx, code + i * 2, wait[i]);
    std::signal(SIGALRM, no_end);
    alarm(10);
    std::thread intuition([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        __atomic_store_n(&native.Micros, 20040, __ATOMIC_RELEASE);
        __atomic_store_n(&native.Seconds, 1001, __ATOMIC_RELEASE);
    });
    check(run_guest(ctx, code, 0, seconds) == 1001, "a loop that reads Seconds sees them change");
    intuition.join();
    alarm(0);
    check(m68k_read32(ctx, seconds + 4) == 20040, "and Micros with them");

    /* MOVE.L A0,-(SP); JSR d16(A6); MOVEA.L (SP)+,A0; MOVE.L (A0),D0; RTS */
    static const UWORD call[] = { 0x2F08, 0x4EAE, 0xFFFA, 0x205F, 0x2010, 0x4E75 };
    for (ULONG i = 0; i < sizeof(call) / sizeof(*call); i++)
        m68k_write16(ctx, code + i * 2, call[i]);
    check(run_guest(ctx, code, ib, seconds) == 1002, "the time is right after a library call");
    m68k_write16(ctx, code + 4, 0xFFF4);
    check(run_guest(ctx, code, ib, seconds) == 1003 && m68k_read32(ctx, seconds + 4) == 7,
          "and after one of a generated thunk");

    /* A program loads its data over the base, and later puts the system back. */
    const ULONG micros = seconds + 4, data = 0x512FE60B;
    for (ULONG at : { seconds, micros })
    {
        const ULONG kept = m68k_read32(ctx, at);
        m68k_write32(ctx, at, data);
        run_guest(ctx, code, ib, seconds);
        check(m68k_read32(ctx, at) == data && m68k_read32(ctx, seconds + micros - at) != data &&
              native.Seconds != m68k_read32(ctx, seconds),
              at == seconds ? "data over Seconds stays the program's" : "data over Micros stays the program's");
        m68k_write32(ctx, at, kept);
        run_guest(ctx, code, ib, seconds);
        check(m68k_read32(ctx, seconds) == native.Seconds && m68k_read32(ctx, micros) == 7,
              "the time goes on when the base is put back");
    }
    M68KEmu_DestroyContext(ctx);
    return failures != 0;
}
