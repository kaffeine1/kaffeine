/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    The interface between m68kemu and a library of custom chips: an optional
    library that emulates the Amiga's custom chips and CIAs for one program,
    in place of m68kemu's own set. CHIPSET.md is its specification. The
    file is installed as <libraries/m68kemu_chips.h>, and a library is built
    against that.
*/
#ifndef M68KEMU_CHIPS_H
#define M68KEMU_CHIPS_H

#include <exec/types.h>

/* The library m68kemu opens, and what it passes in D0 to the library's
   first function (offset 5), with the size of struct M68KChipsOps in D1.
   The function returns the table, or NULL for what it does not know. */
#define M68KCHIPS_LIBRARY       "chipset.library"
#define M68KCHIPS_INTERFACE     0x4D434801UL    /* "MCH", interface 1 */

/* What the calls return */
#define M68KCHIPS_OK            0
#define M68KCHIPS_ERR_NAME      1   /* the library has no chips of that name */
#define M68KCHIPS_ERR_NOMEM     2
#define M68KCHIPS_ERR_RAM       3   /* it cannot use the memory it was offered */
#define M68KCHIPS_ERR_TIME      4   /* a time before the one it has reached */
#define M68KCHIPS_ERR_ACCESS    5   /* a register it does not have */
#define M68KCHIPS_ERR_FAULT     6   /* the chips reached outside their memory */
#define M68KCHIPS_ERR_OTHER     7   /* and any other number: they failed */

/* What m68kemu lends the chips of one program. All of it stays valid, and
   ram_written may be called, from open() until close() returns. Every call
   of the interface is made with the program's lock held, one at a time. */
struct M68KChipsHost
{
    ULONG   size_of;
    APTR    host;                   /* the first argument of ram_written */
    UBYTE  *ram;                    /* the program's memory from its address 0 */
    ULONG   ram_size;               /* the most the chips may take of it */
    /* The chips wrote the program's memory themselves (disk or blitter DMA). */
    void  (*ram_written)(APTR host, ULONG addr, ULONG size);
};

/* What open() answers */
struct M68KChipsOpened
{
    APTR    chips;                  /* the first argument of the other calls */
    ULONG   ram_size;               /* how much of the memory is Chip RAM, at most what was offered */
    ULONG   clock_hz;               /* the unit of every time below, in a second */
};

/* The chips after a call. Times count from open(). */
struct M68KChipsState
{
    UQUAD   time;                   /* where the chips are */
    UQUAD   deadline;               /* before this time the program cannot notice them */
    UWORD   intena;                 /* as INTENAR and INTREQR read */
    UWORD   intreq;
    UBYTE   follow;                 /* the deadline cannot be told: every instruction counts */
    UBYTE   stop;                   /* the program is to end, without a fault */
};

struct M68KChipsOps
{
    ULONG   size_of;
    ULONG   interface;              /* M68KCHIPS_INTERFACE */

    LONG  (*open)(const struct M68KChipsHost *host, CONST_STRPTR name,
                  struct M68KChipsOpened *opened, struct M68KChipsState *state);
    void  (*close)(APTR chips);
    /* Bring the chips to a time. It never goes back. */
    LONG  (*advance)(APTR chips, UQUAD time, struct M68KChipsState *state);
    /* A register of the CIA or custom pages, at the address the program
       uses, 1 or 2 bytes wide, at a time the chips are brought to first.
       A value is the bytes in the program's order, in the low bits. */
    LONG  (*read)(APTR chips, UQUAD time, ULONG addr, ULONG size, ULONG *value,
                  struct M68KChipsState *state);
    LONG  (*write)(APTR chips, UQUAD time, ULONG addr, ULONG size, ULONG value,
                   struct M68KChipsState *state);
};

#endif
