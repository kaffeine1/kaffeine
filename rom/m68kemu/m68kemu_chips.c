/*
    Copyright (C) 2026-2027, The AROS Development Team. All rights reserved.

    The custom chips of a library, for one program: m68kemu's side of the
    interface of m68kemu_chips.h, which CHIPSET.md specifies. The library
    is opened for the program that asked for it by name in M68KEMU_CHIPSET,
    is lent the low part of the program's memory as Chip RAM, and is told
    the program's time: the cycles of its CPU, and the host's time while
    all of its tasks sleep. Interrupt delivery stays with m68kemu, which
    reads the chips' INTENA and INTREQ after every call.
*/
#include <aros/libcall.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <string.h>

#include "m68kemu_intern.h"
#include "m68kemu_offsets.h"
#include "m68kemu_chips.h"

const struct M68KChipsOps *m68k_chips_table(struct Library *base)
{
    return (const struct M68KChipsOps *)AROS_LC2(APTR, M68KChips_GetInterface,
        AROS_LCA(ULONG, M68KCHIPS_INTERFACE, D0),
        AROS_LCA(ULONG, sizeof(struct M68KChipsOps), D1),
        struct Library *, base, 5, M68KChips);
}

UQUAD m68k_chips_host_clock(struct M68KEmuContext *ctx, ULONG *hz)
{
    return m68k_chipset_eclock(ctx, hz);
}

/* CPU cycles in one of the chips' clocks: a 68000 on a colour clock twice
   as slow as its own. Moira counts the cycles of the CPU it plays, so this
   is the rate at which the program's time passes and no claim about the
   time one instruction takes. */
#define CHIPS_CYCLES_PER_CLOCK 2

/* Where the least Chip RAM a program can be given ends */
#define CHIPS_RAM_MIN 0x080000

#define CHIPS_INTENA 0x09A
#define CHIPS_INTREQ 0x09C
#define CHIPS_DMACONR 0x002
#define CHIPS_DMACON  0x096
#define CHIPS_DMACON_BBUSY  0x4000
#define CHIPS_DMACON_BLTPRI 0x0400
#define CHIPS_DMACON_DMAEN  0x0200
#define CHIPS_DMACON_COPEN  0x0080
#define CHIPS_DMACON_BLTEN  0x0040
#define CHIPS_BLIT_STEP 8               /* clocks between two looks at a blit that holds the CPU */
#define CHIPS_BLIT_MOST 0x100000        /* the most clocks one access waits for it */
#define CHIPS_COP1LC 0x080
#define CHIPS_COP2LC 0x084
#define CHIPS_COPJMP2 0x08A
#define CHIPS_VPOSW 0x02A
#define CHIPS_VPOSR  0x004
#define CHIPS_VHPOSR 0x006
#define CHIPS_SPR0PT 0x120

/* The copper lists of a machine that shows nothing. The first, as the one
   graphics.library keeps in COP1LC: the eight sprite pointers set to an
   empty sprite, then the jump to the second. The second, where
   graphics.library has the lists of its View: a wait that never ends. */
#define CHIPS_IDLE_SPRITE 8
#define CHIPS_IDLE_FIRST  (8 * 2 * 4 + 4 + 4)
#define CHIPS_IDLE_SIZE   (CHIPS_IDLE_SPRITE + CHIPS_IDLE_FIRST + 4)

/* The display registers nobody reads back, as a PAL Workbench leaves them:
   its window and its fetch, no shift, the playfields before the sprites,
   no modulo, and no bitplanes, since there is no Workbench picture. */
static const UWORD chips_idle_registers[][2] =
{
    { 0x08E, 0x2C81 }, { 0x090, 0x2CC1 }, { 0x092, 0x003C }, { 0x094, 0x00D4 },
    { 0x100, 0x0200 }, { 0x102, 0x0000 }, { 0x104, 0x0024 }, { 0x108, 0x0000 }, { 0x10A, 0x0000 },
};

/* The time the program sleeps passes for the chips in steps of a raster
   line of a PAL display when they cannot tell their deadline. */
#define CHIPS_LINES_PER_SECOND 15625
/* What a sleep leaves for the chips to go through is at most this part of
   a second: the rest was no time of the program's. */
#define CHIPS_SLEEP_PART 10
/* How long a wait sleeps before it looks at the chips: when nothing of
   theirs can interrupt it, and when something can and they cannot tell
   their deadline. */
#define CHIPS_SLEEP_US  20000
#define CHIPS_FOLLOW_US 1000

struct M68KChips
{
    struct Library *base;
    const struct M68KChipsOps *ops;
    APTR    chips;
    struct M68KChipsHost host;
    struct M68KChipsState state;        /* after the last call */
    UQUAD   cpu_time;                   /* the program's time: state.time may be behind it */
    UQUAD   idle;                       /* time the program slept that is not in cpu_time yet */
    UQUAD   asleep_at;                  /* the host's clock when the program's lock was let go */
    UQUAD   slept;                      /* what of a sleep is not a whole clock yet, in host_hz parts */
    ULONG   clock_hz;                   /* the chips' unit */
    ULONG   line;                       /* a raster line in it */
    ULONG   host_hz;                    /* the host's clock; 0: there is none, and no time passes in a sleep */
    ULONG   cop_first;                  /* the system's Copper list of chips_idle_display(), 0: none */
    ULONG   cop_second;                 /* and the list it jumps to, the frame's */
    BOOL    asleep;                     /* no task of the program holds its lock */
    UWORD   dmacon;                     /* DMACONR with CPU writes applied. BBUSY is valid only at the read. */
    BOOL    dma_unknown;                /* the Copper or a byte write may have changed them */
    UBYTE   cycles;                     /* CPU cycles that are not a whole clock yet */
    BOOL    failed;
    char    name[32];
};

static const char *chips_error(LONG status)
{
    switch (status)
    {
    case M68KCHIPS_ERR_NAME:   return "the library has no chips of that name";
    case M68KCHIPS_ERR_NOMEM:  return "the chips have no memory";
    case M68KCHIPS_ERR_RAM:    return "the chips cannot use the program's memory";
    case M68KCHIPS_ERR_TIME:   return "the chips refused the program's time";
    case M68KCHIPS_ERR_ACCESS: return "the program used a register the chips do not have";
    case M68KCHIPS_ERR_FAULT:  return "the chips reached outside their memory";
    }
    return "the chips failed";
}

/* The chips can no longer be the program's: it ends as after a fault. */
static void chips_failed(struct M68KEmuContext *ctx, const char *why)
{
    struct M68KChips *c = ctx->chips;

    m68k_log(ctx, "M68KEMU_CHIPSET is \"%s\" and %s; the program is stopped", c->name, why);
    c->failed = TRUE;
    ctx->chipset_behind = FALSE;
    m68k_program_stop(ctx, TRUE);
}

/* After every call, which was made for the program's time: the chips are
   there now, and the dispatcher of m68kemu_chipset.c reads their INTENA and
   INTREQ. */
static void chips_taken(struct M68KEmuContext *ctx, LONG status)
{
    struct M68KChips *c = ctx->chips;
    const char *why = NULL;

    if (status != M68KCHIPS_OK)
        why = chips_error(status);
    else if (c->state.time != c->cpu_time)
        why = "the chips are not at the program's time";
    if (why)
    {
        chips_failed(ctx, why);
        return;
    }
    ctx->chipset.intena = c->state.intena;
    ctx->chipset.intreq = c->state.intreq;
    ctx->chipset_behind = FALSE;
    if (c->state.stop && ctx->running)
        m68k_program_stop(ctx, FALSE);
}

static void chips_advance(struct M68KEmuContext *ctx)
{
    struct M68KChips *c = ctx->chips;

    if (c->failed || c->state.time >= c->cpu_time)
        return;
    chips_taken(ctx, c->ops->advance(c->chips, c->cpu_time, &c->state));
}

/* While no task of the program holds its lock, all of them sleep in native
   calls and the program's time is the host's. The task that lets go of the
   lock notes the host's clock, the task that takes it counts what passed. */
void m68k_chips_asleep(struct M68KEmuContext *ctx)
{
    struct M68KChips *c = ctx->chips;
    ULONG hz;

    if (!c->host_hz || c->failed)
        return;
    c->asleep_at = m68k_chips_host_clock(ctx, &hz);
    c->asleep = TRUE;
}

void m68k_chips_awake(struct M68KEmuContext *ctx)
{
    struct M68KChips *c = ctx->chips;
    const UQUAD most = c->clock_hz / CHIPS_SLEEP_PART;
    UQUAD now, ticks;
    ULONG hz;

    if (!c->asleep)
        return;
    c->asleep = FALSE;
    now = m68k_chips_host_clock(ctx, &hz);
    ticks = now > c->asleep_at ? now - c->asleep_at : 0;
    if (ticks > c->host_hz)             /* over the most that is kept, whatever the two rates */
        ticks = c->host_hz;
    ticks = ticks * c->clock_hz + c->slept;
    c->slept = ticks % c->host_hz;
    c->idle += ticks / c->host_hz;
    if (c->idle > most)
    {
        c->idle = most;
        c->slept = 0;
    }
}

/* The Copper can write DMACON. Remember when it could have done so, before
   an advance replaces the deadline, even if it leaves the Copper stopped. */
static void chips_elapsed(struct M68KChips *c, UQUAD clocks)
{
    const UWORD copper = CHIPS_DMACON_DMAEN | CHIPS_DMACON_COPEN;

    c->cpu_time += clocks;
    if (clocks && (c->dmacon & copper) == copper &&
        (c->state.follow || c->cpu_time >= c->state.deadline))
        c->dma_unknown = TRUE;
}

/* The program is running again: what it slept, and the chips have not gone
   through in its wait, has passed. Not while an interrupt that a wait
   started is served: its handlers run at the time of their request. */
static void chips_slept(struct M68KEmuContext *ctx)
{
    struct M68KChips *c = ctx->chips;

    if (c->idle && !ctx->chipset.irq_active)
    {
        chips_elapsed(c, c->idle);
        c->idle = 0;
    }
}

/* The chips lag behind the program for as long as it cannot notice. Bring
   them to its time: before its memory is written behind their back, and
   before their requests are looked at. */
static void chips_reach(struct M68KEmuContext *ctx)
{
    chips_slept(ctx);
    chips_advance(ctx);
}

/* The wait of a sleeping program lets the time it slept pass for the chips
   in steps that no request can hide in: to their deadline, or by a raster
   line when they cannot tell it. It stops at the first step that brought a
   new request of an armed source. */
static BOOL chips_idle(struct M68KEmuContext *ctx, UWORD armed)
{
    struct M68KChips *c = ctx->chips;

    while (c->idle && !c->failed && !c->state.stop)
    {
        const UWORD before = ctx->chipset.intreq;
        UQUAD step = c->line;

        if (!c->state.follow && c->state.deadline > c->cpu_time)
            step = c->state.deadline - c->cpu_time;
        if (step > c->idle)
            step = c->idle;
        c->idle -= step;
        chips_elapsed(c, step);
        chips_advance(ctx);
        if (ctx->chipset.intreq & ~before & armed)
            return TRUE;
    }
    return FALSE;
}

static ULONG chips_sleep_us(struct M68KEmuContext *ctx, UWORD armed)
{
    struct M68KChips *c = ctx->chips;
    UQUAD left;

    if (c->failed || !c->host_hz)
        return 0xFFFFFFFFu;
    if (c->idle)
        return 0;
    if (!armed)
        return CHIPS_SLEEP_US;
    if (c->state.follow)
        return CHIPS_FOLLOW_US;
    left = c->state.deadline > c->cpu_time ? c->state.deadline - c->cpu_time : 0;
    if (left >= c->clock_hz / (1000000 / CHIPS_SLEEP_US))
        return CHIPS_SLEEP_US;
    return (ULONG)(left * 1000000 / c->clock_hz) + 1;
}

static void chips_cycles(struct M68KEmuContext *ctx, UQUAD cycles)
{
    struct M68KChips *c = ctx->chips;

    if (c->failed)
        return;
    chips_slept(ctx);
    cycles += c->cycles;
    c->cycles = cycles % CHIPS_CYCLES_PER_CLOCK;
    chips_elapsed(c, cycles / CHIPS_CYCLES_PER_CLOCK);
    if (c->state.follow || c->cpu_time >= c->state.deadline)
        chips_advance(ctx);
    else
        ctx->chipset_behind = c->state.time < c->cpu_time;
}

/* Wait before the access, even the write that clears BLTPRI. Each read
   runs the chips to cpu_time. Moira adds only the cycles it counts from
   here on. If the blitter never lets go, let this access through anyway. */
static BOOL chips_blit_first(struct M68KEmuContext *ctx, BOOL read_dmacon)
{
    const ULONG held = CHIPS_DMACON_BBUSY | CHIPS_DMACON_BLTPRI |
                       CHIPS_DMACON_DMAEN | CHIPS_DMACON_BLTEN;
    struct M68KChips *c = ctx->chips;
    ULONG waited = 0, dmacon;

    if (c->failed || c->state.stop)
        return FALSE;
    chips_slept(ctx);
    if (!read_dmacon && !c->dma_unknown && !(c->dmacon & CHIPS_DMACON_BLTPRI))
        return TRUE;

    for (;;)
    {
        chips_taken(ctx, c->ops->read(c->chips, c->cpu_time, M68KEMU_CUSTOM_BASE + CHIPS_DMACONR,
                                      2, &dmacon, &c->state));
        if (c->failed || c->state.stop)
            return FALSE;
        if ((dmacon & held) != held || waited >= CHIPS_BLIT_MOST)
        {
            c->dmacon = (UWORD)dmacon;
            c->dma_unknown = FALSE;
            return TRUE;
        }
        c->cpu_time += CHIPS_BLIT_STEP;
        waited += CHIPS_BLIT_STEP;
    }
}

static ULONG chips_get(struct M68KEmuContext *ctx, ULONG addr, ULONG size)
{
    struct M68KChips *c = ctx->chips;
    const BOOL read_dmacon = addr == M68KEMU_CUSTOM_BASE + CHIPS_DMACONR && size == 2;
    ULONG value = 0;

    if (!chips_blit_first(ctx, read_dmacon))
        return 0;
    if (read_dmacon)
        return c->dmacon;
    chips_taken(ctx, c->ops->read(c->chips, c->cpu_time, addr, size, &value, &c->state));
    return c->failed ? 0 : value;
}

static void chips_put(struct M68KEmuContext *ctx, ULONG addr, ULONG size, ULONG value)
{
    struct M68KChips *c = ctx->chips;

    if (!chips_blit_first(ctx, FALSE))
        return;
    chips_taken(ctx, c->ops->write(c->chips, c->cpu_time, addr, size, value, &c->state));
    /* DMACON repeats every 512 bytes. A word written to it is applied
       here; a byte, or a long word that covers it, is left to the library
       and read back. */
    if (!c->failed && addr >= M68KEMU_CUSTOM_BASE)
    {
        ULONG reg = addr & 0x1FF;

        if (size == 2 && reg == CHIPS_DMACON)
        {
            if (value & 0x8000)
                c->dmacon |= value & 0x07FF;
            else
                c->dmacon &= ~value;
        }
        else if (reg < CHIPS_DMACON + 2 && reg + size > CHIPS_DMACON)
            c->dma_unknown = TRUE;
    }
}

static BOOL chips_read8(struct M68KEmuContext *ctx, ULONG addr, ULONG pc, UBYTE *value)
{
    *value = (UBYTE)chips_get(ctx, addr, 1);
    return TRUE;
}

static BOOL chips_write8(struct M68KEmuContext *ctx, ULONG addr, UBYTE value, ULONG pc)
{
    chips_put(ctx, addr, 1, value);
    return TRUE;
}

static UWORD chips_read16(struct M68KEmuContext *ctx, UWORD reg)
{
    return (UWORD)chips_get(ctx, M68KEMU_CUSTOM_BASE + reg, 2);
}

static void chips_write16(struct M68KEmuContext *ctx, UWORD reg, UWORD value)
{
    chips_put(ctx, M68KEMU_CUSTOM_BASE + reg, 2, value);
}

/* Exec's own writes: a request it has served, a source it turns on or off. */
static void chips_ack(struct M68KEmuContext *ctx, UWORD bits)
{
    chips_write16(ctx, CHIPS_INTREQ, bits & 0x7FFF);
}

static void chips_enable(struct M68KEmuContext *ctx, UWORD bits, BOOL on)
{
    chips_write16(ctx, CHIPS_INTENA, (bits & 0x7FFF) | (on ? 0x8000 : 0));
}

/* The display of a running machine, which a program that takes the
   machine without a word to the system counts on: the copper on a list of
   the system's until the program gives its own, in COP1LC or only in
   COP2LC, and the DMA of the bitplanes, the copper and the sprites on. The
   lists are Chip memory of the program's, as those of graphics.library
   are. Without them the copper stays off, and so does what it would have
   read from address 0. */
static BOOL chips_idle_display(struct M68KEmuContext *ctx)
{
    /* Keep the system lists above the low addresses some programs write directly. */
    ULONG sprite = M68KEmu_HeapAlloc(ctx, CHIPS_IDLE_SIZE, MEMF_CHIP | MEMF_REVERSE);
    ULONG list = sprite + CHIPS_IDLE_SPRITE, second = list + CHIPS_IDLE_FIRST, at = list;
    unsigned i;

    for (i = 0; i < sizeof(chips_idle_registers) / sizeof(chips_idle_registers[0]); i++)
        chips_write16(ctx, chips_idle_registers[i][0], chips_idle_registers[i][1]);
    if (!sprite)
        return FALSE;
    m68k_write32(ctx, sprite, 0);
    m68k_write32(ctx, sprite + 4, 0);
    for (i = 0; i < 8; i++, at += 8)
    {
        m68k_write16(ctx, at, CHIPS_SPR0PT + i * 4);
        m68k_write16(ctx, at + 2, sprite >> 16);
        m68k_write16(ctx, at + 4, CHIPS_SPR0PT + i * 4 + 2);
        m68k_write16(ctx, at + 6, sprite & 0xFFFF);
    }
    m68k_write16(ctx, at, CHIPS_COPJMP2);
    m68k_write16(ctx, at + 2, 0);
    m68k_write32(ctx, at + 4, 0xFFFFFFFE);
    m68k_write32(ctx, second, 0xFFFFFFFE);
    chips_write16(ctx, CHIPS_COP1LC, list >> 16);
    chips_write16(ctx, CHIPS_COP1LC + 2, list & 0xFFFF);
    chips_write16(ctx, CHIPS_COP2LC, second >> 16);
    chips_write16(ctx, CHIPS_COP2LC + 2, second & 0xFFFF);
    ctx->chips->cop_first = list;
    ctx->chips->cop_second = second;
    return TRUE;
}

/* The two lists are those of the program's GfxBase: copinit, which a
   program puts back in COP1LC when it leaves, and the list of the frame,
   LOFlist and SHFlist, which a program replaces with its own. The base is
   also the data of Exec's blitter vector, which graphics.library owns: a
   program that takes the machine finds GfxBase there without opening it. */
static void chips_gfxbase(struct M68KEmuContext *ctx, ULONG gb)
{
    struct M68KChips *c = ctx->chips;

    if (!c || !gb)
        return;
    m68k_write32(ctx, ctx->m68k_sysbase + M68K_EXECBASE_INTVECTS + INTB_BLIT * M68K_SIZEOF_INTVECTOR, gb);
    if (!c->cop_first)
        return;
    m68k_write32(ctx, gb + M68K_GB_COPINIT, c->cop_first);
    m68k_write32(ctx, gb + M68K_GB_LOFLIST, c->cop_second);
    m68k_write32(ctx, gb + M68K_GB_SHFLIST, c->cop_second);
}

/* LoadView(): the list of the frame is noted where the program and the
   vertical blank below find it, and the system's list jumps to it from the
   next frame on. */
void m68k_chips_frame(struct M68KEmuContext *ctx, ULONG list)
{
    struct M68KChips *c = ctx->chips;
    ULONG gb = M68KEmu_FindLibBase(ctx, "graphics.library");

    if (!c || !c->cop_second || c->failed)
        return;
    if (!list)
        list = c->cop_second;
    if (gb)
    {
        m68k_write32(ctx, gb + M68K_GB_LOFLIST, list);
        m68k_write32(ctx, gb + M68K_GB_SHFLIST, list);
    }
    chips_write16(ctx, CHIPS_COP2LC, list >> 16);
    chips_write16(ctx, CHIPS_COP2LC + 2, list & 0xFFFF);
}

ULONG m68k_chips_frame_list(struct M68KEmuContext *ctx)
{
    ULONG gb = M68KEmu_FindLibBase(ctx, "graphics.library");

    return gb ? m68k_read32(ctx, gb + M68K_GB_LOFLIST) : 0;
}

LONG m68k_chips_beam(struct M68KEmuContext *ctx)
{
    LONG high = chips_read16(ctx, CHIPS_VPOSR) & 7;

    return high << 8 | chips_read16(ctx, CHIPS_VHPOSR) >> 8;
}

/* What a task slept counts at once, before the chips have gone through it. */
UQUAD m68k_chips_now(struct M68KEmuContext *ctx)
{
    return ctx->chips->cpu_time + ctx->chips->idle;
}

/* A frame has 313 lines, or 312 when it is a short one. The time is a few
   clocks into the line, so that what the chips request at its start is there. */
UQUAD m68k_chips_line_at(struct M68KEmuContext *ctx, LONG line)
{
    const UWORD high = chips_read16(ctx, CHIPS_VPOSR), low = chips_read16(ctx, CHIPS_VHPOSR);
    LONG lines = line - ((high & 7) << 8 | low >> 8);

    if (lines <= 0)
        lines += (high & 0x8000) ? 313 : 312;
    /* A line the chips cannot be at */
    if (lines <= 0)
        lines = 1;
    return ctx->chips->cpu_time + (UQUAD)lines * ctx->chips->line - (low & 0xFF) + 8;
}

ULONG m68k_chips_us(struct M68KEmuContext *ctx, UQUAD clocks)
{
    const struct M68KChips *c = ctx->chips;

    return c->failed || !c->host_hz ? 0 : (ULONG)(clocks * 1000000 / c->clock_hz) + 1;
}

/* What graphics.library's server of the vertical blank does for the
   Copper: the list of the frame goes to COP2LC, where the system's list
   jumps. A program that stores its list in GfxBase->LOFlist and leaves the
   interrupt to the system counts on it, and one that writes COP2LC itself
   with the system's interrupt still running loses its list, there as here. */
static void chips_vblank(struct M68KEmuContext *ctx)
{
    struct M68KChips *c = ctx->chips;
    ULONG gb, list;

    if (!c || !c->cop_second || c->failed)
        return;
    gb = M68KEmu_FindLibBase(ctx, "graphics.library");
    list = gb ? m68k_read32(ctx, gb + M68K_GB_LOFLIST) : 0;
    if (!list)
        list = c->cop_second;
    chips_write16(ctx, CHIPS_COP2LC, list >> 16);
    chips_write16(ctx, CHIPS_COP2LC + 2, list & 0xFFFF);
}

/* What the system has set up before a program starts. Exec: the end of
   Chip RAM in its base, where the chips' memory ends; the master and
   blitter DMA enables, the master interrupt enable with the two CIA lines,
   the vertical blank and the software interrupt, whose chains are never
   empty there, and the power light on, which is also the audio filter.
   Graphics and the disk: the display above, and the disk's DMA. The frames
   are long ones, as those of a display without interlace are there: 313
   lines in PAL, so that a program can wait for line 312. */
static void chips_start(struct M68KEmuContext *ctx)
{
    /* open() did not report DMACON. Sample it before the first write. */
    ctx->chips->dma_unknown = TRUE;
    m68k_write32(ctx, ctx->m68k_sysbase + M68K_EXECBASE_MAXLOCMEM, ctx->chipset_ram);
    chips_write16(ctx, CHIPS_DMACON, chips_idle_display(ctx) ? 0x83F0 : 0x8240);
    chips_write16(ctx, CHIPS_INTENA, 0xE02C);
    chips_put(ctx, 0xBFE201, 1, 0x03);
    chips_put(ctx, 0xBFE001, 1, 0x00);
    chips_write16(ctx, CHIPS_VPOSW, 0x8000);
    /* graphics.library is there before any program, opened or not. */
    chips_gfxbase(ctx, M68KEmu_OpenLibrary(ctx, "graphics.library"));
}

static void chips_close(struct M68KEmuContext *ctx)
{
    struct M68KChips *c = ctx->chips;

    if (!c)
        return;
    m68k_view_close(ctx);
    if (c->chips)
        c->ops->close(c->chips);
    if (c->base)
        CloseLibrary(c->base);
    ctx->chips = NULL;
    ctx->chipset_behind = FALSE;
    FreeVec(c);
}

/* The chips wrote the program's memory: no translation of it may run again. */
static void chips_ram_written(APTR host, ULONG addr, ULONG size)
{
    m68k_engine_invalidate_range((struct M68KEmuContext *)host, addr, size);
}

static const struct M68KChipsetBus chips_bus =
{
    .name = "library",
    .start = chips_start,
    .read8 = chips_read8,
    .write8 = chips_write8,
    .read16 = chips_read16,
    .write16 = chips_write16,
    .clock = chips_reach,
    .close = chips_close,
    .ack = chips_ack,
    .enable = chips_enable,
    .cycles = chips_cycles,
    .idle = chips_idle,
    .sleep_us = chips_sleep_us,
    .gfxbase = chips_gfxbase,
    .vblank = chips_vblank,
    .parked = FALSE
};

/* Open the library and its chips: NULL, or why the program cannot have them */
static const char *chips_open(struct M68KEmuContext *ctx, struct M68KChips *c)
{
    struct M68KHeapRegion *ram = &ctx->rgn[RGN_CHIP];
    struct M68KChipsOpened opened = { NULL, 0, 0 };
    LONG status;

    c->base = OpenLibrary((CONST_STRPTR)M68KCHIPS_LIBRARY, 0);
    if (!c->base)
        return M68KCHIPS_LIBRARY " is not there";
    c->ops = m68k_chips_table(c->base);
    if (!c->ops)
        return M68KCHIPS_LIBRARY " has no chips for interface 1";
    if (c->ops->size_of < sizeof(*c->ops) || c->ops->interface != M68KCHIPS_INTERFACE ||
        !c->ops->open || !c->ops->close || !c->ops->advance || !c->ops->read || !c->ops->write)
        return "the library's table is not one of interface 1";
    /* The program's memory must still be as its context was made: nothing
       allocated, so that Chip RAM can end where the chips' window does. */
    if (ram->free != ctx->heap_start || ram->avail != ram->end - ram->start)
        return "the program's memory is already in use";

    c->host.size_of = sizeof(c->host);
    c->host.host = ctx;
    c->host.ram = ctx->mem;
    c->host.ram_size = ram->end;
    c->host.ram_written = chips_ram_written;
    status = c->ops->open(&c->host, (CONST_STRPTR)c->name, &opened, &c->state);
    if (status != M68KCHIPS_OK)
        return chips_error(status);
    c->chips = opened.chips;
    if (!c->chips || !opened.clock_hz || c->state.time ||
        opened.ram_size < CHIPS_RAM_MIN || opened.ram_size > ram->end)
        return "the chips' answer is not one of interface 1";

    ram->end = opened.ram_size;
    ram->avail = ram->end - ram->start;
    m68k_write32(ctx, ram->free + FB_SIZE, ram->avail);
    ctx->chipset_ram = opened.ram_size;
    c->clock_hz = opened.clock_hz;
    c->line = opened.clock_hz / CHIPS_LINES_PER_SECOND;
    if (!c->line)
        c->line = 1;
    m68k_chips_host_clock(ctx, &c->host_hz);
    return NULL;
}

/* The program owns all of low memory: m68kemu's own 68k code is in the ROM
   area for it. None of it is written yet, and the creation of the context
   has put the address of one stub in two places. */
static void chips_stubs(struct M68KEmuContext *ctx)
{
    const ULONG low = M68KEMU_FAULT_STUB;
    ULONG at[2] = { ctx->m68k_sysbase + M68K_EXECBASE_TASKTRAPCODE, ctx->m68k_proc + M68K_TC_TRAPCODE };
    int i;

    ctx->stubs_in_rom = TRUE;
    for (i = 0; i < 2; i++)
        if (at[i] >= 0x400 && m68k_read32(ctx, at[i]) == low)
            m68k_write32(ctx, at[i], M68KEMU_FAULT_STUB);
}

LONG m68k_chips_select(struct M68KEmuContext *ctx, const char *name)
{
    struct M68KChips *c = AllocVec(sizeof(*c), MEMF_CLEAR);
    const char *why = "there is no memory for them";

    if (c)
    {
        strncpy(c->name, name, sizeof(c->name) - 1);
        ctx->chips = c;
        why = chips_open(ctx, c);
        if (!why)
        {
            ctx->chipset_bus = &chips_bus;
            chips_stubs(ctx);
            chips_taken(ctx, M68KCHIPS_OK);
            return 0;
        }
        chips_close(ctx);
    }
    m68k_log(ctx, "M68KEMU_CHIPSET is \"%s\" and %s; the program is not run", name, why);
    return -1;
}
