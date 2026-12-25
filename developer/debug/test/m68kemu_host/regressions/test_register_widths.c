/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Byte and word arguments in 68k registers. A compiled program loads them
    with MOVE.B or MOVE.W, so the rest of the register holds an old value.
    The thunks are the ones the library tables name; the native calls record
    what they get, with the argument types of the AROS prototypes.
*/
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t UBYTE;
typedef int8_t BYTE;
typedef uint16_t UWORD;
typedef int16_t WORD;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uintptr_t IPTR;
typedef int16_t BOOL;
typedef void *APTR;
typedef char *STRPTR;
typedef const char *CONST_STRPTR;
#define TRUE 1
#define FALSE 0
#define bug printf

struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size;
    BOOL trace_calls;
};
struct M68KThunkEntry
{
    ULONG lvo;
    IPTR (*thunk)(struct M68KEmuContext *, void *);
};
struct Cpu { ULONG d[8], a[8]; };
static ULONG M68KEmu_GetD(void *cpu, int n) { return ((struct Cpu *)cpu)->d[n]; }
static ULONG M68KEmu_GetA(void *cpu, int n) { return ((struct Cpu *)cpu)->a[n]; }

enum { MEM_SIZE = 0x1000, SCREEN = 0x100, BUFFER = 0x400 };
static UBYTE memory[MEM_SIZE];
static unsigned checks, failures;

static void check(BOOL ok, const char *what)
{
    checks++;
    if (!ok)
    {
        failures++;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

struct Screen { int unused; };
static struct Screen workbench;
static unsigned screens_locked;

static void *shadow_lookup(struct M68KEmuContext *ctx, ULONG addr)
{
    (void)ctx;
    (void)addr;
    return NULL;
}

static ULONG shadow_create_by_name(struct M68KEmuContext *ctx, const char *name, const void *native)
{
    (void)ctx;
    return !strcmp(name, "Screen") && native == &workbench ? SCREEN : 0;
}

static struct Screen *LockPubScreen(CONST_STRPTR name)
{
    check(!strcmp(name, "Workbench"), "the Workbench screen is asked for by name");
    screens_locked++;
    return &workbench;
}

static void UnlockPubScreen(CONST_STRPTR name, const struct Screen *screen)
{
    (void)name;
    if (screen == &workbench)
        screens_locked--;
}

#include "register-widths.inc"

static ULONG call(const struct M68KThunkEntry *table, ULONG lvo, struct Cpu *cpu)
{
    struct M68KEmuContext ctx = { memory, MEM_SIZE, FALSE };

    for (; table->lvo != lvo; table++)
        ;
    return (ULONG)table->thunk(&ctx, cpu);
}

static void check_screen_data(void)
{
    struct Cpu cpu = { .a = { BUFFER }, .d = { 0x12340040, 0x00070000 | WBENCHSCREEN } };

    memset(memory + SCREEN, 0x5A, M68K_SIZEOF_SCREEN);
    memset(memory + BUFFER, 0, M68K_SIZEOF_SCREEN);
    check(call(intuition_manual, 426, &cpu) == TRUE, "GetScreenData reads the screen type as a word");
    check(memory[BUFFER] == 0x5A && memory[BUFFER + 0x3F] == 0x5A, "GetScreenData copies the bytes asked for");
    check(memory[BUFFER + 0x40] == 0, "GetScreenData stops at the size in the low word");
    check(screens_locked == 0, "GetScreenData leaves no screen locked");

    memory[BUFFER] = 0;
    cpu.d[0] = 0x12340000;
    check(call(intuition_manual, 426, &cpu) == FALSE && memory[BUFFER] == 0,
          "GetScreenData with a size of zero in the low word copies nothing");
}

int main(void)
{
    check_screen_data();
    printf("register widths: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
