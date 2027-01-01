/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    m68kemu.library - custom chip and CIA register handling
*/
#include <aros/debug.h>
#include <exec/errors.h>
#include <exec/memory.h>
#include <devices/audio.h>
#include <devices/timer.h>
#include <hardware/cia.h>
#include <hardware/intbits.h>
#include <proto/alib.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/timer.h>
#if defined(__AROSEXEC_SMP__)
#include <proto/kernel.h>
#endif
#include <string.h>

#include "m68kemu_intern.h"
#include "m68kemu_offsets.h"

#define CUSTOM_DMACON    0x096
#define CUSTOM_INTREQ    0x09C
#define CUSTOM_ADKCON    0x09E
#define ADK_CONTROL_BITS 0x7FFF
#define DMA_CONTROL_BITS 0x07FF
#define DMA_MASTER      0x0200
#define DMA_BLITTER     0x0040
#define DMA_BBUSY       0x4000
#define DMA_BZERO       0x2000
#define DMA_AUDIO       0x000F
#define BLTCON0         0x040
#define BLTCON1         0x042
#define BLTAFWM         0x044
#define BLTALWM         0x046
#define BLTCPTH         0x048
#define BLTDPTH         0x054
#define BLTSIZE         0x058
#define BLTCON0L        0x05A
#define BLTSIZV         0x05C
#define BLTSIZH         0x05E
#define BLTCMOD         0x060
#define BLTDMOD         0x066
#define BLTCDAT         0x070
#define BLTADAT         0x074
#define BLT_LINE        0x0001
#define BLT_DESC        0x0002
#define BLT_FCI         0x0004
#define BLT_IFE         0x0008
#define BLT_EFE         0x0010
#define BLT_SINGLE      0x0002
#define BLT_AUL         0x0004
#define BLT_SUL         0x0008
#define BLT_SUD         0x0010
#define BLT_SIGN        0x0040
#define PAULA_AUD0      0x0A0
#define PAULA_IRQ_LEVEL 4
#define PAULA_WAIT_US   1000
#define VBL_HZ          50
#define INT_CONTROL_BITS 0x7FFF
#define PAULA_CLOCK     (5 * CIA_ECLOCK)
#define CIA_ICR_SOURCES 0x1F
#define CIA_ICR_IRQ     0x80
#define CIA_CR_LOAD     0x10
#define CIA_CRA_INPUT   0x20
#define CIA_CRB_INPUT   0x60
#define CIA_CRB_TA      0x40
#define CIA_TOD_MASK    0xFFFFFF

#define TRACE_CIA_REGS     16
#define TRACE_CUSTOM_SIZE 0x200
#define TRACE_CUSTOM_SLOT (2 * TRACE_CIA_REGS)
#define TRACE_REGS        (TRACE_CUSTOM_SLOT + TRACE_CUSTOM_SIZE / 2)

/* In address order: CIA-B, CIA-A, then the custom register bank. */
struct M68KChipsetAccess
{
    ULONG reads, writes;
};

struct M68KChipsetTrace
{
    struct M68KChipsetAccess reg[TRACE_REGS];
};

static void chipset_trace_access(struct M68KChipsetTrace *trace, unsigned slot, BOOL write)
{
    ULONG *count = write ? &trace->reg[slot].writes : &trace->reg[slot].reads;

    if (*count != (ULONG)-1)
        (*count)++;
}

static void chipset_trace_custom(struct M68KChipsetTrace *trace, UWORD reg, BOOL write)
{
    if (reg < TRACE_CUSTOM_SIZE)
        chipset_trace_access(trace, TRACE_CUSTOM_SLOT + reg / 2, write);
}

static unsigned long long chipset_trace_total(const struct M68KChipsetTrace *trace, unsigned slot)
{
    return (unsigned long long)trace->reg[slot].reads + trace->reg[slot].writes;
}

static inline unsigned long chipset_trace_address(unsigned slot)
{
    if (slot < TRACE_CIA_REGS)
        return 0xBFD000 + slot * 0x100;
    if (slot < TRACE_CUSTOM_SLOT)
        return 0xBFE001 + (slot - TRACE_CIA_REGS) * 0x100;
    return CUSTOM_BASE + (slot - TRACE_CUSTOM_SLOT) * 2;
}

static void chipset_trace_report(struct M68KEmuContext *ctx)
{
    struct M68KChipsetTrace *trace = ctx->chipset.regtrace;
    UWORD order[TRACE_REGS];
    unsigned used = 0;

    if (!trace)
        return;

    /* Sort nonzero rows by activity, keeping address order for ties. */
    for (unsigned slot = 0; slot < TRACE_REGS; slot++)
    {
        unsigned long long total = chipset_trace_total(trace, slot);
        unsigned at = used;

        if (!total)
            continue;
        while (at && total > chipset_trace_total(trace, order[at - 1]))
        {
            order[at] = order[at - 1];
            --at;
        }
        order[at] = slot;
        ++used;
    }

    bug("[m68kemu] chipset trace %s registers=%u\n",
        ctx->program_name[0] ? ctx->program_name : "68k program", used);
    for (unsigned i = 0; i < used; i++)
    {
        unsigned long addr = chipset_trace_address(order[i]);

        (void)addr;
        bug("[m68kemu] chipset %06lX r=%lu w=%lu\n", addr,
            (unsigned long)trace->reg[order[i]].reads, (unsigned long)trace->reg[order[i]].writes);
    }

    ctx->chipset.regtrace = NULL;
    FreeVec(trace);
}

static const UWORD cia_irq_bit[] = { INTF_PORTS, INTF_EXTER };
enum { BLIT_A, BLIT_B, BLIT_C, BLIT_D };
static const UBYTE blit_reg_channel[] = { BLIT_C, BLIT_B, BLIT_A, BLIT_D };
static const UWORD irq_level_mask[] = {
    0,
    INTF_TBE | INTF_DSKBLK | INTF_SOFTINT,
    INTF_PORTS,
    INTF_COPER | INTF_VERTB | INTF_BLIT,
    INTF_AUD0 | INTF_AUD1 | INTF_AUD2 | INTF_AUD3,
    INTF_RBF | INTF_DSKSYNC,
    INTF_EXTER | INTF_INTEN
};

#define CIA_SERVER_PRIORITY 120
#define IRQ_SERVER_SOURCES (INTF_PORTS | INTF_COPER | INTF_VERTB | INTF_EXTER)

/* struct Interrupt with the 68k Node layout and 32-bit addresses. */
#define IRQ_NODE_PRI  9
#define IRQ_IS_DATA  14
#define IRQ_IS_CODE  18
#define IRQ_IS_SIZE  22

struct M68KIntServer
{
    struct M68KIntServer *next;
    ULONG owner;
    BYTE priority;
};

static UBYTE custom_irq_level(UWORD pending)
{
    for (int level = M68KEMU_IRQ_LEVELS; level > 0; level--)
        if (pending & irq_level_mask[level])
            return level;
    return 0;
}

static UWORD custom_setclr(UWORD old, UWORD value, UWORD mask)
{
    UWORD bits = value & mask;
    return (value & INTF_SETCLR) ? old | bits : old & ~bits;
}

void m68k_chipset_settings(struct M68KEmuContext *ctx)
{
    char trace[4] = {0};
    LONG error, length;

    if (ctx->chipset.regtrace_read)
        return;
    ctx->chipset.regtrace_read = TRUE;

    error = IoErr();
    length = GetVar((CONST_STRPTR)"M68KEMU_TRACE_CHIPSET", (STRPTR)trace, sizeof(trace), 0);
    SetIoErr(error);
    if (length == 1 && trace[0] == '1')
    {
        ctx->chipset.regtrace = AllocVec(sizeof(*ctx->chipset.regtrace), MEMF_CLEAR);
        if (!ctx->chipset.regtrace)
            bug("[m68kemu] could not allocate chipset trace\n");
    }
}

/* Enables a running Amiga shows in INTENAR for its own handlers. */
#define INTENA_OS_START (INTF_VERTB | INTF_SOFTINT)

void m68k_chipset_start(struct M68KEmuContext *ctx)
{
    m68k_chipset_settings(ctx);

    /* A running PAL A1200. Only the master and blitter affect DMA here. */
    ctx->chipset.dmacon = 0x03F0;
    ctx->chipset.adkcon = 0x1100;
    ctx->chipset.intena = INTF_INTEN | INTF_PORTS | INTF_EXTER;
    /* No OS handlers to interrupt. AddIntServer or an INTENA write takes
       over the selected bit without changing the other one's readback. */
    ctx->chipset.intena_os = INTENA_OS_START;
    for (int c = 0; c < 2; c++)
        for (int k = 0; k < 2; k++)
            ctx->chipset.cia[c].timer[k].counter = ctx->chipset.cia[c].timer[k].latch = 0xFFFF;
}

static BOOL irq_interrupt_valid(struct M68KEmuContext *ctx, ULONG interrupt)
{
    return !(interrupt & 1) && m68k_in_mem(ctx, interrupt, IRQ_IS_SIZE);
}

static BOOL irq_code_valid(struct M68KEmuContext *ctx, ULONG code)
{
    return !(code & 1) && m68k_in_mem(ctx, code, 2) && !m68k_chipset_mapped(code);
}

ULONG m68k_chipset_set_int_vector(struct M68KEmuContext *ctx, ULONG source, ULONG interrupt)
{
    struct M68KIntVector *vector;
    ULONG old, code = 0, data = 0;

    if (source > INTB_INTEN)
        return 0;
    vector = &ctx->chipset.vectors[source];
    old = vector->owner;
    if (interrupt)
    {
        if (!irq_interrupt_valid(ctx, interrupt))
            return old;
        code = m68k_read32(ctx, interrupt + IRQ_IS_CODE);
        data = m68k_read32(ctx, interrupt + IRQ_IS_DATA);
        if (!irq_code_valid(ctx, code))
            return old;
    }
    vector->owner = interrupt;
    vector->code = code;
    vector->data = data;
    if (interrupt && old != interrupt)
        m68k_chipset_wake_waiters(ctx);
    return old;
}

void m68k_chipset_add_int_server(struct M68KEmuContext *ctx, ULONG source, ULONG interrupt)
{
    struct M68KIntServer **at, *server;
    BYTE priority;

    if (source >= INTB_INTEN || !irq_interrupt_valid(ctx, interrupt) ||
        !irq_code_valid(ctx, m68k_read32(ctx, interrupt + IRQ_IS_CODE)))
        return;

    at = &ctx->chipset.vectors[source].servers;
    for (server = *at; server; server = server->next)
        if (server->owner == interrupt)
            return;

    priority = (BYTE)ctx->mem[interrupt + IRQ_NODE_PRI];
    while (*at && (*at)->priority >= priority)
        at = &(*at)->next;
    server = AllocVec(sizeof(*server), MEMF_ANY);
    if (!server)
        return;
    server->owner = interrupt;
    server->priority = priority;
    server->next = *at;
    *at = server;
    ctx->chipset.intena_os &= ~(1U << source);
    m68k_chipset_bus(ctx)->enable(ctx, 1U << source, TRUE);
    m68k_chipset_wake_waiters(ctx);
}

void m68k_chipset_rem_int_server(struct M68KEmuContext *ctx, ULONG source, ULONG interrupt)
{
    struct M68KChipset *chip = &ctx->chipset;
    struct M68KIntVector *vector;
    struct M68KIntServer **at, *server;
    struct M68KIrqDispatch *irq;
    UWORD bit;

    if (source >= INTB_INTEN)
        return;
    vector = &chip->vectors[source];
    at = &vector->servers;
    while (*at && (*at)->owner != interrupt)
        at = &(*at)->next;
    if (!(server = *at))
        return;

    bit = 1U << source;
    irq = &chip->irq[custom_irq_level(bit)];
    if (irq->next == server)
        irq->next = server->next;
    *at = server->next;
    FreeVec(server);
    if (!vector->servers && !vector->owner && !(bit & (INTF_PORTS | INTF_EXTER)))
    {
        /* The system's own servers keep such a chain enabled on an Amiga.
           An enable the program left set reads back, no longer live. */
        chip->intena_os |= chip->intena & bit & INTENA_OS_START;
        m68k_chipset_bus(ctx)->enable(ctx, bit, FALSE);
    }
}

/* ── Vertical blank clock ────────────────────────────────────────────
   Running and parked CPUs use the same 50 Hz grid from timer.device. */

static UQUAD vbl_now(const struct M68KChipset *chip, ULONG *freq)
{
    struct EClockVal ev;
    struct Device *TimerBase = ((struct timerequest *)chip->vbl_timerio)->tr_node.io_Device;
    (void)TimerBase;     /* used by the ReadEClock() macro */
    ULONG f = ReadEClock(&ev);

    if (freq) *freq = f;
    return ((UQUAD)ev.ev_hi << 32) | ev.ev_lo;
}

static UQUAD vbl_clock(struct M68KChipset *chip)
{
    if (chip->vbl_timerio)
        return vbl_now(chip, NULL);

    /* only ReadEClock() is used, so the port needs no signal: it would
       belong to the task that made it, and another may free the context */
    struct MsgPort *port = AllocMem(sizeof(struct MsgPort), MEMF_PUBLIC | MEMF_CLEAR);
    struct timerequest *req = NULL;
    if (port)
    {
        port->mp_Node.ln_Type = NT_MSGPORT;
        port->mp_Flags = PA_IGNORE;
        NEWLIST(&port->mp_MsgList);
        req = (struct timerequest *)CreateIORequest(port, sizeof(struct timerequest));
    }
    if (!req || OpenDevice((CONST_STRPTR)"timer.device", UNIT_ECLOCK,
                           (struct IORequest *)req, 0) != 0)
    {
        bug("[m68kemu] no timer.device for the vertical blank clock\n");
        if (req) DeleteIORequest((struct IORequest *)req);
        if (port) FreeMem(port, sizeof(struct MsgPort));
        return 0;
    }
    chip->vbl_timerport = port;
    chip->vbl_timerio = req;

    ULONG freq;
    UQUAD now = vbl_now(chip, &freq);
    if (!freq)
    {
        bug("[m68kemu] VBL clock: ReadEClock reports frequency 0\n");
        freq = CIA_ECLOCK;
    }
    chip->vbl_efreq = freq;
    chip->vbl_last = now;
    chip->vbl_phase = 0;
    return now;
}

UQUAD m68k_chipset_eclock(struct M68KEmuContext *ctx, ULONG *hz)
{
    struct M68KChipset *chip = &ctx->chipset;
    UQUAD now = vbl_clock(chip);

    *hz = chip->vbl_timerio ? chip->vbl_efreq : 0;
    return now;
}

/* Round the next boundary up to the first observable E tick. */
static ULONG vbl_period(const struct M68KChipset *chip)
{
    return ((UQUAD)chip->vbl_efreq - chip->vbl_phase + VBL_HZ - 1) / VBL_HZ;
}

BOOL m68k_vbl_due(struct M68KEmuContext *ctx)
{
    static ULONG calls;
    struct M68KChipset *chip = &ctx->chipset;
    UQUAD now = vbl_clock(chip);
    if (!chip->vbl_timerio)
        return FALSE;

    UQUAD elapsed = now - chip->vbl_last;
    if ((++calls & 0x3FFF) == 0 && ctx->trace_calls)
    {
        bug("[m68kemu] VBL clock: call %lu last %08lx%08lx phase %lu now %08lx%08lx\n",
            (unsigned long)calls, (unsigned long)(chip->vbl_last >> 32),
            (unsigned long)(ULONG)chip->vbl_last, (unsigned long)chip->vbl_phase,
            (unsigned long)(now >> 32), (unsigned long)(ULONG)now);
    }
    if (elapsed < vbl_period(chip))
        return FALSE;

    /* Skip whole seconds before scaling to avoid overflow even after a long gap.
       One period is exactly vbl_efreq units of 1/VBL_HZ of an E tick. */
    ULONG freq = chip->vbl_efreq;
    ULONG remainder = ((elapsed % freq) * VBL_HZ + chip->vbl_phase) % freq;
    chip->vbl_last = now - remainder / VBL_HZ;
    chip->vbl_phase = remainder % VBL_HZ;
    if (chip->vbl_count < 8 && ctx->trace_calls)
    {
        bug("[m68kemu] VBL clock: due, elapsed 0x%08lx%08lx E ticks (freq %lu)\n",
            (unsigned long)(elapsed >> 32), (unsigned long)(ULONG)elapsed, (unsigned long)freq);
    }
    return TRUE;
}

void m68k_vbl_close(struct M68KEmuContext *ctx)
{
    if (ctx->chipset.vbl_timerio)
    {
        CloseDevice((struct IORequest *)ctx->chipset.vbl_timerio);
        DeleteIORequest((struct IORequest *)ctx->chipset.vbl_timerio);
        ctx->chipset.vbl_timerio = NULL;
    }
    if (ctx->chipset.vbl_timerport)
    {
        FreeMem(ctx->chipset.vbl_timerport, sizeof(struct MsgPort));
        ctx->chipset.vbl_timerport = NULL;
    }
}

void m68k_blitter_free_nodes(struct M68KBlitNode *node)
{
    while (node)
    {
        struct M68KBlitNode *next = node->next;
        FreeVec(node);
        node = next;
    }
}

void m68k_chipset_close(struct M68KEmuContext *ctx)
{
    const struct M68KChipsetBus *bus = m68k_chipset_bus(ctx);

    if (bus->close)
        bus->close(ctx);
    ctx->chipset_bus = NULL;
    chipset_trace_report(ctx);
    for (unsigned queue = 0; queue < 2; queue++)
    {
        struct M68KBlitQueue *q = &ctx->chipset.blitter.queue[queue];
        m68k_blitter_free_nodes(q->head);
        q->head = q->tail = NULL;
    }
    for (unsigned source = 0; source <= INTB_INTEN; source++)
    {
        struct M68KIntServer **head = &ctx->chipset.vectors[source].servers;
        while (*head)
        {
            struct M68KIntServer *server = *head;
            *head = server->next;
            FreeVec(server);
        }
    }
    m68k_vbl_close(ctx);
}

static UQUAD chipset_eclock_now(struct M68KEmuContext *ctx, ULONG *freq)
{
    struct M68KChipset *chip = &ctx->chipset;
    UQUAD now = vbl_clock(chip);

    if (freq)
        *freq = (chip->vbl_timerio) ? chip->vbl_efreq : CIA_ECLOCK;
    return now;
}

/* CIA and short timeouts use only the low word of the shared E clock. */
ULONG m68k_eclock_now(struct M68KEmuContext *ctx, ULONG *freq)
{
    return (ULONG)chipset_eclock_now(ctx, freq);
}

/* CIA /IRQ holds until ICR is read. Paula latches the request separately. */
static void cia_assert_irq(struct M68KChipset *chip, int c)
{
    struct M68KCia *cia = &chip->cia[c];

    if (cia->icr_pending & cia->icr_enable)
        cia->icr_irq = TRUE;
    if (cia->icr_irq)
    {
        chip->cia_requests |= cia_irq_bit[c];
        chip->intreq |= cia_irq_bit[c];
    }
}

static UBYTE cia_setclr(UBYTE old, ULONG value)
{
    UBYTE bits = value & CIA_ICR_SOURCES;
    return (value & CIA_ICR_IRQ) ? old | bits : old & ~bits;
}

/* Return the number of underflows, including a zero latch (one tick). */
static unsigned long long cia_timer_advance(struct M68KCiaTimer *t, unsigned long long ticks)
{
    ULONG period = (ULONG)t->latch + 1;

    if (!(t->control & CIACRAF_START))
        return 0;
    if (ticks <= t->counter)
    {
        t->counter -= ticks;
        return 0;
    }
    ticks -= (ULONG)t->counter + 1;
    t->counter = t->latch;
    if (t->control & CIACRAF_RUNMODE)
    {
        t->control &= ~CIACRAF_START;
        return 1;
    }
    t->counter -= ticks % period;
    return 1 + ticks / period;
}

/* Advance the PAL counters from the native E clock, retaining sub-tick phase.
   Timer B can also count A underflows. No external CNT pulses are generated. */
static ULONG cia_sync(struct M68KEmuContext *ctx)
{
    struct M68KChipset *chip = &ctx->chipset;
    ULONG freq, now = m68k_eclock_now(ctx, &freq);
    ULONG elapsed = now - chip->cia_last_e;
    unsigned long long scaled, ticks;

    if (!elapsed)
        return freq;

    scaled = (unsigned long long)elapsed * CIA_ECLOCK + chip->cia_phase;
    ticks = scaled / freq;
    chip->cia_last_e = now;
    chip->cia_phase = scaled % freq;
    for (int c = 0; c < 2; c++)
    {
        struct M68KCia *cia = &chip->cia[c];
        struct M68KCiaTimer *a = &cia->timer[0], *b = &cia->timer[1];
        unsigned long long a_pulses = cia_timer_advance(a, (a->control & CIA_CRA_INPUT) ? 0 : ticks);
        UBYTE b_input = b->control & CIA_CRB_INPUT;

        if (a_pulses) cia->icr_pending |= 1 << CIAICRB_TA;
        if (cia_timer_advance(b, b_input == CIA_CRB_TA ? a_pulses : (b_input ? 0 : ticks)))
            cia->icr_pending |= 1 << CIAICRB_TB;

        cia_assert_irq(chip, c);

        if (!cia->tod_stopped)
        {
            scaled = (unsigned long long)elapsed * (c ? 15625 : 50) + cia->tod_phase;
            cia->tod = (cia->tod + scaled / freq) & CIA_TOD_MASK;
            cia->tod_phase = scaled % freq;
        }
    }
    return freq;
}

/* With a library's chips the two CIAs are the library's, and cia.resource
   is still m68kemu's: the flags it keeps for its vectors, and what it
   enables for them. Its half of a real machine goes to the chips through
   their bus. It reads the chip's ICR, which clears it there, into its own
   flags; it writes the chip's mask when a vector's flag is enabled or
   disabled; and it requests the CIA's interrupt in INTREQ when a flag it
   holds is enabled. */
static const ULONG cia_chip_icr[] = { 0xBFED01, 0xBFDD00 };

static void cia_chip_read(struct M68KEmuContext *ctx, int c)
{
    UBYTE icr = 0;

    if (m68k_chipset_bus(ctx)->read8(ctx, cia_chip_icr[c], 0, &icr))
        ctx->chipset.cia[c].icr_pending |= icr & CIA_ICR_SOURCES;
}

static void cia_chip_request(struct M68KEmuContext *ctx, int c)
{
    if (ctx->chips && ctx->chipset.cia[c].icr_irq)
        m68k_chipset_bus(ctx)->write16(ctx, CUSTOM_INTREQ, INTF_SETCLR | cia_irq_bit[c]);
}

static BOOL cia_has_vector(const struct M68KCia *cia)
{
    for (unsigned bit = 0; bit < 5; bit++)
        if (cia->vector[bit].owner)
            return TRUE;
    return FALSE;
}

/* The interrupt of a CIA that has a vector of the resource's: its server
   reads the chip's flags before the vectors are looked at. A CIA without
   one is left alone: its ICR is the program's own to read. */
static void cia_chip_serve(struct M68KEmuContext *ctx, UWORD pending)
{
    for (int c = 0; c < 2; c++)
    {
        if (!(pending & cia_irq_bit[c]) || !cia_has_vector(&ctx->chipset.cia[c]))
            continue;
        cia_chip_read(ctx, c);
        cia_assert_irq(&ctx->chipset, c);
    }
}

/* After the request was acknowledged in INTREQ: a flag the chip raised
   while the vectors ran is in its ICR and no longer in INTREQ. The
   resource reads it and requests again. */
static void cia_chip_served(struct M68KEmuContext *ctx, UWORD acked)
{
    for (int c = 0; c < 2; c++)
    {
        if (!(acked & cia_irq_bit[c]) || !cia_has_vector(&ctx->chipset.cia[c]))
            continue;
        cia_chip_read(ctx, c);
        cia_assert_irq(&ctx->chipset, c);
        cia_chip_request(ctx, c);
    }
}

UBYTE m68k_cia_able(struct M68KEmuContext *ctx, int c, ULONG mask)
{
    struct M68KCia *cia = &ctx->chipset.cia[c];
    UBYTE old = cia->icr_enable;

    cia_sync(ctx);
    cia->icr_enable = cia_setclr(old, mask);
    if (ctx->chips && (mask & CIA_ICR_SOURCES))
        m68k_chipset_bus(ctx)->write8(ctx, cia_chip_icr[c], mask & (CIA_ICR_IRQ | CIA_ICR_SOURCES), 0);
    cia_assert_irq(&ctx->chipset, c);
    cia_chip_request(ctx, c);
    if (cia->icr_enable & ~old)
        m68k_chipset_wake_waiters(ctx);
    return old;
}

UBYTE m68k_cia_set(struct M68KEmuContext *ctx, int c, ULONG mask)
{
    struct M68KCia *cia = &ctx->chipset.cia[c];
    UBYTE old;
    UWORD requests;

    cia_sync(ctx);
    if (ctx->chips)
        cia_chip_read(ctx, c);
    requests = ctx->chipset.intreq;
    old = cia->icr_pending | cia->icr_running;
    cia->icr_pending = cia_setclr(cia->icr_pending, mask);
    if (mask & CIA_ICR_SOURCES)
        cia->icr_irq = FALSE;
    cia_assert_irq(&ctx->chipset, c);
    cia_chip_request(ctx, c);
    if (ctx->chipset.intreq & ~requests)
        m68k_chipset_wake_waiters(ctx);
    return old;
}

ULONG m68k_cia_vector(struct M68KEmuContext *ctx, int c, ULONG bit, ULONG is, BOOL add)
{
    struct M68KCiaVector *v;

    if (bit >= 5 || !is)
        return 0;
    v = &ctx->chipset.cia[c].vector[bit];
    if (add)
    {
        if (v->owner)
            return v->owner;
        v->owner = is;
        v->code = m68k_read32(ctx, is + 18);
        v->data = m68k_read32(ctx, is + 14);
        if (m68k_cia_able(ctx, c, CIA_ICR_IRQ | (1 << bit)) & (1 << bit))
            m68k_chipset_wake_waiters(ctx);
    }
    else if (v->owner == is)
    {
        m68k_cia_able(ctx, c, 1 << bit);
        v->owner = v->code = v->data = 0;
    }
    return 0;
}

static void cia_ack(struct M68KChipset *chip, int c, UBYTE handled)
{
    struct M68KCia *cia = &chip->cia[c];

    cia->icr_pending &= ~handled;
    cia->icr_irq = FALSE;
    chip->cia_requests &= ~cia_irq_bit[c];
    chip->intreq &= ~cia_irq_bit[c];
    chip->irq_retry &= ~cia_irq_bit[c];
    cia_assert_irq(chip, c);
}

static void cia_take(struct M68KChipset *chip, int c, int bit, ULONG *code, ULONG *data)
{
    struct M68KCia *cia = &chip->cia[c];

    *code = cia->vector[bit].code;
    *data = cia->vector[bit].data;
    cia->icr_running = 1 << bit;
    cia_ack(chip, c, cia->icr_running);
    chip->cia_count++;
}

/* A parked CPU can service Exec's vectors above its current mask.
   Moira masks bit 0 of VBR when reading vectors, so match it here. */
static BOOL wait_owns_level(struct M68KEmuContext *ctx, unsigned level, ULONG vbr, unsigned ipl)
{
    return level > ipl && !m68k_irqs_disabled(ctx) &&
        !(ctx->chipset.irq_active >> level) &&
        m68k_read32(ctx, (vbr & ~1U) + (24 + level) * 4) == M68KEMU_IRQ_STUB;
}

static unsigned long long cia_timer_deadline(const struct M68KCia *cia, int k)
{
    const struct M68KCiaTimer *a = &cia->timer[0], *t = &cia->timer[k];
    UBYTE input = t->control & (k ? CIA_CRB_INPUT : CIA_CRA_INPUT);

    if (!(t->control & CIACRAF_START))
        return 0;
    if (!input)
        return (ULONG)t->counter + 1;
    if (k && input == CIA_CRB_TA && (a->control & CIACRAF_START) &&
        !(a->control & CIA_CRA_INPUT) && (!(a->control & CIACRAF_RUNMODE) || !t->counter))
        return a->counter + 1ULL + (unsigned long long)t->counter * (a->latch + 1UL);
    return 0;
}

static UWORD irq_enabled_pending(const struct M68KChipset *chip)
{
    return (chip->intena & INTF_INTEN) ? chip->intena & chip->intreq : 0;
}

static UWORD irq_pending(struct M68KEmuContext *ctx)
{
    return m68k_irqs_disabled(ctx) ? 0 : irq_enabled_pending(&ctx->chipset);
}

/* Leave a missed acknowledgement visible to the program. A clock poll or
   a new wait service pass can retry it outside the current dispatch. */
static void irq_retry_pending(struct M68KChipset *chip)
{
    if (!chip->irq_active)
        chip->irq_retry = 0;
}

static UWORD irq_eligible(struct M68KEmuContext *ctx)
{
    return irq_pending(ctx) & ~ctx->chipset.irq_retry;
}

static ULONG paula_sync_words(struct M68KEmuContext *ctx, UWORD wait_mask);
static void paula_poll(struct M68KEmuContext *ctx);

static void poll_vblank(struct M68KEmuContext *ctx)
{
    if (m68k_vbl_due(ctx))
    {
        ctx->chipset.intreq |= INTF_VERTB;
        ctx->chipset.vbl_count++;
    }
}

static BOOL irq_deferred(struct M68KEmuContext *ctx)
{
    if (!ctx->eng_active || ctx->eng_caller == FindTask(NULL))
        return FALSE;
    ctx->eng_irq_deferred = TRUE;
    return TRUE;
}

/* m68kemu's own set runs on the host's clock: the frame, the CIA timers
   and the words Paula has played since the last look. */
static void internal_clock(struct M68KEmuContext *ctx)
{
    poll_vblank(ctx);
    cia_sync(ctx);
    paula_poll(ctx);
}

UBYTE m68k_chipset_poll_irq(struct M68KEmuContext *ctx, BOOL poll_clock, UWORD sr)
{
    UBYTE level;

    if (poll_clock)
    {
        irq_retry_pending(&ctx->chipset);
        m68k_chipset_bus(ctx)->clock(ctx);
    }

    /* A level in service owns its own dispatch state: neither it nor a
       lower level starts again before its RTE, whatever the SR says. */
    level = custom_irq_level(irq_eligible(ctx));
    return level && !(ctx->chipset.irq_active >> level) && !irq_deferred(ctx) ? level : 0;
}

static UWORD irq_owned(const struct M68KChipset *chip, UWORD pending)
{
    UWORD owned = chip->cia_requests & pending;

    for (unsigned source = 0; source <= INTB_INTEN; source++)
    {
        UWORD bit = 1U << source;
        const struct M68KIntVector *vector = &chip->vectors[source];
        if ((pending & bit) && (vector->owner || vector->servers))
            owned |= bit;
    }
    return owned;
}

static void irq_ack(struct M68KEmuContext *ctx, UWORD bit);

ULONG m68k_chipset_irq_vector(struct M68KEmuContext *ctx, int vector, ULONG addr)
{
    unsigned level;
    UWORD pending, empty;

    if (addr != M68KEMU_IRQ_STUB || vector <= 24 || vector > 24 + M68KEMU_IRQ_LEVELS)
        return addr;
    level = vector - 24;
    if (ctx->chipset.irq_active & (1U << level))
        return M68KEMU_RTE_ADDR;
    pending = irq_eligible(ctx) & irq_level_mask[level];
    if (!pending)
        return M68KEMU_RTE_ADDR;
    if (ctx->chips)
    {
        cia_chip_serve(ctx, pending);
        if ((pending & INTF_VERTB) && ctx->chipset_bus->vblank)
            ctx->chipset_bus->vblank(ctx);
    }
    if (irq_owned(&ctx->chipset, pending))
        return addr;
    /* Exec serves PORTS, COPER, VERTB and EXTER through server chains. An
       empty chain only acknowledges the request; VERTB is latched every
       frame whatever INTENA says, so enabling it must not stop the program.
       Cause runs synchronously, so an explicit SOFTINT request with no
       handler also has no work left for Exec. audio.device owns the audio
       vectors when no program does. It switches off a source that
       interrupts a channel without a write. graphics.library owns the
       blitter's vector for its queue: a program with a library's chips,
       which has the whole machine, may enable that request and leave it
       to the system, and with nothing queued it is only acknowledged. */
    empty = pending & (IRQ_SERVER_SOURCES | INTF_SOFTINT | irq_level_mask[PAULA_IRQ_LEVEL] |
                       (ctx->chips ? INTF_BLIT : 0));
    if (!empty)
        return M68KEMU_FAULT_STUB;
    if (empty & irq_level_mask[PAULA_IRQ_LEVEL])
        m68k_chipset_bus(ctx)->enable(ctx, empty & irq_level_mask[PAULA_IRQ_LEVEL], FALSE);
    irq_ack(ctx, empty);
    return M68KEMU_RTE_ADDR;
}

static void irq_start(struct M68KEmuContext *ctx, unsigned level, UWORD pending)
{
    struct M68KChipset *chip = &ctx->chipset;
    struct M68KIrqDispatch *irq = &chip->irq[level];

    irq->next = NULL;
    irq->mask = pending;
    irq->pending = irq_owned(chip, pending);
    irq->shared = 0;
    irq->cia = -1;
    irq->cia_pending = 0;
    irq->owner = FindTask(NULL);
    if (level == PAULA_IRQ_LEVEL)
        chip->paula_hold = irq->pending;
    chip->irq_active |= 1U << level;
}

void m68k_chipset_irq_start(struct M68KEmuContext *ctx, unsigned level)
{
    irq_start(ctx, level, irq_eligible(ctx) & irq_level_mask[level]);
}

/* A program's handler jumped to the saved Exec vector. The stub has
   already saved the registers, so it must restore them before RTE. */
ULONG m68k_chipset_irq_chain(struct M68KEmuContext *ctx, unsigned level)
{
    ULONG target;

    if (!level || level > M68KEMU_IRQ_LEVELS)
        return M68KEMU_IRQ_EXIT;
    target = m68k_chipset_irq_vector(ctx, 24 + (int)level, M68KEMU_IRQ_STUB);
    if (target != M68KEMU_IRQ_STUB)
        return target == M68KEMU_RTE_ADDR ? M68KEMU_IRQ_EXIT : target;
    m68k_chipset_irq_start(ctx, level);
    return M68KEMU_IRQ_FIRST;
}

static void irq_ack(struct M68KEmuContext *ctx, UWORD bit)
{
    m68k_chipset_bus(ctx)->ack(ctx, bit);
    if (ctx->chips && (bit & (INTF_PORTS | INTF_EXTER)))
        cia_chip_served(ctx, bit);
}

static void internal_enable(struct M68KEmuContext *ctx, UWORD bits, BOOL on)
{
    if (on)
        ctx->chipset.intena |= bits;
    else
        ctx->chipset.intena &= ~bits;
}

/* The Paula request latch and the CIA IRQ line are separate. */
static void internal_ack(struct M68KEmuContext *ctx, UWORD bit)
{
    struct M68KChipset *chip = &ctx->chipset;

    /* A word that ended during a handler must see the old request bit. */
    if (bit & irq_level_mask[PAULA_IRQ_LEVEL])
        paula_sync_words(ctx, 0);
    chip->intreq &= ~bit;
    chip->irq_retry &= ~bit;
    chip->cia_requests &= ~bit;
    if (bit & (INTF_PORTS | INTF_EXTER))
        cia_assert_irq(chip, bit == INTF_EXTER);
}

BOOL m68k_chipset_irq_next(struct M68KEmuContext *ctx, unsigned level, ULONG result,
                          struct M68KIrqCall *call)
{
    struct M68KChipset *chip = &ctx->chipset;
    struct M68KIrqDispatch *irq = &chip->irq[level];
    struct M68KCia *cia = irq->cia < 0 ? NULL : &chip->cia[(unsigned)irq->cia];

    if (cia && cia->icr_running)
        cia->icr_running = 0;  /* CIA resource vectors do not claim the Exec chain */
    else if (result)
    {
        irq->next = NULL;
        irq->cia_pending = 0;
    }

    call->mask = irq->mask;
    for (;;)
    {
        if (irq->cia_pending && (!irq->next || irq->next->priority <= CIA_SERVER_PRIORITY))
        {
            for (unsigned bit = 0; bit < 5; bit++)
            {
                if (!(irq->cia_pending & (1U << bit)))
                    continue;
                irq->cia_pending &= ~(1U << bit);
                if (cia->icr_pending & cia->icr_enable & (1U << bit) &&
                    irq_code_valid(ctx, cia->vector[bit].code))
                {
                    cia_take(chip, irq->cia, bit, &call->code, &call->data);
                    return TRUE;
                }
            }
        }
        if (irq->next)
        {
            ULONG interrupt = irq->next->owner;
            irq->next = irq->next->next;
            call->code = m68k_read32(ctx, interrupt + IRQ_IS_CODE);
            call->data = m68k_read32(ctx, interrupt + IRQ_IS_DATA);
            if (irq_code_valid(ctx, call->code))
                return TRUE;
            continue;
        }
        if (irq->shared)
        {
            irq_ack(ctx, irq->shared);
            irq->shared = 0;
        }
        if (!irq->pending)
        {
            irq->owner = NULL;
            chip->irq_active &= ~(1U << level);
            return FALSE;
        }

        unsigned source = 0;
        while (!(irq->pending & (1U << source)))
            source++;
        UWORD bit = 1U << source;
        const struct M68KIntVector *vector = &chip->vectors[source];

        irq->pending &= ~bit;
        irq->cia = -1;
        cia = NULL;
        if (vector->owner)
        {
            /* An earlier handler may have cleared several requests at once. */
            if (!(chip->intreq & bit))
                continue;
            chip->irq_retry |= bit;
            call->code = vector->code;
            call->data = vector->data;
            return TRUE;
        }

        irq->shared = bit;
        irq->next = vector->servers;
        if (chip->cia_requests & bit)
        {
            irq->cia = bit == INTF_EXTER;
            cia = &chip->cia[(unsigned)irq->cia];
            irq->cia_pending = cia->icr_pending & cia->icr_enable;
            for (unsigned k = 0; k < 5; k++)
                if (!irq_code_valid(ctx, cia->vector[k].code))
                    irq->cia_pending &= ~(1U << k);
            /* Without an Exec server the resource owns unhandled CIA flags too. */
            if (!irq->next && !irq->cia_pending)
                cia_ack(chip, irq->cia, cia->icr_enable);
        }
    }
}

unsigned m68k_chipset_irq_task_levels(const struct M68KChipset *chip, const struct Task *task)
{
    unsigned active = chip->irq_active;
    unsigned levels = 0;

    if (!active || !task)
        return 0;
    for (unsigned level = 1; level <= M68KEMU_IRQ_LEVELS; level++)
        if ((active & (1U << level)) && chip->irq[level].owner == task)
            levels |= 1U << level;
    return levels;
}

/* Abandon the selected hardware interrupt dispatches still owned by the task,
   clear the CIA in-service state that went with them, and wake tasks sleeping
   on the chipset so that they look again. */
void m68k_chipset_irq_task_drop_levels(struct M68KEmuContext *ctx, struct Task *task, unsigned levels)
{
    struct M68KChipset *chip;
    BOOL dropped = FALSE;

    if (!ctx || !task)
        return;
    chip = &ctx->chipset;
    levels &= chip->irq_active;
    if (!levels)
        return;
    for (unsigned level = 1; level <= M68KEMU_IRQ_LEVELS; level++)
    {
        struct M68KIrqDispatch *irq = &chip->irq[level];

        if (!(levels & (1U << level)) || irq->owner != task)
            continue;
        if (irq->cia >= 0)
            chip->cia[(unsigned)irq->cia].icr_running = 0;
        if (irq->shared)
            irq_ack(ctx, irq->shared);
        irq->next = NULL;
        irq->owner = NULL;
        irq->mask = 0;
        irq->pending = 0;
        irq->shared = 0;
        irq->cia = -1;
        irq->cia_pending = 0;
        chip->irq_active &= ~(1U << level);
        dropped = TRUE;
    }
    if (dropped)
        m68k_chipset_wake_waiters(ctx);
}

void m68k_chipset_irq_task_drop(struct M68KEmuContext *ctx, struct Task *task)
{
    m68k_chipset_irq_task_drop_levels(ctx, task, ~0U);
}

static BOOL cia_wait_owns(struct M68KEmuContext *ctx, int c, ULONG vbr, unsigned ipl)
{
    UWORD enable = INTF_INTEN | cia_irq_bit[c];

    return (ctx->chipset.intena & enable) == enable && wait_owns_level(ctx, c ? 6 : 2, vbr, ipl);
}

static BOOL cia_has_client(struct M68KEmuContext *ctx, int c, unsigned bit)
{
    const struct M68KIntVector *vector = &ctx->chipset.vectors[c ? INTB_EXTER : INTB_PORTS];

    return vector->owner || vector->servers || irq_code_valid(ctx, ctx->chipset.cia[c].vector[bit].code);
}

static ULONG cia_next_us(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl, UWORD *pending)
{
    ULONG freq = cia_sync(ctx);
    unsigned long long best = 0, host_ticks, us;

    for (int c = 0; c < 2; c++)
    {
        const struct M68KCia *cia = &ctx->chipset.cia[c];

        if (!cia_wait_owns(ctx, c, vbr, ipl)) continue;
        *pending |= irq_owned(&ctx->chipset, irq_pending(ctx) & cia_irq_bit[c]);
        for (int k = 0; k < 2; k++)
        {
            unsigned long long left;

            if (!cia_has_client(ctx, c, k) || !(cia->icr_enable & (1 << k))) continue;
            left = cia_timer_deadline(cia, k);
            if (left && (!best || left < best)) best = left;
        }
    }
    if (!best) return 0xFFFFFFFFu;
    host_ticks = (best * freq - ctx->chipset.cia_phase + CIA_ECLOCK - 1) / CIA_ECLOCK;
    us = (host_ticks * 1000000ULL + freq - 1) / freq;
    return us < 0xFFFFFFFFu ? (ULONG)us : 0xFFFFFFFEu;
}

/* Paula register writes use the program's audio.device allocation for that
   channel. Several opens can each hold some of the channels. A register-only
   player gets a private native allocation and one write per buffer, so
   completion can latch the channel's interrupt. */
struct M68KPaulaChan
{
    ULONG lc;
    UWORD len, per, vol;
    BOOL have_length;
    BOOL dma, reload;
    UQUAD word_last_e;
    UQUAD word_left;             /* until the next timed request, or zero */
    const struct IORequest *holder; /* request fields can change after allocation */
    struct Device *device;
    UWORD key;
    unsigned lock_slot;          /* pending ADCMD_LOCK slot plus one, or zero */
    BOOL one_pass;               /* locked and played one pass at a time */
    UWORD vector_group;          /* channels started together by DMACON */
    struct IOAudio *one, *rep, *ctl;
    struct IOAudio *old;         /* repeat that ends before rep starts */
};

struct M68KPaulaWaiter
{
    struct M68KPaulaWaiter *next;
    struct Task *task;
    BOOL ready;
};

struct M68KPaula
{
    BOOL trace;
    struct MsgPort *port;
    struct M68KPaulaWaiter *waiters;
    struct IOAudio *owned;       /* private open for register-only playback */
    ULONG mask;                  /* channels whose key is still trusted */
    struct M68KPaulaChan ch[4];
};

/* A native wait may run inside a nested guest callback. Context teardown
   can reach the same I/O paths with no owner to release. */
static ULONG paula_release_gil(struct M68KEmuContext *ctx, BOOL bridge_wait)
{
    if (__atomic_load_n(&ctx->gil.owner, __ATOMIC_RELAXED) != FindTask(NULL))
        return 0;
    ULONG depth = ctx->gil.depth;
    for (ULONG i = 0; i < depth; i++)
        if (bridge_wait && i + 1 == depth)
            m68k_gil_release_wait(ctx);
        else
            m68k_gil_release(ctx);
    return depth;
}

/* Around native audio I/O. Inside an Exec interrupt, or under Forbid() or
   Disable(), the lock stays with this task, as in m68k_gil_yield(): another
   task must not run in the middle of the handler. The same holds while a
   private DOS wait keeps the lock. The native I/O completes without it. */
static ULONG paula_drop_gil(struct M68KEmuContext *ctx)
{
    if (ctx->forbid || ctx->disable || ctx->packet_held ||
        m68k_chipset_irq_active_for(&ctx->chipset, FindTask(NULL)))
        return 0;
    return paula_release_gil(ctx, FALSE);
}

/* TRUE while another task is inside native audio I/O, an input handler
   command or an engine call. It takes the lock back before it lets go of
   any of them, so a caller that must not give up the lock cannot wait for
   them. With the lock held, no other task can get into this state. */
BOOL m68k_chipset_peer_out(const struct M68KEmuContext *ctx)
{
    const struct M68KPaula *p = ctx->chipset.paula;
    const struct Task *me = FindTask(NULL);

    return (ctx->eng_active && ctx->eng_caller != me) || ctx->input_controls ||
        (p && p->port->mp_SigTask && p->port->mp_SigTask != me);
}

static void paula_restore_gil(struct M68KEmuContext *ctx, ULONG depth)
{
    for (ULONG i = 0; i < depth; i++)
        m68k_gil_obtain(ctx);
}

static void paula_init_port(struct MsgPort *port)
{
    port->mp_Node.ln_Type = NT_MSGPORT;
    port->mp_Flags = PA_SIGNAL;
    port->mp_SigBit = SIGB_M68KEMU;
#if defined(__AROSEXEC_SMP__)
    APTR KernelBase = OpenResource((CONST_STRPTR)"kernel.resource");
    (void)KernelBase;   /* used by the KrnSpinInit() macro */
    KrnSpinInit(&port->mp_SpinLock);
#endif
    NEWLIST(&port->mp_MsgList);
}

/* The bound port pins the shared Paula state across a native wait. A second
   guest task may run, but it must wait before changing or freeing that state. */
static BOOL paula_wait_port(struct M68KEmuContext *ctx, BOOL teardown)
{
    struct M68KPaula *p;

    while ((teardown || !m68k_task_removed(ctx)) &&
           (p = ctx->chipset.paula) && p->port->mp_SigTask)
    {
        struct M68KPaulaWaiter waiter = { p->waiters, FindTask(NULL), FALSE };
        p->waiters = &waiter;
        do
        {
            /* The task that has the queue bound takes the lock back before
               it lets go of the queue, so this wait gives the lock up even
               inside a handler or under Forbid(). */
            ULONG depth = paula_release_gil(ctx, TRUE);
            Wait(SIGF_M68KEMU);
            paula_restore_gil(ctx, depth);
        } while (!waiter.ready && (teardown || !m68k_task_removed(ctx)));
        if (!waiter.ready)
        {
            struct M68KPaulaWaiter **at = &p->waiters;

            while (*at != &waiter)
                at = &(*at)->next;
            *at = waiter.next;
        }
    }
    return teardown || !m68k_task_removed(ctx);
}

static BOOL paula_wait_idle(struct M68KEmuContext *ctx)
{
    return paula_wait_port(ctx, FALSE);
}

static void paula_port_task(struct MsgPort *port, struct Task *task)
{
#if defined(__AROSEXEC_SMP__)
    APTR KernelBase = OpenResource((CONST_STRPTR)"kernel.resource");
    (void)KernelBase;   /* used by the KrnSpinLock() and KrnSpinUnLock() macros */

    /* Serialize changing the target with ReplyMsg's queue insertion and
       target snapshot. WaitIO then sees either the reply or its signal. */
    Disable();
    KrnSpinLock(&port->mp_SpinLock, NULL, SPINLOCK_MODE_WRITE);
#endif
    port->mp_SigTask = task;
#if defined(__AROSEXEC_SMP__)
    KrnSpinUnLock(&port->mp_SpinLock);
    Enable();
#endif
}

static void paula_end_wait(struct M68KPaula *p)
{
    paula_port_task(p->port, NULL);
    while (p->waiters)
    {
        struct M68KPaulaWaiter *waiter = p->waiters;
        p->waiters = waiter->next;
        waiter->ready = TRUE;
        Signal(waiter->task, SIGF_M68KEMU);
    }
}

static BOOL paula_holds(const struct M68KPaula *p, const struct IORequest *io)
{
    if (p && io)
        for (int ch = 0; ch < 4; ch++)
            if (p->ch[ch].holder == io)
                return TRUE;
    return FALSE;
}

BOOL m68k_paula_holder(struct M68KEmuContext *ctx, const struct IORequest *io)
{
    if (!paula_holds(ctx->chipset.paula, io))
        return FALSE;
    paula_wait_idle(ctx);
    return paula_holds(ctx->chipset.paula, io);
}

static void paula_reclaim(struct M68KEmuContext *ctx, struct M68KPaula *p, struct IOAudio *io)
{
    struct IORequest *req = &io->ioa_Request;

    if (!req->io_Message.mn_Node.ln_Type)
        return;                                   /* never sent */
    if (CheckIO(req))
        WaitIO(req);                              /* dequeue a completed reply */
    else
    {
        paula_port_task(p->port, FindTask(NULL));
        ULONG depth = paula_drop_gil(ctx);
        /* AbortIO may itself wait, or leave a queued request to reply later. */
        if (!CheckIO(req))
            AbortIO(req);
        WaitIO(req);
        paula_restore_gil(ctx, depth);
        paula_end_wait(p);
    }
    if (p->trace)
        bug("[m68kemu] paula: unit %lu cmd %u done, error %d\n", (unsigned long)(IPTR)io->ioa_Request.io_Unit,
            io->ioa_Request.io_Command, io->ioa_Request.io_Error);
    io->ioa_Request.io_Message.mn_Node.ln_Type = 0;
}

static struct M68KPaula *paula_state(struct M68KEmuContext *ctx)
{
    struct M68KPaula *p = ctx->chipset.paula;

    if (!p)
    {
        p = AllocMem(sizeof(*p), MEMF_PUBLIC | MEMF_CLEAR);
        if (!p)
            return NULL;
        p->port = AllocMem(sizeof(*p->port), MEMF_PUBLIC | MEMF_CLEAR);
        if (!p->port)
        {
            FreeMem(p, sizeof(*p));
            return NULL;
        }
        paula_init_port(p->port);
        ctx->chipset.paula = p;
    }
    p->trace = ctx->trace_calls;
    return p;
}

static ULONG paula_length(struct M68KEmuContext *ctx, const struct M68KPaulaChan *c)
{
    ULONG length = (c->len ? c->len : 0x10000) * 2;

    if (!c->have_length || (!c->holder && c->lc < M68KEMU_HEAP_BASE) ||
        !m68k_in_mem(ctx, c->lc, length) ||
        c->lc >= M68KEMU_CHIP_END || length > M68KEMU_CHIP_END - c->lc)
        return 0;
    return length;
}

static void paula_open(struct M68KPaula *p)
{
    struct MsgPort port;
    struct IOAudio *io;
    UBYTE channels = DMA_AUDIO;

    /* audio.device may wait during OpenDevice. Once open, its requests
       reply to the shared Paula queue. */
    memset(&port, 0, sizeof(port));
    paula_init_port(&port);
    port.mp_SigTask = FindTask(NULL);
    io = (struct IOAudio *)CreateIORequest(&port, sizeof(*io));
    if (io)
    {
        /* Reserve one combination so later DMACON writes can select any
           channel. Minimum allocation priority cannot displace an owner. */
        io->ioa_Request.io_Message.mn_Node.ln_Pri = ADALLOC_MINPREC;
        io->ioa_Request.io_Flags = ADIOF_NOWAIT;
        io->ioa_Data = &channels;
        io->ioa_Length = 1;
        if (OpenDevice((CONST_STRPTR)AUDIONAME, 0, &io->ioa_Request, 0) == 0)
        {
            if ((IPTR)io->ioa_Request.io_Unit == DMA_AUDIO)
            {
                io->ioa_Data = NULL;
                io->ioa_Length = 0;
                io->ioa_Request.io_Message.mn_ReplyPort = p->port;
                p->owned = io;
                for (int ch = 0; ch < 4; ch++)
                {
                    p->ch[ch].device = io->ioa_Request.io_Device;
                    p->ch[ch].key = io->ioa_AllocKey;
                }
                p->mask = DMA_AUDIO;
            }
            else
                CloseDevice(&io->ioa_Request);
        }
        if (!p->owned)
            DeleteIORequest(&io->ioa_Request);
    }
}

static void paula_stop(struct M68KEmuContext *ctx, struct M68KPaula *p,
                       struct M68KPaulaChan *c, BOOL dma_stop);

static void paula_close_owned(struct M68KEmuContext *ctx, struct M68KPaula *p)
{
    for (int ch = 0; ch < 4; ch++)
        if (p->ch[ch].dma)
            paula_stop(ctx, p, &p->ch[ch], FALSE);
    /* audio.device can issue and wait for ADCMD_FREE during CloseDevice. */
    paula_port_task(p->port, FindTask(NULL));
    ULONG depth = paula_drop_gil(ctx);
    CloseDevice(&p->owned->ioa_Request);
    paula_restore_gil(ctx, depth);
    paula_end_wait(p);
    DeleteIORequest(&p->owned->ioa_Request);
    p->owned = NULL;
    p->mask = 0;
}

static struct IOAudio *paula_bind_request(struct M68KPaula *p, struct IOAudio *io, int ch)
{
    if (!io)
    {
        io = AllocMem(sizeof(*io), MEMF_PUBLIC | MEMF_CLEAR);
        if (!io)
            return NULL;
        io->ioa_Request.io_Message.mn_ReplyPort = p->port;
        io->ioa_Request.io_Message.mn_Length = sizeof(*io);
    }
    io->ioa_Request.io_Device = p->ch[ch].device;
    io->ioa_Request.io_Unit = (struct Unit *)(IPTR)(1 << ch);
    io->ioa_AllocKey = p->ch[ch].key;
    return io;
}

static void paula_update_dma(struct M68KEmuContext *ctx, BOOL dma_write);

/* A program that no longer owns the channel must not get its interrupt. This
   covers a word that ended after a DMA stop and a source selected for service
   but not called yet. */
static void paula_withdraw(struct M68KEmuContext *ctx, struct M68KPaulaChan *c, int ch)
{
    UWORD request = INTF_AUD0 << ch;

    if (!c->holder)
        return;
    c->word_left = 0;
    ctx->chipset.intreq &= ~request;
    ctx->chipset.irq_retry &= ~request;
    ctx->chipset.irq[PAULA_IRQ_LEVEL].pending &= ~request;
}

static void paula_release_channel(struct M68KEmuContext *ctx, struct M68KPaula *p,
                                  int ch, BOOL reset);

/* The slot of the request, or M68KEMU_MAX_IOREQS without one. */
static unsigned paula_request_slot(const struct M68KEmuContext *ctx, const struct IORequest *io)
{
    unsigned slot = 0;

    while (slot < M68KEMU_MAX_IOREQS && ctx->ioreqs[slot].native != io)
        slot++;
    return slot;
}

/* The slot of the original open. */
static unsigned paula_open_slot(const struct M68KEmuContext *ctx, const struct IORequest *io)
{
    unsigned slot = paula_request_slot(ctx, io);

    if (slot < M68KEMU_MAX_IOREQS && ctx->ioreqs[slot].audio_owner)
        slot = ctx->ioreqs[slot].audio_owner - ctx->ioreqs;
    return slot;
}

/* An allocation outlives its writes, its lock notification and even the copy
   used to allocate it. The original open keeps each key it was granted until
   that key is freed, whichever open has the channel now. */
struct M68KPaulaGrant
{
    struct M68KPaulaGrant *next;
    UWORD key, mask;
};

/* Get the record before the device sees the request, so that no grant can
   lack one. One submission is granted one key at most. */
BOOL m68k_paula_reserve(struct M68KEmuContext *ctx, unsigned slot)
{
    struct M68KPaulaGrant **spare = &ctx->ioreqs[slot].paula_spare;

    if (!*spare)
        *spare = AllocVec(sizeof(**spare), MEMF_PUBLIC | MEMF_CLEAR);
    return *spare != NULL;
}

static void paula_save_grant(struct M68KPaulaGrant **link, struct M68KPaulaGrant **spare,
                             UWORD mask, UWORD key)
{
    while (*link && (*link)->key != key)
        link = &(*link)->next;
    if (!*link)
    {
        *link = *spare;
        (*link)->key = key;
    }
    else
        FreeVec(*spare);
    *spare = NULL;
    (*link)->mask |= mask;
}

static void paula_forget_grant(struct M68KPaulaGrant **link, UWORD mask, UWORD key)
{
    for (; *link; link = &(*link)->next)
    {
        struct M68KPaulaGrant *grant = *link;

        if (grant->key != key)
            continue;
        grant->mask &= ~mask;
        if (!grant->mask)
        {
            *link = grant->next;
            FreeVec(grant);
        }
        return;
    }
}

static UWORD paula_granted_mask(const struct M68KPaulaGrant *grant, UWORD key)
{
    for (; grant; grant = grant->next)
        if (grant->key == key)
            return grant->mask;
    return 0;
}

/* The slot of the open that was granted the key. If two were, prefer the
   one that seems to have a channel now. */
unsigned m68k_paula_key_slot(const struct M68KEmuContext *ctx, UWORD key)
{
    unsigned found = M68KEMU_MAX_IOREQS;

    for (unsigned i = 0; key && i < M68KEMU_MAX_IOREQS; i++)
    {
        for (int ch = 0; ch < 4; ch++)
            if (ctx->ioreqs[i].paula_key[ch] == key)
                return i;
        if (found == M68KEMU_MAX_IOREQS && paula_granted_mask(ctx->ioreqs[i].paula_grants, key))
            found = i;
    }
    return found;
}

/* The device frees only the channels that still have this key. A key that
   lost its channels does nothing. */
static BYTE paula_free_key(struct IOAudio *free_io, struct Device *device, UWORD mask, UWORD key)
{
    struct IORequest *io = &free_io->ioa_Request;
    struct MsgPort port;

    memset(&port, 0, sizeof(port));
    paula_init_port(&port);
    port.mp_SigTask = FindTask(NULL);
    memset(free_io, 0, sizeof(*free_io));
    io->io_Message.mn_ReplyPort = &port;
    io->io_Message.mn_Length = sizeof(*free_io);
    io->io_Device = device;
    io->io_Unit = (struct Unit *)(IPTR)mask;
    io->io_Command = ADCMD_FREE;
    free_io->ioa_AllocKey = key;
    DoIO(io);
    io->io_Message.mn_ReplyPort = NULL;
    return io->io_Error == ADIOERR_NOALLOCATION ? 0 : io->io_Error;
}

static void paula_allocation(struct M68KEmuContext *ctx, const struct IORequest *io,
                             UWORD mask, BOOL allocate)
{
    unsigned owner = allocate ? paula_open_slot(ctx, io) : M68KEMU_MAX_IOREQS;
    UWORD key = ((const struct IOAudio *)io)->ioa_AllocKey;

    if (owner < M68KEMU_MAX_IOREQS && mask)
        paula_save_grant(&ctx->ioreqs[owner].paula_grants,
                         &ctx->ioreqs[paula_request_slot(ctx, io)].paula_spare, mask, key);
    for (unsigned i = 0; i < M68KEMU_MAX_IOREQS; i++)
    {
        if (!ctx->ioreqs[i].native || ctx->ioreqs[i].native->io_Device != io->io_Device)
            continue;
        if (!allocate)
            paula_forget_grant(&ctx->ioreqs[i].paula_grants, mask, key);
        for (int ch = 0; ch < 4; ch++)
        {
            if (!(mask & (1U << ch)))
                continue;
            if (allocate || ctx->ioreqs[i].paula_key[ch] == key)
            {
                ctx->ioreqs[i].paula_key[ch] = 0;
                ctx->ioreqs[i].paula_task[ch] = NULL;
            }
            if (i == owner)
                ctx->ioreqs[i].paula_key[ch] = key;
        }
    }
}

/* A program can collect its replies in another order than the device granted
   the allocations, or never. Save the key of each grant as soon as it is seen,
   on every submission and collection. If several are new, the device does not
   tell which came last. Take the higher precedence, since one free can grant
   only that one over the others. A wrong guess attaches the sound to the wrong
   open, but each open still frees its own keys. */
void m68k_paula_granted(struct M68KEmuContext *ctx, const struct IORequest *io)
{
    for (;;)
    {
        unsigned next = M68KEMU_MAX_IOREQS;

        for (unsigned i = 0; i < M68KEMU_MAX_IOREQS; i++)
        {
            struct IORequest *req = ctx->ioreqs[i].native;

            if (!req || !ctx->ioreqs[i].pending || ctx->ioreqs[i].paula_saved ||
                req->io_Device != io->io_Device || req->io_Command != ADCMD_ALLOCATE ||
                !CheckIO(req))
                continue;
            if (req->io_Error)
            {
                /* It failed or was aborted, so its record is not needed. */
                FreeVec(ctx->ioreqs[i].paula_spare);
                ctx->ioreqs[i].paula_spare = NULL;
                continue;
            }
            if (next == M68KEMU_MAX_IOREQS || req->io_Message.mn_Node.ln_Pri <
                ctx->ioreqs[next].native->io_Message.mn_Node.ln_Pri)
                next = i;
        }
        if (next == M68KEMU_MAX_IOREQS)
            return;
        ctx->ioreqs[next].paula_saved = TRUE;
        paula_allocation(ctx, ctx->ioreqs[next].native,
                         (UWORD)(IPTR)ctx->ioreqs[next].native->io_Unit & DMA_AUDIO, TRUE);
    }
}

/* Before the reply is collected, or while an attachment waits for the port,
   another open can take a channel or a free can end the allocation. The saved
   key tells. A request without a slot has none to compare. */
static UWORD paula_still_allocated(const struct M68KEmuContext *ctx, const struct IORequest *io,
                                   UWORD mask)
{
    unsigned owner = paula_open_slot(ctx, io);

    if (owner < M68KEMU_MAX_IOREQS)
        for (int ch = 0; ch < 4; ch++)
            if (ctx->ioreqs[owner].paula_key[ch] != (UWORD)((const struct IOAudio *)io)->ioa_AllocKey)
                mask &= ~(1U << ch);
    return mask;
}

void m68k_paula_attach(struct M68KEmuContext *ctx, const struct IORequest *io)
{
    const struct IOAudio *ia = (const struct IOAudio *)io;
    UWORD mask = (UWORD)(IPTR)io->io_Unit & DMA_AUDIO;
    unsigned slot = paula_request_slot(ctx, io);

    /* An open has allocated without a submission of its own. */
    if (slot == M68KEMU_MAX_IOREQS || !ctx->ioreqs[slot].paula_saved)
    {
        m68k_paula_granted(ctx, io);
        paula_allocation(ctx, io, mask, TRUE);
    }
    if (slot < M68KEMU_MAX_IOREQS)
        ctx->ioreqs[slot].paula_saved = TRUE;
    if (!paula_still_allocated(ctx, io, mask) || !paula_wait_idle(ctx))
        return;
    struct M68KPaula *p = paula_state(ctx);

    if (!p || !paula_still_allocated(ctx, io, mask))
        return;
    if (p->owned)
        paula_close_owned(ctx, p);
    if (p->trace)
        bug("[m68kemu] paula: audio.device channels %lu key %u\n", (unsigned long)(IPTR)io->io_Unit, ia->ioa_AllocKey);
    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];
        if (!paula_still_allocated(ctx, io, mask & (1U << ch)))
            continue;
        if (c->device != io->io_Device || c->key != (UWORD)ia->ioa_AllocKey ||
            (c->vector_group && c->holder != io))
        {
            paula_withdraw(ctx, c, ch);
            if (c->lock_slot || c->vector_group)
                paula_release_channel(ctx, p, ch, FALSE);
            else if (c->dma)
                paula_stop(ctx, p, c, FALSE);
            /* The flush can release the program lock again. The old holder
               has lost the channel in any case. */
            if (!paula_still_allocated(ctx, io, mask & (1U << ch)))
            {
                paula_release_channel(ctx, p, ch, FALSE);
                continue;
            }
        }
        c->holder = io;
        c->device = io->io_Device;
        c->key = ia->ioa_AllocKey;
        p->mask |= 1U << ch;
        if (c->dma)
            continue;
        c->one = paula_bind_request(p, c->one, ch);
        c->rep = paula_bind_request(p, c->rep, ch);
        c->old = paula_bind_request(p, c->old, ch);
        c->ctl = paula_bind_request(p, c->ctl, ch);
    }
    paula_update_dma(ctx, FALSE);
}

static BOOL paula_pending(struct IOAudio *io)
{
    return io && io->ioa_Request.io_Message.mn_Node.ln_Type && !CheckIO(&io->ioa_Request);
}

static BOOL paula_send(struct M68KEmuContext *ctx, struct M68KPaula *p,
    struct M68KPaulaChan *c, struct IOAudio *io, UWORD cycles)
{
    ULONG length = paula_length(ctx, c);
    struct IORequest *req = &io->ioa_Request;

    if (!length)
        return FALSE;
    paula_reclaim(ctx, p, io);
    req->io_Unit = (struct Unit *)(IPTR)(1U << (c - p->ch));
    req->io_Command = CMD_WRITE;
    /* A repeat that waits behind another write keeps the period and volume
       that the channel has by then, not those of now. */
    req->io_Flags = !cycles && (paula_pending(c->one) || paula_pending(c->old)) ?
        0 : ADIOF_PERVOL;
    io->ioa_Data = ctx->mem + c->lc;
    io->ioa_Length = length;
    io->ioa_Period = m68k_audio_period(c->per ? c->per : 0xFFFF);
    io->ioa_Volume = c->vol;
    io->ioa_Cycles = cycles;
    req->io_Message.mn_Node.ln_Type = 0;
    if (p->trace)
        bug("[m68kemu] paula: unit %lu write %08lx len %lu per %u vol %u cycles %u\n",
            (unsigned long)(IPTR)io->ioa_Request.io_Unit, (unsigned long)c->lc, (unsigned long)io->ioa_Length,
            io->ioa_Period, io->ioa_Volume, cycles);
    /* SendIO resets io_Flags and would discard ADIOF_PERVOL. */
    BeginIO(req);
    return TRUE;
}

static void paula_control(struct M68KEmuContext *ctx, struct M68KPaula *p,
                          struct M68KPaulaChan *c, UWORD cmd)
{
    struct IOAudio *io = c->ctl;
    if (!io) return;
    struct IORequest *req = &io->ioa_Request;

    paula_reclaim(ctx, p, io);
    /* A rejected control can return a zero unit. */
    req->io_Unit = (struct Unit *)(IPTR)(1U << (c - p->ch));
    req->io_Command = cmd;
    req->io_Flags = IOF_QUICK | (cmd == ADCMD_FINISH ? ADIOF_SYNCCYCLE : ADIOF_PERVOL);
    io->ioa_Period = m68k_audio_period(c->per ? c->per : 0xFFFF);
    io->ioa_Volume = c->vol;
    req->io_Message.mn_Node.ln_Type = 0;
    /* BeginIO can block. Keep the port bound through any subsequent WaitIO. */
    paula_port_task(p->port, FindTask(NULL));
    ULONG depth = paula_drop_gil(ctx);
    BeginIO(req);
    if (!(req->io_Flags & IOF_QUICK))
        WaitIO(req);
    paula_restore_gil(ctx, depth);
    paula_end_wait(p);
    if (p->trace)
        bug("[m68kemu] paula: unit %lu cmd %u per %u vol %u -> error %d\n", (unsigned long)(IPTR)io->ioa_Request.io_Unit,
            cmd, io->ioa_Period, io->ioa_Volume, io->ioa_Request.io_Error);
    req->io_Message.mn_Node.ln_Type = 0;
}

/* The registers hold the loop of the next pass. A program can write the same
   one again on every tick, so leave a matching repeat alone. Queue another one
   behind the repeat that plays, and let that end with its current pass. Without
   a control request nothing could end it, so replace it at once. */
static void paula_repeat(struct M68KEmuContext *ctx, struct M68KPaula *p,
                         struct M68KPaulaChan *c)
{
    ULONG length = paula_length(ctx, c);

    if (!length)
        return;
    if (paula_pending(c->rep))
    {
        if (c->rep->ioa_Data == ctx->mem + c->lc && c->rep->ioa_Length == length)
            return;
        if (c->ctl && !paula_pending(c->one) && !paula_pending(c->old))
        {
            struct IOAudio *playing = c->rep;

            c->rep = c->old;
            c->old = playing;
            paula_send(ctx, p, c, c->rep, 0);
            paula_control(ctx, p, c, ADCMD_FINISH);
            return;
        }
    }
    paula_send(ctx, p, c, c->rep, 0);
}

/* End a pass that already published its request. DMACON stops output without
   acknowledging that request. A lost or freed channel withdraws it, including
   a source selected for service but not called yet. The other channels of a
   vector group go on without this one. Its timing ends here, as the flush
   that follows can release the program lock. */
static void paula_leave_group(struct M68KEmuContext *ctx, struct M68KPaula *p, int ch,
                              BOOL dma_stop)
{
    struct M68KPaulaChan *c = &p->ch[ch];
    UWORD request = INTF_AUD0 << ch;

    if (!dma_stop)
        c->word_left = 0;
    if (!c->vector_group && !c->lock_slot)
        return;
    for (int i = 0; i < 4; i++)
        p->ch[i].vector_group &= ~(1U << ch);
    c->vector_group = 0;
    if (!dma_stop)
        paula_withdraw(ctx, &p->ch[ch], ch);
    else if (!(ctx->chipset.intreq & request))
    {
        ctx->chipset.irq_retry &= ~request;
        ctx->chipset.irq[PAULA_IRQ_LEVEL].pending &= ~request;
    }
}

static void paula_stop(struct M68KEmuContext *ctx, struct M68KPaula *p,
                       struct M68KPaulaChan *c, BOOL dma_stop)
{
    paula_leave_group(ctx, p, (int)(c - p->ch), dma_stop);
    if (c->one) paula_reclaim(ctx, p, c->one);
    if (c->rep) paula_reclaim(ctx, p, c->rep);
    if (c->old) paula_reclaim(ctx, p, c->old);
    paula_control(ctx, p, c, CMD_FLUSH);
    c->dma = c->reload = FALSE;
}

/* The allocation of this channel is gone. Its word timing ends with it. */
static void paula_release_channel(struct M68KEmuContext *ctx, struct M68KPaula *p,
                                  int ch, BOOL reset)
{
    struct M68KPaulaChan *c = &p->ch[ch];

    if (c->lock_slot || c->vector_group)
        ctx->chipset.dmacon &= ~(1U << ch);
    paula_withdraw(ctx, c, ch);
    if (reset)
    {
        /* Native FREE already flushed the writes and reset the unit. */
        if (c->one) paula_reclaim(ctx, p, c->one);
        if (c->rep) paula_reclaim(ctx, p, c->rep);
        if (c->old) paula_reclaim(ctx, p, c->old);
    }
    else if (c->dma)
        paula_stop(ctx, p, c, FALSE);
    else
        paula_leave_group(ctx, p, ch, FALSE);
    if (c->one) FreeMem(c->one, sizeof(struct IOAudio));
    if (c->rep) FreeMem(c->rep, sizeof(struct IOAudio));
    if (c->old) FreeMem(c->old, sizeof(struct IOAudio));
    if (c->ctl) FreeMem(c->ctl, sizeof(struct IOAudio));
    /* LC, LEN (including its validity), PER and VOL are chip registers. */
    c->one = c->rep = c->old = c->ctl = NULL;
    c->holder = NULL;
    c->device = NULL;
    c->key = c->lock_slot = c->vector_group = 0;
    c->dma = c->reload = c->one_pass = FALSE;
    c->word_left = 0;
    p->mask &= ~(1U << ch);
}

/* Close and deletion follow the request even if its fields were reused.
   The heir is the original open of a deleted copy. It takes over the channels
   whose keys it still keeps, and they play on. */
void m68k_paula_detach(struct M68KEmuContext *ctx, const struct IORequest *io,
                       const struct IORequest *heir)
{
    unsigned open;

    if (!paula_wait_idle(ctx))
        return;
    struct M68KPaula *p = ctx->chipset.paula;
    if (!paula_holds(p, io))
        return;
    open = heir ? paula_open_slot(ctx, heir) : M68KEMU_MAX_IOREQS;
    for (int ch = 0; ch < 4; ch++)
    {
        if (p->ch[ch].holder != io)
            continue;
        if (open < M68KEMU_MAX_IOREQS && ctx->ioreqs[open].paula_key[ch] == p->ch[ch].key)
            p->ch[ch].holder = heir;
        else
            paula_release_channel(ctx, p, ch, FALSE);
    }
    if (!p->mask)
        m68k_paula_free(ctx);
}

static UWORD paula_free_channels(const struct M68KPaula *p, const struct IORequest *io)
{
    UWORD channels = 0;

    if (!p || p->owned)
        return 0;
    for (int ch = 0; ch < 4; ch++)
    {
        const struct M68KPaulaChan *c = &p->ch[ch];
        if (c->holder && ((IPTR)io->io_Unit & (1U << ch)) && c->device == io->io_Device &&
            c->key == (UWORD)((const struct IOAudio *)io)->ioa_AllocKey)
            channels |= 1U << ch;
    }
    return channels;
}

/* The port owner may start a pass and dispatch its interrupt as soon as it
   resumes. Wait before sending ADCMD_FREE so that it does not resume on a
   voice we just freed. */
BOOL m68k_paula_wait_free(struct M68KEmuContext *ctx, const struct IORequest *io)
{
    return !paula_free_channels(ctx->chipset.paula, io) || paula_wait_idle(ctx);
}

/* Native BeginIO waits for the worker to reset the owned subset. Read
   the allocation again after the pre-submit wait, using the returned mask. */
void m68k_paula_release(struct M68KEmuContext *ctx, const struct IORequest *io)
{
    struct M68KPaula *p = ctx->chipset.paula;
    UWORD freed = paula_free_channels(p, io);

    if (io->io_Error && io->io_Error != ADIOERR_NOALLOCATION)
        return;
    paula_allocation(ctx, io, (UWORD)(IPTR)io->io_Unit, FALSE);
    if (!freed)
        return;
    /* Withdraw every pending source before any reclaim can drop the lock.
       The device has already reset these channels. Do not flush them again. */
    for (int ch = 0; ch < 4; ch++)
        if (freed & (1U << ch))
        {
            if (p->ch[ch].lock_slot || p->ch[ch].vector_group)
                ctx->chipset.dmacon &= ~(1U << ch);
            paula_leave_group(ctx, p, ch, FALSE);
            paula_withdraw(ctx, &p->ch[ch], ch);
        }
    for (int ch = 0; ch < 4; ch++)
        if (freed & (1U << ch))
            paula_release_channel(ctx, p, ch, TRUE);
    if (!p->mask)
        m68k_paula_free(ctx);
}

/* Free the outstanding allocations of an open under each key it was granted.
   A task selects only the channels it locked. A stopped runner must finish
   retirement before its memory is returned, so wait out a port owner first,
   then select from the live registrations. On final close all holders have
   already detached and the copies have drained. A key that another open was
   granted too then stays with that open, also in the request: native close
   frees every unit with the request's current key. */
BOOL m68k_paula_retire(struct M68KEmuContext *ctx, unsigned slot, const struct Task *task)
{
    struct IOAudio *audio = (struct IOAudio *)ctx->ioreqs[slot].native;
    struct M68KPaulaGrant **grants = &ctx->ioreqs[slot].paula_grants, *grant;

    if (task)
        paula_wait_port(ctx, TRUE);
    for (unsigned i = 0; !task && i < M68KEMU_MAX_IOREQS; i++)
    {
        if (i == slot || !ctx->ioreqs[i].native ||
            ctx->ioreqs[i].native->io_Device != audio->ioa_Request.io_Device)
            continue;
        for (grant = ctx->ioreqs[i].paula_grants; grant; grant = grant->next)
        {
            paula_forget_grant(grants, grant->mask, grant->key);
            if ((UWORD)audio->ioa_AllocKey == grant->key)
                audio->ioa_AllocKey = 0;
        }
    }
    grant = *grants;
    while (grant)
    {
        struct IOAudio free_io;
        UWORD mask = grant->mask, key = grant->key;

        for (int ch = 0; task && ch < 4; ch++)
            if (ctx->ioreqs[slot].paula_task[ch] != task || ctx->ioreqs[slot].paula_key[ch] != key)
                mask &= ~(1U << ch);
        if (!mask)
        {
            grant = grant->next;
            continue;
        }
        if (paula_free_key(&free_io, audio->ioa_Request.io_Device, mask, key))
        {
            if (!task)
                return FALSE;
            /* Even on a rejected FREE, retire the reads. The open keeps
               the key for a later close. */
            struct M68KPaula *p = ctx->chipset.paula;
            for (int i = 0; i < 4; i++)
                if (mask & (1U << i))
                {
                    if (p && p->ch[i].holder && p->ch[i].device == free_io.ioa_Request.io_Device &&
                        p->ch[i].key == key)
                        paula_release_channel(ctx, p, i, FALSE);
                    ctx->ioreqs[slot].paula_task[i] = NULL;
                }
            if (p && !p->owned && !p->mask)
                m68k_paula_free(ctx);
            grant = *grants;
            continue;
        }
        /* Missing units on NOALLOCATION no longer belong to this key. */
        free_io.ioa_Request.io_Unit = (struct Unit *)(IPTR)mask;
        m68k_paula_release(ctx, &free_io.ioa_Request);
        /* The release can let another task change the list. */
        grant = *grants;
    }
    return TRUE;
}

/* audio.device plays shorter periods as 124. */
static ULONG paula_dma_period(UWORD per)
{
    if (!per)
        return 65536;
    return per < 124 ? 124 : per;
}

/* Keep fractions of a native E tick. One tick advances PAULA_CLOCK units,
   one colour clock lasts freq units and a word takes two periods. */
static UQUAD paula_word_time(const struct M68KPaulaChan *c, ULONG freq)
{
    return 2ULL * paula_dma_period(c->per) * freq;
}

/* One pass over a buffer of that many bytes, in the same units. The longest
   buffer at the longest period fits below 2 GHz. */
static UQUAD paula_pass_time(const struct M68KPaulaChan *c, ULONG length, ULONG freq)
{
    return (UQUAD)length * paula_dma_period(c->per) * freq;
}

static UWORD paula_channels(UWORD dmacon)
{
    return (dmacon & DMA_MASTER) ? dmacon & DMA_AUDIO : 0;
}

static BOOL paula_write_failed(struct IOAudio *io)
{
    return io && io->ioa_Request.io_Message.mn_Node.ln_Type &&
        CheckIO(&io->ioa_Request) && io->ioa_Request.io_Error;
}

static BOOL paula_write_active(struct IOAudio *io)
{
    return io && io->ioa_Request.io_Message.mn_Node.ln_Type && !paula_write_failed(io);
}

/* The repeat once it has been sent, else the first pass. */
static struct IOAudio *paula_last_write(const struct M68KPaulaChan *c)
{
    return c->rep && c->rep->ioa_Request.io_Message.mn_Node.ln_Type ? c->rep : c->one;
}

/* Snapshot all falling edges before reclaiming any native write. A flush
   can release the program lock and let another task read INTREQR. */
static void paula_dma_edges(struct M68KEmuContext *ctx, UWORD old)
{
    struct M68KPaula *p = ctx->chipset.paula;
    UWORD active = paula_channels(ctx->chipset.dmacon);
    UWORD changed = paula_channels(old) ^ active;
    UQUAD now = 0;
    ULONG freq = 0;

    if (!p || !changed)
        return;
    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];
        UWORD bit = 1U << ch;

        if (!(changed & bit))
            continue;
        if (active & bit)
        {
            c->word_left = 0;
            continue;
        }
        /* An attached channel can have DMA selected but no valid buffer.
           A channel awaiting a new pass or a timed one is still playing. */
        if (!c->dma || !(c->reload || c->word_left || paula_write_active(c->one) ||
                         paula_write_active(c->rep)))
            continue;
        if (!freq)
            now = chipset_eclock_now(ctx, &freq);
        c->word_last_e = now;
        c->word_left = paula_word_time(c, freq);
    }
    if (freq)
        m68k_chipset_wake_waiters(ctx);
}

/* Without DMA at most two word ends can matter between observations. The
   first requests an interrupt if clear, the next sees it pending and stops.
   A repeat inside the device reports nothing, so the ends of its passes are
   timed as well. They go on whether or not the request is still set. */
static ULONG paula_sync_words(struct M68KEmuContext *ctx, UWORD wait_mask)
{
    struct M68KChipset *chip = &ctx->chipset;
    struct M68KPaula *p = chip->paula;
    UQUAD now = 0;
    ULONG freq = 0, us = 0xFFFFFFFFu;
    UWORD old = chip->intreq;

    if (!p)
        return us;
    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];
        UWORD bit = INTF_AUD0 << ch;
        UQUAD elapsed;

        if (!c->word_left)
            continue;
        if (!freq)
            now = chipset_eclock_now(ctx, &freq);
        elapsed = now - c->word_last_e;
        c->word_last_e = now;
        /* Bound the product for long gaps. It still covers any two words. */
        if (elapsed > ~0ULL / PAULA_CLOCK)
            elapsed = ~0ULL / PAULA_CLOCK;
        elapsed *= PAULA_CLOCK;
        if (paula_channels(chip->dmacon) & (1U << ch))
        {
            /* The error can be here before a poll collects it. */
            if (paula_write_failed(paula_last_write(c)))
            {
                c->word_left = 0;
                continue;
            }
            if (elapsed >= c->word_left)
            {
                /* This pass was sent and has ended, whatever the registers
                   hold by now. The repeat that was sent plays next. */
                ULONG length = paula_write_active(c->rep) ? c->rep->ioa_Length :
                    paula_length(ctx, c);

                chip->intreq |= bit;
                elapsed -= c->word_left;
                c->word_left = paula_pass_time(c, length, freq);
                if (!c->word_left)
                    continue;
                elapsed %= c->word_left;
            }
            c->word_left -= elapsed;
        }
        else
        {
            if (elapsed >= c->word_left && !(chip->intreq & bit))
            {
                elapsed -= c->word_left;
                chip->intreq |= bit;
                c->word_left = paula_word_time(c, freq);
            }
            c->word_left = elapsed >= c->word_left ? 0 : c->word_left - elapsed;
        }
        if (c->word_left && (wait_mask & bit))
        {
            UQUAD ticks = (c->word_left + PAULA_CLOCK - 1) / PAULA_CLOCK;
            ULONG left = (ticks * 1000000ULL + freq - 1) / freq;
            if (left < us)
                us = left;
        }
    }
    if (chip->intreq & ~old)
        m68k_chipset_wake_waiters(ctx);
    return us;
}

static BOOL paula_locked(struct M68KEmuContext *ctx, const struct M68KPaula *p, int ch,
                         unsigned i)
{
    struct IORequest *io = ctx->ioreqs[i].native;
    const struct M68KPaulaChan *c = &p->ch[ch];

    return io && ctx->ioreqs[i].queued &&
        io->io_Device == c->device && io->io_Command == ADCMD_LOCK && !CheckIO(io) &&
        ((IPTR)io->io_Unit & (1U << ch)) &&
        (UWORD)((const struct IOAudio *)io)->ioa_AllocKey == c->key;
}

/* Remember the slot, not a pointer to a copy the program may delete. */
static unsigned paula_lock_slot(struct M68KEmuContext *ctx, const struct M68KPaula *p, int ch)
{
    for (unsigned i = 0; i < M68KEMU_MAX_IOREQS; i++)
    {
        if (!paula_locked(ctx, p, ch, i))
            continue;
        /* The program can issue the lock through a different request
           from the one that allocated this unit. Follow the saved key. */
        for (unsigned j = 0; j < M68KEMU_MAX_IOREQS; j++)
            if (ctx->ioreqs[j].paula_key[ch] == p->ch[ch].key &&
                ctx->ioreqs[j].native && ctx->ioreqs[j].native->io_Device == p->ch[ch].device)
            {
                ctx->ioreqs[j].paula_task[ch] = ctx->ioreqs[i].submitter;
                break;
            }
        return i + 1;
    }
    return 0;
}

/* Choose how the locked channels that this DMA start turns on will play. A
   handler that sets the next buffer needs an interrupt for each pass. One
   enabled source is enough for the channels that start under the same key,
   as a player can update them all from the first. The source of a channel
   that already plays in passes counts too. With every source masked no
   handler follows the passes, and the buffer must repeat in the device
   without a gap. The program can still poll INTREQR, so its requests are
   timed. INTEN can still be off here. */
static void paula_lock_starts(struct M68KEmuContext *ctx, struct M68KPaula *p, UWORD active)
{
    UWORD locked = 0;

    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];

        if (!(active & (1U << ch)) || c->dma || !c->have_length || !c->holder)
            continue;
        c->lock_slot = paula_lock_slot(ctx, p, ch);
        c->one_pass = FALSE;
        if (c->lock_slot)
            locked |= 1U << ch;
    }
    for (int ch = 0; ch < 4; ch++)
    {
        const struct M68KPaulaChan *c = &p->ch[ch];

        if (!(ctx->chipset.intena & (INTF_AUD0 << ch)) ||
            !((locked & (1U << ch)) || (c->dma && c->one_pass)))
            continue;
        for (int i = 0; i < 4; i++)
            if ((locked & (1U << i)) && p->ch[i].device == c->device && p->ch[i].key == c->key)
                p->ch[i].one_pass = TRUE;
    }
}

static void paula_check_allocation(struct M68KEmuContext *ctx, struct M68KPaula *p, UWORD active)
{
    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];
        UWORD bit = 1U << ch;

        if (!(active & bit) || (p->mask & bit) || !paula_length(ctx, c))
            continue;
        /* Taking a channel flushes its writes with the same error as AbortIO. */
        if (c->one->ioa_Request.io_Error == IOERR_ABORTED && c->ctl)
        {
            paula_control(ctx, p, c, CMD_READ);
            if (!c->ctl->ioa_Request.io_Error)
            {
                p->mask |= bit;
                continue;
            }
        }

        /* The private open covers all channels. Drain it before starting over. */
        paula_close_owned(ctx, p);
        return;
    }
}

static UWORD paula_group_members(const struct M68KPaula *p, int ch, UWORD unlocked)
{
    const struct M68KPaulaChan *c = &p->ch[ch];
    UWORD group = 0;

    for (int i = 0; i < 4; i++)
    {
        const struct M68KPaulaChan *peer = &p->ch[i];
        if ((unlocked & (1U << i)) && peer->holder == c->holder &&
            peer->device == c->device && peer->key == c->key)
            group |= 1U << i;
    }
    return group;
}

/* Only a new DMA start can join a vector group. A pending lock takes
   precedence even when the program installed a vector for that channel.
   A program can start DMA with INTEN off and take the first request when
   it turns INTEN on. */
static UWORD paula_prepare_starts(struct M68KEmuContext *ctx, struct M68KPaula *p,
                                  UWORD active, BOOL dma_write)
{
    UWORD unlocked = 0, groups = 0;

    paula_lock_starts(ctx, p, active);
    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];
        if (!(active & (1U << ch)) || c->dma || !c->have_length || !c->one || !c->holder)
            continue;
        if (!c->lock_slot && dma_write && paula_length(ctx, c))
            unlocked |= 1U << ch;
    }
    for (int ch = 0; ch < 4; ch++)
    {
        if (!(unlocked & (1U << ch)) || !(ctx->chipset.intena & (INTF_AUD0 << ch)) ||
            !ctx->chipset.vectors[INTB_AUD0 + ch].owner)
            continue;
        UWORD group = paula_group_members(p, ch, unlocked);
        for (int i = 0; i < 4; i++)
            if (group & (1U << i))
                p->ch[i].vector_group = group;
        unlocked &= ~group;
        groups |= group;
    }
    return groups;
}

/* A takeover can flush an unlocked write. Confirm an ambiguous abort
   with the channel's key. */
static BOOL paula_key_lost(struct M68KEmuContext *ctx, struct M68KPaula *p,
                           struct M68KPaulaChan *c, BYTE error)
{
    if (error == IOERR_ABORTED && !c->lock_slot && c->ctl)
    {
        paula_control(ctx, p, c, CMD_READ);
        error = c->ctl->ioa_Request.io_Error;
    }
    return error == ADIOERR_NOALLOCATION || error == ADIOERR_CHANNELSTOLEN;
}

static void paula_pass_error(struct M68KEmuContext *ctx, struct M68KPaula *p, int ch)
{
    struct M68KPaulaChan *c = &p->ch[ch];
    BYTE error = c->one->ioa_Request.io_Error;

    paula_leave_group(ctx, p, ch, FALSE);
    c->dma = c->reload = FALSE;
    ctx->chipset.dmacon &= ~(1U << ch);
    if (paula_key_lost(ctx, p, c, error))
        paula_release_channel(ctx, p, ch, FALSE);
}

static void paula_request(struct M68KEmuContext *ctx, UWORD requests)
{
    if (!requests)
        return;
    ctx->chipset.intreq |= requests;
    if (ctx->chipset.irq_active & (1U << PAULA_IRQ_LEVEL))
        ctx->chipset.paula_hold |= requests;
    m68k_chipset_wake_waiters(ctx);
}

/* Play the current registers of each channel once. Nothing here depends on
   what makes these channels run one pass at a time. */
static void paula_start_pass(struct M68KEmuContext *ctx, struct M68KPaula *p, UWORD channels)
{
    UWORD requests = 0;

    /* Snapshot every LC and LEN before publishing any request. */
    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];
        if (!(channels & (1U << ch)))
            continue;
        c->reload = FALSE;
        c->dma = paula_send(ctx, p, c, c->one, 1);
        if (!c->dma && c->vector_group)
        {
            ctx->chipset.dmacon &= ~(1U << ch);
            paula_leave_group(ctx, p, ch, FALSE);
        }
        if (!c->dma)
            continue;
        if (CheckIO(&c->one->ioa_Request) && c->one->ioa_Request.io_Error)
        {
            paula_reclaim(ctx, p, c->one);
            paula_pass_error(ctx, p, ch);
        }
        else
            requests |= INTF_AUD0 << ch;
    }
    paula_request(ctx, requests);
}

/* INTENA only decides whether a request interrupts. A program that keeps the
   sources of its lock masked still waits in INTREQR for the start before it
   writes the registers of the repeat, and can wait there for later passes.
   A buffer that cannot play has no start and no end. */
static void paula_time_repeat(struct M68KEmuContext *ctx, struct M68KPaulaChan *c, int ch)
{
    ULONG freq;

    /* The private allocation has no lock and no repeat request. */
    if (!c->lock_slot || !paula_length(ctx, c) || !paula_write_active(paula_last_write(c)))
        return;
    c->word_last_e = chipset_eclock_now(ctx, &freq);
    c->word_left = paula_pass_time(c, paula_last_write(c)->ioa_Length, freq);
    paula_request(ctx, INTF_AUD0 << ch);
}

/* Locked channels without passes that have not queued a repeat yet. */
static UWORD paula_lock_undecided(struct M68KEmuContext *ctx, const struct M68KPaula *p)
{
    UWORD channels = 0;

    for (int ch = 0; p && ch < 4; ch++)
    {
        const struct M68KPaulaChan *c = &p->ch[ch];

        if (c->dma && c->lock_slot && !c->one_pass && paula_write_active(c->one) &&
            !paula_write_active(c->rep) && paula_locked(ctx, p, ch, c->lock_slot - 1))
            channels |= 1U << ch;
    }
    return channels;
}

/* A program can enable its source just after the DMA start. The channels of
   that key can still go over to passes until a repeat is queued. As at the
   start, the source of a channel already in passes counts too. A request
   that is still set belongs to the first pass, and nothing sets it again if
   the program has cleared it. */
static void paula_lock_enable(struct M68KEmuContext *ctx, UWORD sources)
{
    UWORD undecided, requests = 0;

    if (!(sources & irq_level_mask[PAULA_IRQ_LEVEL]) ||
        !paula_lock_undecided(ctx, ctx->chipset.paula) || !paula_wait_idle(ctx))
        return;
    struct M68KPaula *p = ctx->chipset.paula;
    undecided = paula_lock_undecided(ctx, p);
    sources &= ctx->chipset.intena;
    for (int ch = 0; undecided && ch < 4; ch++)
    {
        const struct M68KPaulaChan *c = &p->ch[ch];

        if (!(sources & (INTF_AUD0 << ch)) ||
            !((undecided & (1U << ch)) || (c->dma && c->one_pass)))
            continue;
        for (int i = 0; i < 4; i++)
        {
            struct M68KPaulaChan *peer = &p->ch[i];

            if (!(undecided & (1U << i)) || peer->device != c->device || peer->key != c->key)
                continue;
            peer->one_pass = TRUE;
            peer->word_left = 0;
            requests |= ctx->chipset.intreq & (INTF_AUD0 << i);
        }
    }
    paula_request(ctx, requests);
}

static void paula_update_dma(struct M68KEmuContext *ctx, BOOL dma_write)
{
    struct M68KPaula *p = ctx->chipset.paula;
    UWORD active = paula_channels(ctx->chipset.dmacon);

    if (!p)
        return;
    p->trace = ctx->trace_calls;
    if (p->owned && (active & ~p->mask))
        paula_check_allocation(ctx, p, active);
    if (!p->owned && !p->mask)
    {
        for (int ch = 0; ch < 4; ch++)
        {
            if ((active & (1 << ch)) && paula_length(ctx, &p->ch[ch]))
            {
                paula_open(p);
                break;
            }
        }
        if (!p->owned)
            return;
    }

    active &= p->mask;
    UWORD group = paula_prepare_starts(ctx, p, active, dma_write);
    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];
        BOOL enabled = (active & (1 << ch)) && c->have_length;

        if (enabled == c->dma || (group & (1U << ch)))
            continue;
        if (!enabled)
        {
            paula_stop(ctx, p, c, dma_write);
            continue;
        }
        if (p->owned)
        {
            if (!paula_length(ctx, c))
                continue;
            c->one = paula_bind_request(p, c->one, ch);
            c->ctl = paula_bind_request(p, c->ctl, ch);
        }
        if (!c->one)
            continue;
        if (c->one_pass)
            paula_start_pass(ctx, p, 1U << ch);
        else if (p->owned || (c->rep && c->old))
        {
            c->dma = TRUE;
            if (paula_send(ctx, p, c, c->one, 1) && p->owned)
                m68k_chipset_wake_waiters(ctx);
            paula_time_repeat(ctx, c, ch);
        }
    }
    if (group)
        paula_start_pass(ctx, p, group);
    if (!p->owned && !p->mask)
        m68k_paula_free(ctx);
}

/* A level 4 handler may still be writing the registers of the next pass. Wait
   for an enabled request to be served and for its handler to return, even
   after it cleared the request. */
static UWORD paula_reload_hold(const struct M68KChipset *chip)
{
    UWORD hold = irq_enabled_pending(chip);
    if (chip->irq_active & (1U << PAULA_IRQ_LEVEL))
        hold |= chip->paula_hold;
    return hold;
}

static void paula_poll_pass(struct M68KEmuContext *ctx, struct M68KPaula *p, int ch)
{
    struct M68KPaulaChan *c = &p->ch[ch];
    struct IORequest *io = &c->one->ioa_Request;

    if (!c->reload)
    {
        if (!CheckIO(io))
            return;
        paula_reclaim(ctx, p, c->one);
        if (io->io_Error)
        {
            paula_pass_error(ctx, p, ch);
            return;
        }
        c->reload = TRUE;
    }
    if (paula_reload_hold(&ctx->chipset) & (INTF_AUD0 << ch))
        return;
    paula_start_pass(ctx, p, 1U << ch);
}

static BOOL paula_write_lost(struct M68KEmuContext *ctx, struct M68KPaula *p,
                             struct M68KPaulaChan *c, struct IOAudio *audio)
{
    struct IORequest *io = &audio->ioa_Request;

    if (!io->io_Message.mn_Node.ln_Type || !CheckIO(io) || !io->io_Error)
        return FALSE;
    paula_reclaim(ctx, p, audio);
    /* Nothing plays after a refused write, so no pass of it can end. */
    if (!paula_write_active(c->rep))
        c->word_left = 0;
    return paula_key_lost(ctx, p, c, io->io_Error);
}

static void paula_poll_group(struct M68KEmuContext *ctx, struct M68KPaula *p, UWORD group)
{
    UWORD ready = 0;

    /* Drain replies even while another voice is still playing or the
       handler is updating the next set of registers. */
    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];
        if (!(group & (1U << ch)))
            continue;
        if (!c->reload && CheckIO(&c->one->ioa_Request))
        {
            paula_reclaim(ctx, p, c->one);
            if (c->one->ioa_Request.io_Error)
            {
                paula_pass_error(ctx, p, ch);
                continue;
            }
            c->reload = TRUE;
        }
        if (c->reload)
            ready |= 1U << ch;
    }
    /* Protect the registers of the group being serviced. A handler can
       poll INTREQR waiting for a different allocation to finish its pass.
       Hold that group too once it publishes, even after acknowledgement. */
    if (ready == group && !(paula_reload_hold(&ctx->chipset) & (group << INTB_AUD0)))
        paula_start_pass(ctx, p, group);
}

static void paula_poll(struct M68KEmuContext *ctx)
{
    struct M68KChipset *chip = &ctx->chipset;
    struct M68KPaula *p = chip->paula;

    paula_sync_words(ctx, 0);
    if (!p || (!p->owned && !p->mask) || p->port->mp_SigTask)
        return;
    if (!p->owned)
    {
        UWORD polled = 0;

        for (int ch = 0; ch < 4; ch++)
        {
            struct M68KPaulaChan *c = &p->ch[ch];

            if (!c->dma || (polled & (1U << ch)))
                continue;
            if (c->vector_group)
            {
                polled |= c->vector_group;
                paula_poll_group(ctx, p, c->vector_group);
            }
            /* Leave the lock reply on the program's port, including a theft notice. */
            else if (c->lock_slot && !paula_locked(ctx, p, ch, c->lock_slot - 1))
                paula_release_channel(ctx, p, ch, FALSE);
            else if (c->one_pass)
                paula_poll_pass(ctx, p, ch);
            else if (paula_write_lost(ctx, p, c, c->one) ||
                     paula_write_lost(ctx, p, c, c->rep))
                paula_release_channel(ctx, p, ch, FALSE);
        }
        if (!p->mask)
            m68k_paula_free(ctx);
        return;
    }
    for (int ch = 0; ch < 4; ch++)
    {
        struct M68KPaulaChan *c = &p->ch[ch];
        struct IORequest *io;
        UWORD bit = INTF_AUD0 << ch;

        if (!c->dma)
            continue;
        if (c->reload)
        {
            /* The level 4 handler may be writing the next LC and LEN.
               Give it the CPU before taking a new snapshot of them. */
            if ((chip->irq_active & (1U << PAULA_IRQ_LEVEL)) ||
                (irq_enabled_pending(chip) & bit))
                continue;
            c->reload = FALSE;
            c->dma = paula_send(ctx, p, c, c->one, 1);
            continue;
        }

        io = &c->one->ioa_Request;
        if (!io->io_Message.mn_Node.ln_Type || !CheckIO(io))
            continue;
        paula_reclaim(ctx, p, c->one);
        if (io->io_Error)
        {
            /* Only a new channel enable may restart a failed write. */
            c->dma = FALSE;
            chip->dmacon &= ~(1U << ch);
            if (io->io_Error == ADIOERR_NOALLOCATION || io->io_Error == IOERR_ABORTED)
                p->mask &= ~(1U << ch);
            continue;
        }
        chip->intreq |= bit;
        c->reload = TRUE;
    }
}

static UWORD paula_wait_sources(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    UWORD mask = ctx->chipset.intena & irq_level_mask[PAULA_IRQ_LEVEL];

    if (!(ctx->chipset.intena & INTF_INTEN) || !mask ||
        !wait_owns_level(ctx, PAULA_IRQ_LEVEL, vbr, ipl))
        return 0;
    return irq_owned(&ctx->chipset, mask);
}

static UWORD paula_wait_pending(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    /* A program can set INTREQ without opening audio.device. */
    UWORD pending = ctx->chipset.intreq & irq_level_mask[PAULA_IRQ_LEVEL];

    return pending ? pending & paula_wait_sources(ctx, vbr, ipl) : 0;
}

static UWORD blit_wait_pending(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    UWORD pending = irq_owned(&ctx->chipset, irq_pending(ctx) & INTF_BLIT);

    return pending && wait_owns_level(ctx, 3, vbr, ipl) ? pending : 0;
}

static BOOL vbl_wait_owns(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    const struct M68KChipset *chip = &ctx->chipset;
    const struct M68KIntVector *vector = &chip->vectors[INTB_VERTB];
    UWORD enable = INTF_INTEN | INTF_VERTB;

    return (vector->owner || vector->servers) && (chip->intena & enable) == enable &&
        wait_owns_level(ctx, 3, vbr, ipl);
}

static ULONG vbl_wait_us(struct M68KEmuContext *ctx)
{
    struct M68KChipset *chip = &ctx->chipset;

    if (chip->intreq & INTF_VERTB)
        return (chip->irq_retry & INTF_VERTB) ? PAULA_WAIT_US : 0;
    UQUAD now = vbl_clock(chip);
    if (!chip->vbl_timerio)
        return 0xFFFFFFFFu;
    UQUAD elapsed = now - chip->vbl_last;
    ULONG period = vbl_period(chip);
    if (elapsed >= period)
        return 0;
    ULONG freq = chip->vbl_efreq;
    return ((period - elapsed) * 1000000ULL + freq - 1) / freq;
}

unsigned m68k_chipset_wait_irq(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    irq_retry_pending(&ctx->chipset);
    return m68k_chipset_wait_irq_next(ctx, vbr, ipl);
}

/* The sources a waiting program can be interrupted by: enabled, with a
   handler of the program, on a level whose vector is Exec's. */
static UWORD wait_armed(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    const struct M68KChipset *chip = &ctx->chipset;
    UWORD armed = 0, owned = 0;

    if (m68k_irqs_disabled(ctx) || !(chip->intena & INTF_INTEN))
        return 0;
    for (unsigned level = 1; level <= M68KEMU_IRQ_LEVELS; level++)
        if (wait_owns_level(ctx, level, vbr, ipl))
            armed |= chip->intena & irq_level_mask[level];
    /* a CIA of a library's chips requests for the resource's vectors too */
    for (int c = 0; ctx->chips && c < 2; c++)
        if ((armed & cia_irq_bit[c]) && cia_has_vector(&chip->cia[c]))
            owned |= cia_irq_bit[c];
    return owned | irq_owned(chip, armed);
}

/* Chips that keep the program's time go through the time the program
   slept, and stop where one of the armed sources requests: its handlers
   run there, on the waiting task, before the rest of that time passes. */
static unsigned timed_wait_irq(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    const struct M68KChipsetBus *bus = m68k_chipset_bus(ctx);
    UWORD armed;

    if (!bus->idle)
        return 0;
    armed = wait_armed(ctx, vbr, ipl);
    do
    {
        UWORD pending = irq_eligible(ctx) & armed;
        unsigned level;

        if (ctx->chips && (pending & (INTF_PORTS | INTF_EXTER)))
        {
            /* what the resource's server read for no vector is only acknowledged */
            UWORD unowned;

            cia_chip_serve(ctx, pending);
            unowned = pending & (INTF_PORTS | INTF_EXTER) & ~irq_owned(&ctx->chipset, pending);
            if (unowned)
            {
                irq_ack(ctx, unowned);
                pending &= ~unowned;
            }
        }
        level = custom_irq_level(pending);
        if (level)
        {
            if (irq_deferred(ctx))
                return 0;
            irq_start(ctx, level, pending & irq_level_mask[level]);
            return level;
        }
    } while (bus->idle(ctx, armed));
    return 0;
}

unsigned m68k_chipset_wait_irq_next(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    if (!m68k_chipset_bus(ctx)->parked)
        return timed_wait_irq(ctx, vbr, ipl);
    cia_sync(ctx);
    if (vbl_wait_owns(ctx, vbr, ipl))
        poll_vblank(ctx);
    paula_poll(ctx);
    for (unsigned level = 6; level >= 2; level--)
    {
        UWORD pending = 0;
        if (level == PAULA_IRQ_LEVEL)
            pending = paula_wait_pending(ctx, vbr, ipl);
        else if (level == 3)
        {
            pending = blit_wait_pending(ctx, vbr, ipl);
            /* Paula can release the program lock while it is polled. */
            if (vbl_wait_owns(ctx, vbr, ipl))
                pending |= irq_pending(ctx) & INTF_VERTB;
        }
        else if (level == 2 || level == 6)
        {
            int c = level == 6;
            pending = irq_pending(ctx) & cia_irq_bit[c];
            pending = cia_wait_owns(ctx, c, vbr, ipl) ? irq_owned(&ctx->chipset, pending) : 0;
        }
        pending &= ~ctx->chipset.irq_retry;
        if (pending)
        {
            if (irq_deferred(ctx))
                return 0;
            irq_start(ctx, level, pending);
            return level;
        }
    }
    return 0;
}

/* TRUE when an armed source has a program handler that m68k_chipset_wait_irq()
   could start during a wait. m68k_chipset_wait_us() does not answer that: its
   deadline also covers polling for private audio and CIA requests that no
   handler of the program takes. Only looks; it starts no clock. */
BOOL m68k_chipset_wait_source(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    const struct M68KChipset *chip = &ctx->chipset;
    const struct M68KPaula *p = chip->paula;

    if (!m68k_chipset_bus(ctx)->parked)
        return m68k_chipset_bus(ctx)->idle && wait_armed(ctx, vbr, ipl);
    if (m68k_irqs_disabled(ctx) || !(chip->intena & INTF_INTEN))
        return FALSE;
    if (vbl_wait_owns(ctx, vbr, ipl) || blit_wait_pending(ctx, vbr, ipl) ||
        paula_wait_pending(ctx, vbr, ipl))
        return TRUE;
    for (int c = 0; c < 2; c++)
    {
        const struct M68KCia *cia = &chip->cia[c];
        const struct M68KIntVector *v = &chip->vectors[c ? INTB_EXTER : INTB_PORTS];
        UWORD bit = cia_irq_bit[c];

        if (!cia_wait_owns(ctx, c, vbr, ipl))
            continue;
        if ((chip->intreq & bit) && (v->owner || v->servers))
            return TRUE;
        for (unsigned k = 0; k < 5; k++)
        {
            if (!(cia->icr_enable & (1U << k)) || !cia_has_client(ctx, c, k))
                continue;
            if (((chip->cia_requests & bit) && (cia->icr_pending & (1U << k))) ||
                (k < 2 && cia_timer_deadline(cia, k)))
                return TRUE;
        }
    }
    if (p)
    {
        UWORD audio = paula_wait_sources(ctx, vbr, ipl);

        for (int ch = 0; ch < 4; ch++)
        {
            const struct M68KPaulaChan *c = &p->ch[ch];

            if (!(audio & (INTF_AUD0 << ch)))
                continue;
            /* A stopped channel still has word ends to come. On the
               program's own allocation, playback in passes or in a vector
               group requests too. */
            if (c->word_left || ((p->owned || c->one_pass || c->vector_group) && c->dma &&
                (c->reload || c->one->ioa_Request.io_Message.mn_Node.ln_Type)))
                return TRUE;
        }
    }
    return FALSE;
}

ULONG m68k_chipset_wait_us(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    /* Chips that keep the program's time say themselves when they are due. */
    if (!m68k_chipset_bus(ctx)->parked)
    {
        const struct M68KChipsetBus *bus = m68k_chipset_bus(ctx);
        UWORD armed;

        if (!bus->sleep_us)
            return 0xFFFFFFFFu;
        armed = wait_armed(ctx, vbr, ipl);
        return (irq_eligible(ctx) & armed) ? 0 : bus->sleep_us(ctx, armed);
    }

    const struct M68KPaula *p = ctx->chipset.paula;
    UWORD pending = blit_wait_pending(ctx, vbr, ipl);
    ULONG us = cia_next_us(ctx, vbr, ipl, &pending);

    if (p)
    {
        ULONG audio_us = paula_sync_words(ctx, paula_wait_sources(ctx, vbr, ipl));
        if (audio_us < us)
            us = audio_us;
    }
    if (vbl_wait_owns(ctx, vbr, ipl))
    {
        ULONG vbl_us = vbl_wait_us(ctx);
        if (vbl_us < us)
            us = vbl_us;
    }
    pending |= paula_wait_pending(ctx, vbr, ipl);
    if (pending & ~ctx->chipset.irq_retry)
        us = 0;
    else if (pending && us > PAULA_WAIT_US)
        us = PAULA_WAIT_US;  /* Let WaitSelect sleep between retries too. */
    /* A due request cannot run until engLeave(). Keep timer-based waits
       (including WaitSelect) from retrying with an immediate deadline. */
    if (!us && irq_deferred(ctx))
        return 1000;
    if (p && us > PAULA_WAIT_US)
    {
        /* Native completions arrive on a task-neutral port. Use the wait
           timer to check it even when the program blocks in Wait or Delay. */
        for (int ch = 0; ch < 4; ch++)
        {
            const struct M68KPaulaChan *c = &p->ch[ch];

            if (c->dma && (p->owned || c->one_pass || c->vector_group) &&
                (c->reload || c->one->ioa_Request.io_Message.mn_Node.ln_Type))
                return PAULA_WAIT_US;
        }
    }
    return us;
}

static void paula_write(struct M68KEmuContext *ctx, UWORD reg, UWORD val)
{
    unsigned offset = reg & 15;
    struct M68KPaula *p;
    struct M68KPaulaChan *c;

    if (offset > 8 || (offset & 1))
        return;
    if (!paula_wait_idle(ctx))
        return;
    p = paula_state(ctx);
    if (!p)
        return;
    c = &p->ch[(reg - PAULA_AUD0) >> 4];
    switch (offset)
    {
        case 0:
            c->lc = (c->lc & 0xFFFF) | ((ULONG)(val & 0x1F) << 16);
            break;
        case 2:
            c->lc = (c->lc & 0xFFFF0000) | (val & 0xFFFE);
            if (!c->holder && !c->dma && c->have_length)
                paula_update_dma(ctx, FALSE);
            break;
        case 4:
            /* A pass that is already due took the old length. */
            if (c->word_left)
                paula_sync_words(ctx, 0);
            c->len = val;
            c->have_length = TRUE;
            /* A channel played in passes or in a vector group takes the new
               length on its next pass. Other channels the program allocated
               keep the audio.device repeat path. */
            if (c->dma && c->holder && !c->one_pass && !c->vector_group)
            {
                paula_repeat(ctx, p, c);
                /* The first buffer that plays after a refused one. */
                if (!c->word_left)
                    paula_time_repeat(ctx, c, (int)(c - p->ch));
            }
            else if (!c->dma)
                paula_update_dma(ctx, FALSE);
            break;
        case 6:
            if (c->per == val) break;
            if (c->word_left)
                paula_sync_words(ctx, 0);
            /* The rest of a timed pass plays at the new period. */
            if (c->dma && c->word_left)
                c->word_left = c->word_left / paula_dma_period(c->per) * paula_dma_period(val) + 1;
            c->per = val;
            if (c->dma && !c->reload) paula_control(ctx, p, c, ADCMD_PERVOL);
            break;
        case 8:
            val &= 0x7F;
            if (val > 64) val = 64;
            if (c->vol == val) break;
            c->vol = val;
            if (c->dma && !c->reload) paula_control(ctx, p, c, ADCMD_PERVOL);
            break;
    }
}

void m68k_paula_free(struct M68KEmuContext *ctx)
{
    /* A stopped task may have just retired the last attached channel. */
    struct M68KPaula *current = ctx->chipset.paula;
    if (current && (current->owned || current->mask || current->port->mp_SigTask) &&
        !paula_wait_idle(ctx))
        return;
    struct M68KPaula *p = ctx->chipset.paula;
    struct Message *msg;

    if (!p) return;
    for (int ch = 0; ch < 4; ch++)
        paula_release_channel(ctx, p, ch, FALSE);
    if (p->owned)
        paula_close_owned(ctx, p);
    while ((msg = GetMsg(p->port)))
        ;
    FreeMem(p->port, sizeof(struct MsgPort));
    FreeMem(p, sizeof(*p));
    ctx->chipset.paula = NULL;
}

static BOOL blit_chip_word(struct M68KEmuContext *ctx, long long addr)
{
    return addr >= 0 && addr <= M68KEMU_CHIP_END - 2 &&
           (ULONG)addr < ctx->mem_size && ctx->mem_size - (ULONG)addr >= 2;
}

static UWORD blit_read(struct M68KEmuContext *ctx, long long addr)
{
    return blit_chip_word(ctx, addr) ? m68k_read16(ctx, (ULONG)addr) : 0;
}

static void blit_write(struct M68KEmuContext *ctx, long long addr, UWORD value)
{
    if (!blit_chip_word(ctx, addr) || m68k_guest_write_guarded(ctx, (ULONG)addr, 2))
        return;
    ctx->mem[addr] = value >> 8;
    ctx->mem[addr + 1] = (UBYTE)value;
    if (ctx->plane_base)
        m68k_planar_touch(ctx, (ULONG)addr, 2);
}

static UWORD blit_minterm(UBYTE terms, UWORD a, UWORD b, UWORD c)
{
    UWORD result = 0;

    while (terms)
    {
        unsigned term = __builtin_ctz((unsigned)terms);
        result |= (term & 4 ? a : ~a) & (term & 2 ? b : ~b) & (term & 1 ? c : ~c);
        terms &= terms - 1;
    }
    return result;
}

static UWORD blit_shift(UWORD word, UWORD prev, unsigned shift, BOOL descending)
{
    if (descending)
        return ((ULONG)word << shift) | (prev >> (16 - shift));
    return (((ULONG)prev << 16) | word) >> shift;
}

static UWORD blit_fill(UWORD word, BOOL *carry, BOOL inclusive)
{
    UWORD edges = word;

    /* Each original one bit toggles carry after it has been filled. */
    for (unsigned bit = 1; bit < 0x10000; bit <<= 1)
    {
        if (*carry)
        {
            if (inclusive)
                word |= bit;
            else
                word ^= bit;
        }
        if (edges & bit)
            *carry = !*carry;
    }
    return word;
}

static void blit_area(struct M68KEmuContext *ctx, struct M68KBlitter *blt)
{
    const unsigned channels = (blt->con0 >> 8) & 15;
    const BOOL descending = (blt->con1 & BLT_DESC) != 0;
    const BOOL store = (channels & 1) != 0;
    const int step = descending ? -2 : 2;
    long long addr[4], dst = 0;
    UWORD prev_a = 0, prev_b = 0, result = 0;
    BOOL pending = FALSE;

    for (unsigned ch = 0; ch < 4; ch++)
        addr[ch] = blt->ptr[ch];
    for (unsigned y = 0; y < blt->height; y++)
    {
        BOOL carry = (blt->con1 & BLT_FCI) != 0;
        for (unsigned x = 0; x < blt->width; x++)
        {
            for (unsigned ch = BLIT_A; ch <= BLIT_C; ch++)
            {
                if (channels & (8 >> ch))
                {
                    blt->data[ch] = blit_read(ctx, addr[ch]);
                    addr[ch] += step;
                }
            }

            /* The D write follows the next source fetches, including at a row boundary. */
            if (pending)
                blit_write(ctx, dst, result);
            UWORD a = blt->data[BLIT_A];
            if (x == 0) a &= blt->first_mask;
            if (x + 1 == blt->width) a &= blt->last_mask;
            UWORD shifted_a = blit_shift(a, prev_a, blt->con0 >> 12, descending);
            prev_a = a;
            if (channels & 4)
            {
                blt->b_hold = blit_shift(blt->data[BLIT_B], prev_b, blt->con1 >> 12, descending);
                prev_b = blt->data[BLIT_B];
            }
            result = blit_minterm((UBYTE)blt->con0, shifted_a, blt->b_hold, blt->data[BLIT_C]);
            if (blt->con1 & (BLT_IFE | BLT_EFE))
                result = blit_fill(result, &carry, (blt->con1 & BLT_EFE) == 0);
            if (result)
                blt->zero = FALSE;
            if (store)
            {
                dst = addr[BLIT_D];
                addr[BLIT_D] += step;
                pending = TRUE;
            }
        }
        for (unsigned ch = 0; ch < 4; ch++)
            if (channels & (8 >> ch))
                addr[ch] += descending ? -blt->mod[ch] : blt->mod[ch];
    }
    if (pending)
        blit_write(ctx, dst, result);
    blt->data[BLIT_D] = result;
    for (unsigned ch = 0; ch < 4; ch++)
        blt->ptr[ch] = (ULONG)addr[ch];
}

static void blit_line(struct M68KEmuContext *ctx, struct M68KBlitter *blt)
{
    const BOOL x_major = (blt->con1 & BLT_SUD) != 0;
    const int major = (blt->con1 & BLT_AUL) ? -1 : 1;
    const int minor = (blt->con1 & BLT_SUL) ? -1 : 1;
    const BOOL use_c = (blt->con0 & 0x0200) != 0;
    const BOOL use_a = (blt->con0 & 0x0800) != 0;
    BOOL negative = (blt->con1 & BLT_SIGN) != 0;
    BOOL first_on_row = TRUE;
    UWORD error = (UWORD)blt->ptr[BLIT_A];
    int ash = blt->con0 >> 12;
    unsigned bsh = blt->con1 >> 12;
    long long cptr = blt->ptr[BLIT_C], dptr = blt->ptr[BLIT_D];

    for (unsigned i = 0; i < blt->height; i++)
    {
        if (use_c)
            blt->data[BLIT_C] = blit_read(ctx, cptr);
        UWORD a = (blt->data[BLIT_A] & blt->first_mask) >> ash;
        UWORD b = (blt->data[BLIT_B] & (1U << bsh)) ? 0xFFFF : 0;
        if ((blt->con1 & BLT_SINGLE) && !first_on_row)
            a = 0;
        UWORD result = blit_minterm((UBYTE)blt->con0, a, b, blt->data[BLIT_C]);
        blt->data[BLIT_D] = result;
        if (result)
            blt->zero = FALSE;
        /* Line DMA uses C's enable and address. The first write uses BLTDPT. */
        if (use_c)
            blit_write(ctx, dptr, result);

        int dx = x_major ? major : (negative ? 0 : minor);
        int dy = x_major ? (negative ? 0 : minor) : major;
        ash += dx;
        if (ash < 0 || ash > 15)
        {
            cptr += 2 * dx;
            ash &= 15;
        }
        cptr += dy * blt->mod[BLIT_C];
        dptr = cptr;
        first_on_row = dy != 0;
        if (use_a)
            error += blt->mod[negative ? BLIT_B : BLIT_A];
        negative = (error & 0x8000) != 0;
        bsh = (bsh + 15) & 15;
    }
    blt->ptr[BLIT_A] = (blt->ptr[BLIT_A] & 0xFFFF0000) | error;
    blt->ptr[BLIT_C] = (ULONG)cptr;
    blt->ptr[BLIT_D] = (ULONG)dptr;
    blt->con0 = (blt->con0 & 0x0FFF) | ((UWORD)ash << 12);
    blt->con1 = (blt->con1 & (0x0FFF & ~BLT_SIGN)) |
                ((UWORD)bsh << 12) | (negative ? BLT_SIGN : 0);
}

static void blit_run(struct M68KEmuContext *ctx)
{
    struct M68KChipset *chip = &ctx->chipset;
    struct M68KBlitter *blt = &chip->blitter;
    const UWORD enable = DMA_MASTER | DMA_BLITTER;

    if (!blt->busy || (chip->dmacon & enable) != enable)
        return;
    if (blt->con1 & BLT_LINE)
        blit_line(ctx, blt);
    else
        blit_area(ctx, blt);
    blt->busy = FALSE;
    if (!(chip->intreq & INTF_BLIT))
    {
        chip->intreq |= INTF_BLIT;
        m68k_chipset_wake_waiters(ctx);
    }
}

static void blit_reg_write(struct M68KEmuContext *ctx, UWORD reg, UWORD value)
{
    struct M68KBlitter *blt = &ctx->chipset.blitter;

    if (reg >= BLTCPTH && reg <= BLTDPTH + 2)
    {
        ULONG *ptr = &blt->ptr[blit_reg_channel[(reg - BLTCPTH) / 4]];
        if (reg & 2)
            *ptr = (*ptr & 0xFFFF0000) | (value & 0xFFFE);
        else
            *ptr = (*ptr & 0xFFFF) | ((ULONG)value << 16);
    }
    else if (reg >= BLTCMOD && reg <= BLTDMOD)
        blt->mod[blit_reg_channel[(reg - BLTCMOD) / 2]] = (WORD)(value & 0xFFFE);
    else if (reg >= BLTCDAT && reg <= BLTADAT)
    {
        unsigned ch = blit_reg_channel[(reg - BLTCDAT) / 2];
        if (ch == BLIT_B)
            blt->b_hold = blit_shift(value, blt->data[ch], blt->con1 >> 12, blt->con1 & BLT_DESC);
        blt->data[ch] = value;
    }
    else
    {
        switch (reg)
        {
            case BLTCON0: blt->con0 = value; break;
            case BLTCON1: blt->con1 = value; break;
            case BLTCON0L: blt->con0 = (blt->con0 & 0xFF00) | (value & 0xFF); break;
            case BLTAFWM: blt->first_mask = value; break;
            case BLTALWM: blt->last_mask = value; break;
            case BLTSIZV:
                blt->height = value & 0x7FFF;
                if (!blt->height) blt->height = 0x8000;
                break;
            case BLTSIZE:
                blt->height = value >> 6;
                if (!blt->height) blt->height = 1024;
                blt->width = value & 63;
                if (!blt->width) blt->width = 64;
                blt->busy = blt->zero = TRUE;
                blit_run(ctx);
                break;
            case BLTSIZH:
                if (!blt->height) blt->height = 0x8000;
                blt->width = value & 0x7FF;
                if (!blt->width) blt->width = 2048;
                blt->busy = blt->zero = TRUE;
                blit_run(ctx);
                break;
            default: break;
        }
    }
}

/* ── Custom chip register emulation ──────────────────────────── */

/* Advance beam position by 'ticks' color clocks (PAL: 313 lines × 227 clocks) */
static void beam_advance(struct M68KEmuContext *ctx, int ticks)
{
    ctx->chipset.beam_h += ticks;
    while (ctx->chipset.beam_h >= PAL_CLOCKS_PER_LINE)
    {
        ctx->chipset.beam_h -= PAL_CLOCKS_PER_LINE;
        ctx->chipset.beam_v++;
        if (ctx->chipset.beam_v >= PAL_LINES_PER_FRAME)
        {
            ctx->chipset.beam_v = 0;
            ctx->chipset.beam_lof ^= 1;
        }
    }
}

/* Read custom chip register (word-aligned addr relative to DFF000) */
UWORD m68k_chipset_read16(struct M68KEmuContext *ctx, UWORD reg)
{
    if (ctx->chipset.regtrace)
        chipset_trace_custom(ctx->chipset.regtrace, reg, FALSE);
    beam_advance(ctx, 2);
    switch (reg)
    {
        case 0x000: /* BLTDDAT */
            return ctx->chipset.blitter.data[BLIT_D];
        case 0x004: /* VPOSR */
            return ((UWORD)ctx->chipset.beam_lof << 15) |
                   ((ctx->chipset.beam_v >> 8) & 1);  /* PAL Agnus ID = 0x00 */
        case 0x006: /* VHPOSR */
            return ((UWORD)(ctx->chipset.beam_v & 0xFF) << 8) | ctx->chipset.beam_h;
        case 0x010: /* ADKCONR */
            return ctx->chipset.adkcon;
        case 0x016: /* POTGOR/POTINP */
            return POTGOR_DEFAULT; /* no buttons pressed */
        case 0x01C: /* INTENAR */
            return ctx->chipset.intena | ctx->chipset.intena_os;
        case 0x01E: /* INTREQR */
            cia_sync(ctx);
            paula_sync_words(ctx, 0);
            return ctx->chipset.intreq;
        case 0x002: /* DMACONR */
            return ctx->chipset.dmacon |
                   (ctx->chipset.blitter.busy ? DMA_BBUSY : 0) |
                   (ctx->chipset.blitter.zero ? DMA_BZERO : 0);
        default:
            return 0;
    }
}

void m68k_chipset_write16(struct M68KEmuContext *ctx, UWORD reg, UWORD val)
{
    if (ctx->chipset.regtrace)
        chipset_trace_custom(ctx->chipset.regtrace, reg, TRUE);
    switch (reg)
    {
        case CUSTOM_DMACON:
        {
            UWORD old;

            if (!paula_wait_idle(ctx))
                break;
            paula_sync_words(ctx, 0);
            old = ctx->chipset.dmacon;
            ctx->chipset.dmacon = custom_setclr(old, val, DMA_CONTROL_BITS);
            paula_dma_edges(ctx, old);
            /* Paula can release the GIL while servicing the same write. */
            blit_run(ctx);
            paula_update_dma(ctx, TRUE);
            break;
        }
        case CUSTOM_INTENA:
        {
            UWORD old = ctx->chipset.intena;

            ctx->chipset.intena_os &= ~val;
            ctx->chipset.intena = custom_setclr(old, val, INT_CONTROL_BITS);
            if (ctx->chipset.intena & ~old)
            {
                m68k_chipset_wake_waiters(ctx);
                paula_lock_enable(ctx, ctx->chipset.intena & ~old);
            }
            break;
        }
        case CUSTOM_INTREQ:
        {
            UWORD old;

            cia_sync(ctx);
            paula_sync_words(ctx, 0);
            old = ctx->chipset.intreq;
            ctx->chipset.intreq = custom_setclr(old, val, INT_CONTROL_BITS);
            ctx->chipset.irq_retry &= ctx->chipset.intreq;
            ctx->chipset.cia_requests &= ctx->chipset.intreq;
            for (int c = 0; c < 2; c++)
                cia_assert_irq(&ctx->chipset, c);
            if (ctx->chipset.intreq & ~old)
                m68k_chipset_wake_waiters(ctx);
            break;
        }
        case CUSTOM_ADKCON:
            ctx->chipset.adkcon = custom_setclr(ctx->chipset.adkcon, val, ADK_CONTROL_BITS);
            break;
        case 0x02A: /* VPOSW */
            ctx->chipset.beam_lof = (val >> 15) & 1;
            ctx->chipset.beam_v =
                (ctx->chipset.beam_v & 0xFF) | ((val & 1) << 8);
            break;
        case 0x02C: /* VHPOSW */
            ctx->chipset.beam_v =
                (ctx->chipset.beam_v & 0x100) | (val >> 8);
            ctx->chipset.beam_h = val & 0xFF;
            break;
        default:
            if (reg >= BLTCON0 && reg <= BLTADAT)
                blit_reg_write(ctx, reg, val);
            else if (reg >= PAULA_AUD0 && reg < PAULA_AUD0 + 4 * 16)
                paula_write(ctx, reg, val);
            break; /* other registers: ignored */
    }
}

static void cia_trace(struct M68KEmuContext *ctx, const char *what, ULONG addr, UBYTE val, ULONG pc)
{
    if (ctx->trace_calls && ctx->chipset.cia_trace < 24)
    {
        ctx->chipset.cia_trace++;
        bug("[m68kemu] CIA %s %08x val %02x at PC %08x\n", what, (unsigned)addr, (unsigned)val, (unsigned)pc);
    }
}

/* which CIA and register a byte access hits: A on odd $BFEx01, B on even $BFDx00 */
static BOOL cia_decode(ULONG addr, int *chip, int *reg)
{
    if ((addr & 0xFFFFF001u) == 0xBFE001) { *chip = 0; *reg = (addr >> 8) & 15; return TRUE; }
    if ((addr & 0xFFFFF001u) == 0xBFD000) { *chip = 1; *reg = (addr >> 8) & 15; return TRUE; }
    return FALSE;
}

static UBYTE cia_read(struct M68KEmuContext *ctx, int chip, int reg)
{
    struct M68KCia *cia = &ctx->chipset.cia[chip];

    if (reg >= 4)
        cia_sync(ctx);
    switch (reg)
    {
        case 0: return cia->pra ? cia->pra : 0xFF; /* no buttons, no disk change */
        case 1: return cia->prb;
        case 2: return cia->ddra;
        case 3: return cia->ddrb;
        case 4: case 5: case 6: case 7:
            return cia->timer[(reg - 4) / 2].counter >> ((reg & 1) * 8);
        case 8: case 9: case 10:
        {
            ULONG tod;

            if (reg == 10 && !cia->tod_latched)
            {
                cia->tod_latch = cia->tod;
                cia->tod_latched = TRUE;
            }
            tod = cia->tod_latched ? cia->tod_latch : cia->tod;
            if (reg == 8) cia->tod_latched = FALSE;
            return tod >> ((reg - 8) * 8);
        }
        case 13:
        {
            UBYTE value = cia->icr_pending | (cia->icr_irq ? CIA_ICR_IRQ : 0);

            cia->icr_pending = 0;
            cia->icr_irq = FALSE;
            return value;
        }
        case 14: case 15: return cia->timer[reg - 14].control;
        default: return 0;
    }
}

static void cia_write(struct M68KEmuContext *ctx, int chip, int reg, UBYTE val)
{
    struct M68KCia *cia = &ctx->chipset.cia[chip];

    if (reg == 13)
    {
        m68k_cia_able(ctx, chip, val);
        return;
    }
    if (reg >= 4)
        cia_sync(ctx);
    switch (reg)
    {
        case 0: cia->pra = val; break;
        case 1: cia->prb = val; break;
        case 2: cia->ddra = val; break;
        case 3: cia->ddrb = val; break;
        case 4: case 5: case 6: case 7:
        {
            struct M68KCiaTimer *t = &cia->timer[(reg - 4) / 2];
            UWORD old = t->latch;

            if (reg & 1)
            {
                t->latch = (t->latch & 0x00FF) | ((UWORD)val << 8);
                /* In one-shot mode a high byte write loads the latch and
                   starts the timer, even with START clear. */
                if (t->control & CIACRAF_RUNMODE)
                {
                    t->counter = t->latch;
                    t->control |= CIACRAF_START;
                    m68k_chipset_wake_waiters(ctx);
                }
                else if (!(t->control & CIACRAF_START))
                    t->counter = t->latch;
            }
            else
                t->latch = (t->latch & 0xFF00) | val;
            /* A's reload value can advance a deadline for B counting A. */
            if (reg < 6 && t->latch < old && (t->control & CIACRAF_START) &&
                (cia->timer[1].control & (CIA_CRB_INPUT | CIACRAF_START)) ==
                    (CIA_CRB_TA | CIACRAF_START))
                m68k_chipset_wake_waiters(ctx);
            break;
        }
        case 8: case 9: case 10:
        {
            unsigned shift = (reg - 8) * 8;

            if (cia->timer[1].control & CIACRBF_ALARM) break;
            cia->tod = (cia->tod & ~(0xFFUL << shift)) | ((ULONG)val << shift);
            if (reg == 10) cia->tod_stopped = TRUE;
            if (reg == 8)
            {
                cia->tod_stopped = FALSE;
                cia->tod_phase = 0;
            }
            break;
        }
        case 14: case 15:
        {
            struct M68KCiaTimer *t = &cia->timer[reg - 14];
            UBYTE old = t->control;
            UBYTE input = reg == 14 ? CIA_CRA_INPUT : CIA_CRB_INPUT;
            UWORD counter = t->counter;

            if (val & CIA_CR_LOAD) t->counter = t->latch;
            t->control = val & ~CIA_CR_LOAD;
            if ((t->control & CIACRAF_START) &&
                (((t->control ^ old) & (CIACRAF_START | CIACRAF_RUNMODE | input)) ||
                    t->counter < counter))
                m68k_chipset_wake_waiters(ctx);
            break;
        }
        default: break;
    }
}

BOOL m68k_chipset_read8(struct M68KEmuContext *ctx, ULONG addr, ULONG pc, UBYTE *value)
{
    int chip, reg;
    if (cia_decode(addr, &chip, &reg))
    {
        if (ctx->chipset.regtrace)
            chipset_trace_access(ctx->chipset.regtrace, (1 - chip) * TRACE_CIA_REGS + reg, FALSE);
        *value = cia_read(ctx, chip, reg);
        cia_trace(ctx, "read", addr, *value, pc);
        return TRUE;
    }
    if ((addr & CUSTOM_MASK) == CUSTOM_BASE)
    {
        UWORD word = m68k_chipset_read16(ctx, addr & 0xFFE);
        *value = (addr & 1) ? (UBYTE)word : (UBYTE)(word >> 8);
        return TRUE;
    }
    return FALSE;
}

BOOL m68k_chipset_write8(struct M68KEmuContext *ctx, ULONG addr, UBYTE value, ULONG pc)
{
    int chip, reg;
    if (cia_decode(addr, &chip, &reg))
    {
        if (ctx->chipset.regtrace)
            chipset_trace_access(ctx->chipset.regtrace, (1 - chip) * TRACE_CIA_REGS + reg, TRUE);
        cia_trace(ctx, "write", addr, value, pc);
        cia_write(ctx, chip, reg, value);
        return TRUE;
    }
    if ((addr & CUSTOM_MASK) == CUSTOM_BASE)
    {
        UWORD word_reg = addr & 0xFFE;
        /* On the OCS/ECS custom bus a CPU byte write drives both lanes. */
        if (word_reg == CUSTOM_DMACON || word_reg == CUSTOM_INTENA ||
            word_reg == CUSTOM_INTREQ || word_reg == CUSTOM_ADKCON ||
            (word_reg >= BLTCON0 && word_reg <= BLTADAT) ||
            (word_reg >= PAULA_AUD0 && word_reg < PAULA_AUD0 + 4 * 16))
            m68k_chipset_write16(ctx, word_reg, ((UWORD)value << 8) | value);
        else if (ctx->chipset.regtrace)
            chipset_trace_custom(ctx->chipset.regtrace, word_reg, TRUE);
        return TRUE;
    }
    return FALSE;
}

const struct M68KChipsetBus m68k_chipset_internal =
{
    .name = "internal",
    .start = m68k_chipset_start,
    .read8 = m68k_chipset_read8,
    .write8 = m68k_chipset_write8,
    .read16 = m68k_chipset_read16,
    .write16 = m68k_chipset_write16,
    .clock = internal_clock,
    .close = NULL,
    .ack = internal_ack,
    .enable = internal_enable,
    .cycles = NULL,
    .idle = NULL,
    .sleep_us = NULL,
    .gfxbase = NULL,
    .vblank = NULL,
    .parked = TRUE
};
