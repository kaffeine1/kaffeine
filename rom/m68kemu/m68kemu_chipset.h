/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    m68kemu.library - internal custom chip and CIA bus
*/
#ifndef M68KEMU_CHIPSET_H
#define M68KEMU_CHIPSET_H

#include <exec/types.h>
#include <hardware/intbits.h>

struct M68KEmuContext;
struct M68KChipsetTrace;
struct M68KPaula;
struct IORequest;
struct Task;

#define M68KEMU_CIA_BASE    0xBFD000    /* CIA-B page, CIA-A page */
#define M68KEMU_CIA_END     0xBFF000
#define M68KEMU_CUSTOM_BASE 0xDFF000
#define M68KEMU_CUSTOM_END  0xE00000

/* The library's own 68k code and cells, M68KEMU_STUBS_SIZE bytes: among the
   exception vectors, where a program that leaves the machine to the system
   never looks, or in the ROM area for a program that owns all of low memory
   (ctx->stubs_in_rom, set before the program is loaded and never changed).
   Every name below needs the context in scope as ctx. */
#define M68KEMU_LOW_STUBS    0x100
#define M68KEMU_ROM_STUBS    0xF81000
#define M68KEMU_STUBS_SIZE   0xC0
#define M68KEMU_STUBS        ((ULONG)((ctx)->stubs_in_rom ? M68KEMU_ROM_STUBS : M68KEMU_LOW_STUBS))
#define M68KEMU_RTE_ADDR     (M68KEMU_STUBS + 0x00)
#define M68KEMU_IRQ_STUB     (M68KEMU_STUBS + 0x40)  /* save registers and enter the dispatcher */
#define M68KEMU_IRQ_FIRST    (M68KEMU_STUBS + 0x44)
#define M68KEMU_IRQ_CALL     (M68KEMU_STUBS + 0x46)  /* jsr (a5) */
#define M68KEMU_IRQ_RETURN   (M68KEMU_STUBS + 0x48)
#define M68KEMU_IRQ_EXIT     (M68KEMU_STUBS + 0x4A)  /* restore registers and rte */
#define M68KEMU_IRQ_LEVELS   6

struct M68KIntServer;

struct M68KIntVector
{
    ULONG owner, code, data;
    struct M68KIntServer *servers;
};

/* A higher IPL can preempt this dispatch between guest instructions. */
struct M68KIrqDispatch
{
    struct M68KIntServer *next;
    struct Task *owner;
    UWORD mask, pending, shared;
    BYTE cia;
    UBYTE cia_pending;
};

struct M68KSoftOwner
{
    struct M68KSoftOwner *next;
    struct Task *task;
};

struct M68KIrqCall
{
    ULONG code, data;
    UWORD mask;
};

struct M68KCiaTimer
{
    UWORD latch, counter;
    UBYTE control;
};

struct M68KCiaVector
{
    ULONG owner, code, data;
};

struct M68KCia
{
    struct M68KCiaTimer timer[2];
    struct M68KCiaVector vector[5];
    UBYTE pra, prb, ddra, ddrb;
    UBYTE icr_enable, icr_pending, icr_running;
    BOOL icr_irq;
    ULONG tod, tod_latch, tod_phase;
    BOOL tod_latched, tod_stopped;
};

struct M68KBlitWaiter;

struct M68KBlitNode
{
    struct M68KBlitNode *next;
    ULONG guest, graphics;
};

struct M68KBlitQueue
{
    struct M68KBlitNode *head, *tail;
};

struct M68KBlitter
{
    ULONG ptr[4];
    WORD mod[4];
    UWORD data[4], b_hold;
    UWORD con0, con1, first_mask, last_mask;
    UWORD height, width;
    BOOL busy, zero;

    struct Task *owner;
    struct M68KBlitWaiter *wait_head, *wait_tail;
    struct M68KBlitQueue queue[2];
    BOOL draining;
};

struct M68KChipset
{
    /* CIA-A ($BFE001, odd bytes) and CIA-B ($BFD000, even bytes). */
    struct M68KCia cia[2];
    ULONG   cia_last_e, cia_phase;
    UWORD   cia_requests;       /* Paula requests latched by the CIA lines */
    ULONG   cia_count;
    struct M68KPaula *paula;    /* the audio registers, forwarded to audio.device */
    struct M68KIntVector vectors[INTB_INTEN + 1];
    struct M68KIrqDispatch irq[M68KEMU_IRQ_LEVELS + 1];
    struct M68KSoftOwner *soft_owners; /* tasks running a device reply interrupt */
    UBYTE irq_active;           /* one bit per IPL in service */
    UWORD irq_retry;            /* INTREQ bits a sole vector left set */
    UWORD paula_hold;           /* selected voices and new passes published during level 4 */
    ULONG   vbl_count;
    APTR    vbl_timerport;
    APTR    vbl_timerio;
    UQUAD   vbl_last;           /* first E tick on or after the last boundary */
    ULONG   vbl_phase;          /* excess at that tick in 1/50 of an E tick */
    ULONG   vbl_efreq;

    UWORD   dmacon, intena, intreq, adkcon;
    UWORD   intena_os;          /* startup enables visible only in INTENAR */
    BOOL    disable_open;       /* the program turned INTENA's master bit on inside its Disable() */
    struct M68KBlitter blitter;

    /* Custom chip beam position counter (PAL: 313 lines × 227 clocks) */
    UWORD   beam_v;     /* vertical position 0-312 */
    UBYTE   beam_h;     /* horizontal position 0-226 */
    UBYTE   beam_lof;   /* long frame flag (toggled each frame) */

    ULONG cia_trace;           /* shared with the Image trace limit */
    UBYTE regtrace_read;
    struct M68KChipsetTrace *regtrace; /* allocated only when tracing */
};

/* The custom chips and CIAs of one program, chosen by M68KEMU_CHIPSET before
   the program is loaded and kept for its life: m68kemu's own set, which
   forwards to the native devices and runs on the host's clock, or the
   chips of a library (m68kemu_chips.c). Interrupt delivery is no part of
   a set: the dispatcher reads INTENA and INTREQ of struct M68KChipset,
   whoever keeps them, and tells the set what Exec does to them. */
struct M68KChipsetBus
{
    const char *name;
    /* The registers of a running machine, before the program's first instruction. */
    void  (*start)(struct M68KEmuContext *ctx);
    /* As m68k_chipset_read8() and the three after it. */
    BOOL  (*read8)(struct M68KEmuContext *ctx, ULONG addr, ULONG pc, UBYTE *value);
    BOOL  (*write8)(struct M68KEmuContext *ctx, ULONG addr, UBYTE value, ULONG pc);
    UWORD (*read16)(struct M68KEmuContext *ctx, UWORD reg);
    void  (*write16)(struct M68KEmuContext *ctx, UWORD reg, UWORD value);
    /* Bring the chips to the present and latch their interrupt requests. */
    void  (*clock)(struct M68KEmuContext *ctx);
    /* What the set holds for the program, before its memory goes. May be NULL. */
    void  (*close)(struct M68KEmuContext *ctx);
    /* Exec's side of the two registers: requests it has served, and
       sources it turns on or off for a server or a vector. */
    void  (*ack)(struct M68KEmuContext *ctx, UWORD bits);
    void  (*enable)(struct M68KEmuContext *ctx, UWORD bits, BOOL on);
    /* CPU cycles the program has run, for a set that keeps the program's
       time. NULL for a set on the host's clock. */
    void  (*cycles)(struct M68KEmuContext *ctx, UQUAD cycles);
    /* For a set that keeps the program's time, the time the program slept
       in native calls. idle() lets it pass for the chips as far as the
       first new request among the armed sources: TRUE when it stopped at
       one, FALSE when none of that time is left. sleep_us() is how long a
       wait may sleep before the chips are to be looked at, 0xFFFFFFFF for
       no limit. Both NULL for a set on the host's clock. */
    BOOL  (*idle)(struct M68KEmuContext *ctx, UWORD armed);
    ULONG (*sleep_us)(struct M68KEmuContext *ctx, UWORD armed);
    /* graphics.library's part, for a set that is the program's display:
       the system's Copper lists in the program's GfxBase at gb, when it
       opens the library, and what the library's server does at each
       vertical blank the system serves. Both NULL for a set that shows
       the program's screens. */
    void  (*gfxbase)(struct M68KEmuContext *ctx, ULONG gb);
    void  (*vblank)(struct M68KEmuContext *ctx);
    /* It runs on the host's clock: a waiting program is served from the
       native sources of m68kemu_chipset.c. */
    BOOL  parked;
};

/* TRUE when task is servicing a reply interrupt or a chipset IRQ level (or an unowned
   synthetic level bit is set). Distinct from global chip->irq_active, which
   also keeps other tasks from entering an in-service or lower level while
   its owner waits on the GIL. */
static inline BOOL m68k_chipset_irq_active_for(const struct M68KChipset *chip, const struct Task *task)
{
    UBYTE active = chip->irq_active;

    for (const struct M68KSoftOwner *s = chip->soft_owners; s; s = s->next)
        if (s->task == task)
            return TRUE;
    if (!active)
        return FALSE;
    for (unsigned level = 1; level <= M68KEMU_IRQ_LEVELS; level++)
        if ((active & (1U << level)) && (!chip->irq[level].owner || chip->irq[level].owner == task))
            return TRUE;
    return FALSE;
}

/* The byte callbacks skip the device decoder for ordinary memory. */
static inline BOOL m68k_chipset_mapped(ULONG addr)
{
    return (addr >= M68KEMU_CIA_BASE && addr < M68KEMU_CIA_END) ||
           (addr >= M68KEMU_CUSTOM_BASE && addr < M68KEMU_CUSTOM_END);
}

#ifdef __cplusplus
extern "C" {
#endif

extern const struct M68KChipsetBus m68k_chipset_internal;
/* M68KEMU_CHIPSET, in m68kemu_run.c; -1: the program is not run */
LONG  m68k_chipset_select(struct M68KEmuContext *ctx);
/* m68kemu_chips.c: the chips a library has under a name, for this program;
   -1 when it is not to run. The second is the library's table, or NULL. */
struct M68KChipsOps;
LONG  m68k_chips_select(struct M68KEmuContext *ctx, const char *name);
const struct M68KChipsOps *m68k_chips_table(struct Library *base);
/* The program's lock is let go by the task that held it, and taken again:
   between the two no task of the program runs, and that time is the
   host's. Called with the lock held, for a program with a library's chips. */
void  m68k_chips_asleep(struct M68KEmuContext *ctx);
void  m68k_chips_awake(struct M68KEmuContext *ctx);
/* The host's clock, and in hz how many of its ticks are a second: none
   when there is no such clock. The first is for the library's chips, the
   second is where m68kemu_chipset.c reads it. */
UQUAD m68k_chips_host_clock(struct M68KEmuContext *ctx, ULONG *hz);
UQUAD m68k_chipset_eclock(struct M68KEmuContext *ctx, ULONG *hz);

/* Read DOS settings before queueing a Workbench startup message. */
void  m68k_chipset_settings(struct M68KEmuContext *ctx);
void  m68k_chipset_start(struct M68KEmuContext *ctx);
/* Byte accesses decode CIA and custom chip addresses. Word accesses are
   custom chip only and take the word-aligned offset in the custom page. */
BOOL  m68k_chipset_read8(struct M68KEmuContext *ctx, ULONG addr, ULONG pc, UBYTE *value);
BOOL  m68k_chipset_write8(struct M68KEmuContext *ctx, ULONG addr, UBYTE value, ULONG pc);
UWORD m68k_chipset_read16(struct M68KEmuContext *ctx, UWORD reg);
void  m68k_chipset_write16(struct M68KEmuContext *ctx, UWORD reg, UWORD value);
UBYTE m68k_chipset_poll_irq(struct M68KEmuContext *ctx, BOOL poll_clock, UWORD sr);
ULONG m68k_chipset_irq_vector(struct M68KEmuContext *ctx, int vector, ULONG addr);
ULONG m68k_chipset_irq_chain(struct M68KEmuContext *ctx, unsigned level);

ULONG m68k_chipset_set_int_vector(struct M68KEmuContext *ctx, ULONG source, ULONG interrupt);
void  m68k_chipset_add_int_server(struct M68KEmuContext *ctx, ULONG source, ULONG interrupt);
void  m68k_chipset_rem_int_server(struct M68KEmuContext *ctx, ULONG source, ULONG interrupt);
void  m68k_chipset_irq_start(struct M68KEmuContext *ctx, unsigned level);
BOOL  m68k_chipset_irq_next(struct M68KEmuContext *ctx, unsigned level, ULONG result,
                           struct M68KIrqCall *call);
unsigned m68k_chipset_irq_task_levels(const struct M68KChipset *chip, const struct Task *task);
void  m68k_chipset_irq_task_drop_levels(struct M68KEmuContext *ctx, struct Task *task, unsigned levels);
void  m68k_chipset_irq_task_drop(struct M68KEmuContext *ctx, struct Task *task);
void  m68k_chipset_close(struct M68KEmuContext *ctx);
void  m68k_blitter_free_nodes(struct M68KBlitNode *node);
void  m68k_blitter_task_drop(struct M68KEmuContext *ctx, struct Task *task);
void  m68k_blitter_resume(struct M68KEmuContext *ctx, void *cpu);
BOOL  m68k_vbl_due(struct M68KEmuContext *ctx);
void  m68k_vbl_close(struct M68KEmuContext *ctx);
ULONG m68k_eclock_now(struct M68KEmuContext *ctx, ULONG *freq);
UWORD m68k_audio_period(UWORD period);
ULONG m68k_cia_vector(struct M68KEmuContext *ctx, int chip, ULONG bit, ULONG server, BOOL add);
UBYTE m68k_cia_able(struct M68KEmuContext *ctx, int chip, ULONG mask);
UBYTE m68k_cia_set(struct M68KEmuContext *ctx, int chip, ULONG mask);
BOOL  m68k_chipset_wait_armed(struct M68KEmuContext *ctx, void *cpu);
BOOL  m68k_chipset_peer_out(const struct M68KEmuContext *ctx);
BOOL  m68k_chipset_wait_source(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl);
ULONG m68k_chipset_wait_us(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl);
/* A service pass offers a request its vector left set once. The first call
   of a pass allows the retry, the next calls take only other requests. */
unsigned m68k_chipset_wait_irq(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl);
unsigned m68k_chipset_wait_irq_next(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl);

void  m68k_paula_attach(struct M68KEmuContext *ctx, const struct IORequest *io);
void  m68k_paula_granted(struct M68KEmuContext *ctx, const struct IORequest *io);
void  m68k_paula_detach(struct M68KEmuContext *ctx, const struct IORequest *io,
                        const struct IORequest *heir);
BOOL  m68k_paula_wait_free(struct M68KEmuContext *ctx, const struct IORequest *io);
void  m68k_paula_release(struct M68KEmuContext *ctx, const struct IORequest *io);
unsigned m68k_paula_key_slot(const struct M68KEmuContext *ctx, UWORD key);
BOOL  m68k_paula_reserve(struct M68KEmuContext *ctx, unsigned slot);
BOOL  m68k_paula_retire(struct M68KEmuContext *ctx, unsigned slot, const struct Task *task);
BOOL  m68k_paula_holder(struct M68KEmuContext *ctx, const struct IORequest *io);
void  m68k_paula_free(struct M68KEmuContext *ctx);

#ifdef __cplusplus
}
#endif

#endif
