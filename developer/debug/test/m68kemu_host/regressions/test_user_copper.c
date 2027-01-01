/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Host regression for the user Copper lists a 68k program makes with
    UCopperListInit(), CWait(), CMove() and CBump(). They are the program's
    own structures: twelve bytes for a UCopList, in big endian byte order.
*/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t UBYTE;
typedef uint16_t UWORD;
typedef int16_t WORD;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uintptr_t IPTR;
typedef void *APTR;
typedef int BOOL;

#define TRUE 1
#define FALSE 0
#define MEMF_PUBLIC 1
#define MEMF_CLEAR (1UL << 16)

struct ViewPort { int unused; };
struct M68KEmuContext { UBYTE *mem; ULONG mem_size; };

#define MEM_SIZE 0x10000
#define HEAP     0x8000
static UBYTE memory[MEM_SIZE];
static struct M68KEmuContext ctx = { .mem = memory, .mem_size = MEM_SIZE };
static ULONG regs_d[8], regs_a[8];
#define THUNK_D(n) regs_d[n]
#define THUNK_A(n) regs_a[n]
#define THUNK_PTR(n) m68k_to_host_or_shadow(ctx, regs_a[n])
#define THUNK_DPTR(n) m68k_to_host_or_shadow(ctx, regs_d[n])

static int failures, raw_calls, native_frees;
static struct ViewPort native_vp;
#define SCREEN_VP 0x0100

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

static void *m68k_to_host_or_shadow(struct M68KEmuContext *c, ULONG addr)
{
    return addr == SCREEN_VP ? (void *)&native_vp : addr && addr < c->mem_size ? c->mem + addr : NULL;
}

static void *shadow_lookup(struct M68KEmuContext *c, ULONG addr)
{
    (void)c;
    return addr == SCREEN_VP ? &native_vp : NULL;
}

/* A native function that got the program's list writes a native one into it. */
static void native_list(APTR list)
{
    raw_calls += (UBYTE *)list >= memory && (UBYTE *)list < memory + MEM_SIZE;
}
static void CBump(APTR ucl) { native_list(ucl); }
static void CMove(APTR ucl, APTR reg, WORD value) { (void)reg; (void)value; native_list(ucl); }
static void CWait(APTR ucl, WORD v, WORD h) { (void)v; (void)h; native_list(ucl); }
static APTR UCopperListInit(APTR ucl, WORD n) { (void)n; native_list(ucl); return NULL; }
static void FreeCopList(APTR list) { native_list(list); }
static void FreeVPortCopLists(struct ViewPort *vp) { native_list(vp); native_frees += vp == &native_vp; }
static ULONG m68k_native_out(struct M68KEmuContext *c, APTR native) { (void)c; (void)native; return 0; }

/* A heap that remembers its blocks and can run out. */
static struct { ULONG addr, size; } blocks[256];
static unsigned num_blocks, live, bad_frees, left = 1000;
static ULONG heap_at = HEAP;

static ULONG M68KEmu_HeapAlloc(struct M68KEmuContext *c, ULONG size, ULONG flags)
{
    (void)flags;
    if (!left || num_blocks == 256)
        return 0;
    left--;
    live++;
    blocks[num_blocks].addr = heap_at;
    blocks[num_blocks++].size = size;
    memset(c->mem + heap_at, 0, size);
    heap_at += (size + 15) & ~15UL;
    return heap_at - ((size + 15) & ~15UL);
}

static BOOL M68KEmu_HeapFreeExact(struct M68KEmuContext *c, ULONG addr, ULONG size)
{
    (void)c;
    for (unsigned i = 0; i < num_blocks; i++)
        if (blocks[i].addr == addr && blocks[i].size == size)
        {
            blocks[i].addr = 0;
            live--;
            return TRUE;
        }
    bad_frees++;
    return FALSE;
}

static void M68KEmu_HeapFree(struct M68KEmuContext *c, ULONG addr, ULONG size)
{
    (void)M68KEmu_HeapFreeExact(c, addr, size);
}

static BOOL m68k_write_allowed(struct M68KEmuContext *c, ULONG addr)
{ (void)c; (void)addr; return TRUE; }
static void m68k_low_write_trap(struct M68KEmuContext *c, ULONG addr, const char *who)
{ (void)c; (void)addr; (void)who; }

#include "thunks.inc"

static ULONG r32(ULONG at) { return m68k_read32(&ctx, at); }
static UWORD r16(ULONG at) { return m68k_read16(&ctx, at); }

static void cmove(ULONG ucl, ULONG reg, UWORD value)
{
    regs_a[1] = ucl; regs_d[0] = reg; regs_d[1] = 0xABCD0000U | value;
    CALL_CMOVE(&ctx, NULL);
    regs_a[1] = ucl;
    CALL_CBUMP(&ctx, NULL);
}

static void cwait(ULONG ucl, UWORD v, UWORD h)
{
    regs_a[1] = ucl; regs_d[0] = v; regs_d[1] = h;
    CALL_CWAIT(&ctx, NULL);
    regs_a[1] = ucl;
    CALL_CBUMP(&ctx, NULL);
}

static ULONG init(ULONG ucl, UWORD n)
{
    regs_a[0] = ucl; regs_d[0] = n;
    return (ULONG)CALL_UCOPPERLISTINIT(&ctx, NULL);
}

static ULONG new_ucl(void)
{
    return M68KEmu_HeapAlloc(&ctx, 12, MEMF_PUBLIC | MEMF_CLEAR);
}

/* Follow the list as a display would: the n-th instruction, past the links. */
static ULONG instruction(ULONG ucl, unsigned n)
{
    ULONG at = r32(r32(ucl + 4) + 12);

    for (;; at += 6)
    {
        if (r16(at) == 2)
            at = r32(r32(at + 2) + 12);
        if (!n--)
            return at;
    }
}

static void test_layout(void)
{
    ULONG ucl = new_ucl(), cl, ins, guard;

    /* what lies behind the twelve bytes belongs to someone else */
    guard = ucl + 12;
    memset(memory + guard, 0x5A, 4);
    cwait(ucl, 40, 0);
    check(raw_calls == 0, "native code does not get the program's list");
    if (raw_calls)
        return;
    cl = r32(ucl + 4);
    check(r32(guard) == 0x5A5A5A5A, "nothing behind the UCopList is written");
    check(cl && r32(ucl + 8) == cl, "a cleared UCopList gets its first list from CWait");
    ins = r32(cl + 12);
    check(ins && r16(cl + 30) == 16 && r16(cl + 28) == 1 && r32(cl + 16) == ins + 6,
          "CBump counts the instruction and goes on behind it");
    check(r16(ins) == 1 && r16(ins + 2) == 40 && r16(ins + 4) == 0, "CWait writes opcode 1 and the position");
    cmove(ucl, 0xDFF180, 0x0F00);
    check(r16(ins + 6) == 0 && r16(ins + 8) == 0x180 && r16(ins + 10) == 0x0F00,
          "CMove writes opcode 0, the register's offset and the value");
}

static void test_growth(void)
{
    ULONG ucl = new_ucl(), cl = init(ucl, 4), last, count;
    int order = TRUE;

    check(cl && cl == r32(ucl + 4) && cl == r32(ucl + 8) && r16(cl + 30) == 4,
          "UCopperListInit makes a list of the size asked for and returns it");
    for (unsigned i = 0; i < 40; i++)
        cmove(ucl, 0x180, (UWORD)(0x100 + i));
    for (unsigned i = 0; i < 40; i++)
        order &= r16(instruction(ucl, i) + 4) == 0x100 + i;
    check(order, "forty instructions in a list of four stay in order through its extensions");
    last = r32(ucl + 8);
    check(last != cl && r32(cl) && r32(last) == 0, "the UCopList names the last of the lists");

    count = live;
    check(init(ucl, 4) == cl && r32(ucl + 8) == cl && r16(cl + 28) == 0 && r32(cl + 16) == r32(cl + 12),
          "a second UCopperListInit starts the same list again");
    for (unsigned i = 0; i < 40; i++)
        cmove(ucl, 0x182, (UWORD)(0x200 + i));
    for (unsigned i = 0, order2 = TRUE; i < 40; i++)
    {
        order2 &= r16(instruction(ucl, i) + 4) == 0x200 + i;
        if (i == 39)
            check(order2 && live == count, "and its extensions are used again");
    }
}

static void test_no_memory(void)
{
    ULONG ucl = new_ucl(), cl;

    left = 1;
    cwait(ucl, 1, 2);
    check(r32(ucl + 4) == 0, "without memory for the first list nothing is written");
    left = 2;
    cl = init(ucl, 2);
    cmove(ucl, 0x180, 1);
    cmove(ucl, 0x180, 2);
    cmove(ucl, 0x180, 3);
    check(cl && r32(cl) == 0 && r16(r32(cl + 12) + 4) == 1 && r16(r32(cl + 12) + 10) == 3 &&
          r32(ucl + 8) == cl, "without memory for an extension the last instruction is overwritten");
    left = 1000;
}

static void test_free(void)
{
    ULONG first, second, before = live;
    ULONG vp = 0x0200;

    first = new_ucl();
    second = new_ucl();
    for (unsigned i = 0; i < 30; i++)
        cmove(first, 0x180, (UWORD)i), cwait(second, (UWORD)i, 0);
    m68k_write32(&ctx, first, second);
    m68k_write32(&ctx, vp + 20, first);
    regs_a[0] = vp;
    CALL_FREEVPORTCOPLISTS(&ctx, NULL);
    check(live == before && !bad_frees && r32(vp + 20) == 0 && native_frees == 0,
          "FreeVPortCopLists frees the lists of the program's ViewPort");

    first = new_ucl();
    cmove(first, 0x180, 1);
    m68k_write32(&ctx, SCREEN_VP + 20, first);
    regs_a[0] = SCREEN_VP;
    CALL_FREEVPORTCOPLISTS(&ctx, NULL);
    check(live == before && native_frees == 1, "and those of a screen, with the screen's own side");

    first = new_ucl();
    for (unsigned i = 0; i < 30; i++)
        cmove(first, 0x180, (UWORD)i);
    regs_a[0] = r32(first + 4);
    CALL_FREECOPLIST(&ctx, NULL);
    check(live == before + 1 && !bad_frees, "FreeCopList frees a list with its extensions");
}

static void test_bad(void)
{
    const ULONG addresses[] = { 0, 0x0301, MEM_SIZE - 8, 0xFFFFFFF0U };
    ULONG before = live;
    static UBYTE copy[HEAP];

    memcpy(copy, memory, HEAP);
    for (unsigned i = 0; i < 4; i++)
    {
        cmove(addresses[i], 0x180, 1);
        cwait(addresses[i], 1, 1);
        check(init(addresses[i], 8) == 0, "an address that holds no UCopList is refused");
    }
    check(!memcmp(copy, memory, HEAP) && live == before, "and nothing is written or allocated");
}

int main(void)
{
    test_layout();
    if (raw_calls)
        return 1;
    test_growth();
    test_no_memory();
    test_free();
    test_bad();
    check(raw_calls == 0, "native code never got a list of the program");
    return failures != 0;
}
