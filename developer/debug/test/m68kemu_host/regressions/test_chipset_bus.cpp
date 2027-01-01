/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.
    Author: Michele Dipace (@kaffeine1)

    Baseline CIA and beam trace plus custom control register checks. The
    runner selects the production code and supplies native I/O, a clock
    and CPU state for the memory callbacks and IRQ poll.
*/
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <aros/debug.h>
#include <devices/audio.h>
#include <devices/timer.h>
#include <exec/devices.h>
#include <exec/errors.h>
#include <exec/tasks.h>
#include <hardware/intbits.h>
#include <proto/alib.h>
#include <proto/exec.h>
#include <proto/timer.h>
#include "m68kemu_intern.h"
#include "m68kemu_offsets.h"
#include "m68kemu_thunks.h"

/* Load the host debug header before giving its no-op a statement body. */
#undef bug
#define bug(...) ((void)0)

/* The records of Paula grants, which their size tells apart. */
static size_t record_size();
static std::vector<void *> records;
static bool no_records;

static void *alloc_vec(size_t size)
{
    if (size != record_size())
        return std::calloc(1, size);
    if (no_records)
        return nullptr;
    records.push_back(std::calloc(1, size));
    return records.back();
}

static void free_vec(void *ptr)
{
    const auto at = std::find(records.begin(), records.end(), ptr);
    if (at != records.end())
        records.erase(at);
    std::free(ptr);
}

#undef AllocVec
#undef FreeVec
#define AllocVec(size, flags) (aros_alloc_t{alloc_vec(size)})
#define FreeVec(ptr) free_vec(ptr)

using u8 = UBYTE;
using u16 = UWORD;
using u32 = ULONG;

static Device timer_device, audio_device;
static struct Task test_task;
struct Task *m68kemu_host_task = &test_task;
#ifndef CHIPSET_BLITTER_BUS
static unsigned chipset_wakeups;
void m68k_chipset_wake_waiters(struct M68KEmuContext *) { ++chipset_wakeups; }
#endif
BOOL m68k_eng_wait_idle(struct M68KEmuContext *) { std::abort(); }
void m68k_nest_counts(struct M68KEmuContext *) {}
static ULONG clock_lo, clock_hi;
static constexpr ULONG clock_frequency = 709379;
static ULONG clock_hz = clock_frequency;
static unsigned checks, failures;

static void expect(const char *label, ULONG got, ULONG golden)
{
    ++checks;
    std::printf("%s %08x\n", label, got);
    if (got != golden)
    {
        std::fprintf(stderr, "%s: got %08x, expected %08x\n", label, got, golden);
        ++failures;
    }
}

using AudioEvent = std::array<ULONG, 9>;
static std::vector<AudioEvent> audio_events;
static UBYTE *audio_memory;
static std::array<struct IORequest *, ADHARD_CHANNELS> audio_pending;
/* Writes behind the one that plays. */
static std::array<std::vector<struct IORequest *>, ADHARD_CHANNELS> audio_waiting;
static struct IORequest *audio_finishing;
static bool audio_async, audio_busy;
static bool track_audio_replies;
static unsigned queued_audio_replies, bad_audio_unlinks;
static unsigned audio_opens, audio_closes, audio_aborts;
static unsigned pervol_waits;
static unsigned allocated_ports;
static UBYTE audio_open_mask;
static BYTE audio_open_priority;
static UWORD audio_key = 0x42;
static WORD next_open_key;
static bool audio_stolen;
static const struct IORequest *audio_check_request;
static void (*audio_check_hook)();
static bool audio_allocation_waits; /* the device keeps an ADCMD_ALLOCATE */
static void (*audio_flush_hook)();
static void (*audio_freed_hook)(IORequest *);
static const M68KChipset *snapshot_chip;
static UWORD snapshot_requests;
static void (*audio_read_hook)();
static void (*audio_free_hook)(IORequest *);
static const Task *removed_audio_task;

enum class DelayedAudioOp { abort_write, flush, close, pervol };

struct DelayedAudioReply
{
    DelayedAudioOp op;
    std::mutex lock;
    std::condition_variable changed;
    struct IORequest *waiting = nullptr;
    bool replied = false, timed_out = false, guest_ran = false;
    ULONG signal = 0;
};

static DelayedAudioReply *delayed_audio;
static struct IORequest *delayed_request;
static constexpr auto audio_timeout = std::chrono::seconds(1);

static ULONG Wait(ULONG);
static void Signal(struct Task *, ULONG);

#ifndef CHIPSET_BLITTER_BUS
void m68k_gil_obtain(struct M68KEmuContext *ctx)
{
    if (ctx->gil.owner && ctx->gil.owner != FindTask(NULL))
        std::abort();
    ctx->gil.owner = FindTask(NULL);
    ++ctx->gil.depth;
}

void m68k_gil_release(struct M68KEmuContext *ctx)
{
    if (ctx->gil.owner != FindTask(NULL) || !ctx->gil.depth)
        std::abort();
    if (--ctx->gil.depth == 0)
        ctx->gil.owner = nullptr;
}

void m68k_gil_release_wait(struct M68KEmuContext *ctx)
{
    m68k_gil_release(ctx);
}
#endif

static void record_audio(const struct IORequest *io)
{
    const auto *audio = reinterpret_cast<const struct IOAudio *>(io);
    ULONG offset = io->io_Command == CMD_WRITE ?
        static_cast<ULONG>(reinterpret_cast<IPTR>(audio->ioa_Data) -
            reinterpret_cast<IPTR>(audio_memory)) : 0;
    if (snapshot_chip && io->io_Command == CMD_WRITE)
        snapshot_requests |= snapshot_chip->intreq;
    audio_events.push_back({io->io_Command, static_cast<ULONG>(reinterpret_cast<IPTR>(io->io_Unit)),
        static_cast<ULONG>(audio->ioa_AllocKey), io->io_Flags, offset, audio->ioa_Length,
        audio->ioa_Period, audio->ioa_Volume, audio->ioa_Cycles});
}

struct MsgPort *CreateMsgPort()
{
    auto *port = static_cast<struct MsgPort *>(std::calloc(1, sizeof(struct MsgPort)));
    if (port)
    {
        ++allocated_ports;
        port->mp_Node.ln_Type = NT_MSGPORT;
    }
    return port;
}

void DeleteMsgPort(struct MsgPort *port) { std::free(port); }

struct IORequest *CreateIORequest(struct MsgPort *port, ULONG size)
{
    auto *io = static_cast<struct IORequest *>(std::calloc(1, size));
    if (io)
    {
        io->io_Message.mn_ReplyPort = port;
        io->io_Message.mn_Length = size;
    }
    return io;
}

void DeleteIORequest(struct IORequest *io) { std::free(io); }

LONG OpenDevice(CONST_STRPTR name, ULONG, struct IORequest *io, ULONG)
{
    if (std::strcmp(reinterpret_cast<const char *>(name), AUDIONAME) != 0)
    {
        io->io_Device = &timer_device;
        return 0;
    }

    auto *audio = reinterpret_cast<struct IOAudio *>(io);
    ++audio_opens;
    audio_open_mask = audio->ioa_Length == 1 && audio->ioa_Data ? *audio->ioa_Data : 0;
    audio_open_priority = io->io_Message.mn_Node.ln_Pri;
    if (audio_busy)
        return ADIOERR_ALLOCFAILED;
    if (audio_open_mask)
    {
        if (audio_stolen)
        {
            ++audio_key;
            audio_stolen = false;
        }
        io->io_Unit = reinterpret_cast<struct Unit *>(static_cast<IPTR>(audio_open_mask));
        audio->ioa_AllocKey = next_open_key ? next_open_key++ : audio_key;
    }
    io->io_Device = &audio_device;
    return 0;
}

static void delay_native_reply(struct IORequest *io)
{
    delayed_request = io;
    io->io_Message.mn_Node.ln_Type = NT_MESSAGE;
    io->io_Flags &= ~IOF_QUICK;
}

void CloseDevice(struct IORequest *io)
{
    if (io->io_Device == &audio_device)
    {
        /* Every write under this key must have ended. */
        const auto *open = reinterpret_cast<const IOAudio *>(io);
        for (const auto *pending : audio_pending)
            if (pending && reinterpret_cast<const IOAudio *>(pending)->ioa_AllocKey == open->ioa_AllocKey)
                std::abort();
        ++audio_closes;
        if (audio_freed_hook)
        {
            /* Native close frees every unit with the key of the request. */
            io->io_Unit = reinterpret_cast<struct Unit *>(static_cast<IPTR>((1U << ADHARD_CHANNELS) - 1));
            audio_freed_hook(io);
        }
        if (delayed_audio && delayed_audio->op == DelayedAudioOp::close)
        {
            delay_native_reply(io);
            WaitIO(io);
        }
    }
}

struct IORequest *CheckIO(struct IORequest *io)
{
    /* The device can answer between two looks of the bridge. */
    if (io == audio_check_request)
    {
        audio_check_request = nullptr;
        audio_check_hook();
    }
    if ((io->io_Command == ADCMD_LOCK || io->io_Command == ADCMD_ALLOCATE) &&
        !(io->io_Flags & IOF_QUICK) && io->io_Message.mn_Node.ln_Type == NT_MESSAGE)
        return nullptr;
    for (const auto *pending : audio_pending)
        if (pending == io)
            return nullptr;
    for (const auto &waiting : audio_waiting)
        if (std::find(waiting.begin(), waiting.end(), io) != waiting.end())
            return nullptr;
    return io;
}

/* The channel goes on with the next write that waits. */
static void next_audio(unsigned ch)
{
    auto &waiting = audio_waiting[ch];
    audio_pending[ch] = nullptr;
    if (!waiting.empty())
    {
        audio_pending[ch] = waiting.front();
        waiting.erase(waiting.begin());
    }
}

static void reply_audio(struct IORequest *io)
{
    if (track_audio_replies)
    {
        auto &list = io->io_Message.mn_ReplyPort->mp_MsgList;
        auto &node = io->io_Message.mn_Node;
        node.ln_Succ = reinterpret_cast<struct Node *>(&list.lh_Tail);
        node.ln_Pred = list.lh_TailPred;
        node.ln_Pred->ln_Succ = &node;
        list.lh_TailPred = &node;
        node.ln_Type = NT_REPLYMSG;
        ++queued_audio_replies;
    }
}

void AbortIO(struct IORequest *io)
{
    if ((io->io_Command == ADCMD_LOCK || io->io_Command == ADCMD_ALLOCATE) && !CheckIO(io))
    {
        io->io_Error = IOERR_ABORTED;
        reply_audio(io);
        return;
    }
    for (auto &waiting : audio_waiting)
    {
        auto at = std::find(waiting.begin(), waiting.end(), io);
        if (at != waiting.end())
        {
            waiting.erase(at);
            io->io_Error = IOERR_ABORTED;
            reply_audio(io);
            ++audio_aborts;
            return;
        }
    }
    for (unsigned ch = 0; ch < audio_pending.size(); ++ch)
    {
        if (audio_pending[ch] == io)
        {
            if (delayed_audio && delayed_audio->op == DelayedAudioOp::abort_write)
                delay_native_reply(io);
            else
            {
                next_audio(ch);
                io->io_Error = IOERR_ABORTED;
                reply_audio(io);
            }
            ++audio_aborts;
            return;
        }
    }
    std::abort();
}

void WaitIO(struct IORequest *io)
{
    if (io->io_Command == ADCMD_PERVOL)
        ++pervol_waits;
    if (io == delayed_request && delayed_audio)
    {
        auto &reply = *delayed_audio;
        auto *port = io->io_Message.mn_ReplyPort;
        const ULONG mask = 1UL << port->mp_SigBit;
        std::unique_lock lock(reply.lock);
        reply.waiting = io;
        reply.changed.notify_one();
        while (io->io_Message.mn_Node.ln_Type == NT_MESSAGE)
        {
            /* AROS WaitIO sleeps for the port signal. Merely changing the
               node to NT_REPLYMSG cannot return a task from Exec Wait. */
            if (!reply.changed.wait_for(lock, audio_timeout, [&] { return reply.signal & mask; }))
            {
                reply.timed_out = true;
                reply.waiting = nullptr;
                reply.changed.notify_one();
                for (auto &pending : audio_pending)
                    if (pending == io)
                        pending = nullptr;
                break;
            }
        }
        delayed_request = nullptr;
        return;
    }
    if (!CheckIO(io))
        std::abort();
    auto &node = io->io_Message.mn_Node;
    if (track_audio_replies && node.ln_Type == NT_REPLYMSG)
    {
        if (!node.ln_Succ || !node.ln_Pred ||
            node.ln_Pred->ln_Succ != &node || node.ln_Succ->ln_Pred != &node)
        {
            ++bad_audio_unlinks;
            return;
        }
        node.ln_Pred->ln_Succ = node.ln_Succ;
        node.ln_Succ->ln_Pred = node.ln_Pred;
        node.ln_Succ = node.ln_Pred = nullptr;
        --queued_audio_replies;
    }
}

void BeginIO(struct IORequest *io)
{
    record_audio(io);
    io->io_Error = 0;
    io->io_Message.mn_Node.ln_Type = NT_MESSAGE;
    if (io->io_Command == ADCMD_LOCK || (io->io_Command == ADCMD_ALLOCATE && audio_allocation_waits))
    {
        io->io_Flags &= ~IOF_QUICK;
        return;
    }
    if (io->io_Command == CMD_FLUSH && audio_flush_hook)
        audio_flush_hook();
    if (io->io_Command == ADCMD_FREE && audio_freed_hook)
        audio_freed_hook(io);
    if (io->io_Command == CMD_READ && audio_read_hook)
        audio_read_hook();
    if (io->io_Command == ADCMD_FREE && audio_free_hook)
    {
        audio_free_hook(io);
        return;
    }
    if (audio_stolen && (io->io_Command == CMD_READ || io->io_Command == CMD_WRITE))
    {
        io->io_Unit = nullptr;
        io->io_Error = ADIOERR_NOALLOCATION;
    }
    if (io->io_Command == ADCMD_FINISH && reinterpret_cast<IPTR>(io->io_Unit) == 1 &&
        (io->io_Flags & ADIOF_SYNCCYCLE))
        audio_finishing = audio_pending[0];
    /* Hold only the first channel's flush during a multi-channel stop. */
    if (delayed_audio && ((delayed_audio->op == DelayedAudioOp::flush && io->io_Command == CMD_FLUSH &&
                           reinterpret_cast<IPTR>(io->io_Unit) == 1) ||
                          (delayed_audio->op == DelayedAudioOp::pervol && io->io_Command == ADCMD_PERVOL)))
    {
        delay_native_reply(io);
        return;
    }
    if (!audio_async || io->io_Command != CMD_WRITE || io->io_Error)
    {
        if (!(io->io_Flags & IOF_QUICK))
        {
            if (track_audio_replies)
                reply_audio(io);
            else
                io->io_Message.mn_Node.ln_Type = NT_REPLYMSG;
        }
        return;
    }
    if (io->io_Device != &audio_device)
        std::abort();
    for (unsigned ch = 0; ch < audio_pending.size(); ++ch)
    {
        if (reinterpret_cast<IPTR>(io->io_Unit) == (1U << ch))
        {
            if (audio_pending[ch])
                audio_waiting[ch].push_back(io);
            else
                audio_pending[ch] = io;
            return;
        }
    }
    std::abort();
}

/* Match Exec's flag reset before entering the native device. */
void SendIO(struct IORequest *io)
{
    io->io_Flags = 0;
    io->io_Message.mn_Node.ln_Type = 0;
    BeginIO(io);
}

void DoIO(struct IORequest *io)
{
    io->io_Flags = IOF_QUICK;
    io->io_Message.mn_Node.ln_Type = 0;
    BeginIO(io);
    if (!(io->io_Flags & IOF_QUICK))
        WaitIO(io);
}
struct Message *GetMsg(struct MsgPort *port)
{
    auto *node = RemHead(&port->mp_MsgList);
    if (node)
    {
        node->ln_Succ = node->ln_Pred = nullptr;
        --queued_audio_replies;
    }
    return reinterpret_cast<Message *>(node);
}
ULONG m68kemu_host_read_eclock(struct Device *device, struct EClockVal *value)
{
    if (device != &timer_device) std::abort();
    value->ev_hi = clock_hi;
    value->ev_lo = clock_lo;
    return clock_hz;
}

void m68k_low_write_trap(struct M68KEmuContext *, ULONG, const char *) { std::abort(); }
void m68k_planar_touch(struct M68KEmuContext *, ULONG, ULONG) { std::abort(); }

BOOL m68k_task_removed(M68KEmuContext *) { return removed_audio_task && removed_audio_task == FindTask(NULL); }

#include "chipset.inc"

static size_t record_size() { return sizeof(M68KPaulaGrant); }

#include "constants.inc"

struct MemoryCallbacks
{
    virtual u8 read8(u32) const = 0;
    virtual u16 read16(u32) const = 0;
    virtual void write8(u32, u8) const = 0;
    virtual void write16(u32, u16) const = 0;
    virtual void didJumpToVector(int, u32) {}
};

struct AROSMoira : MemoryCallbacks
{
    M68KEmuContext *ctx;
    u32 pc0 = 0;
    ULONG d0 = 0, d1 = 0, a0 = 0, a1 = 0, a5 = 0, a6 = 0, isp = 0;
    unsigned ipl = 0;
    unsigned cause_calls = 0;
    unsigned wait_calls = 0;
    UWORD wait_entry = 0;
    bool wait_ack = false;
    struct { unsigned ipl; } reg = {};
    bool nested = false, nested_done = false, nested_returned = false;
    /* The program's own CPU: the input handler guards let every access through. */
    M68KTaskState task_state = {};
    M68KTaskState *ts = &task_state;
    mutable const char *input_failure = nullptr;

    explicit AROSMoira(M68KEmuContext *context) : ctx(context) {}
    void failInput(const char *reason) const { if (!input_failure) input_failure = reason; }
    u32 getPC0() const { return pc0; }
    void setPC0(u32 pc) { pc0 = pc; }
    u32 getVBR() const { return 0; }
    u16 getSR() const { return sr; }
    u16 sr = 0;
    ULONG getD(int) const { return d0; }
    void setD(int reg, ULONG val) { (reg == 0 ? d0 : d1) = val; }
    void setA(int reg, ULONG val)
    {
        switch (reg)
        {
            case 0: a0 = val; break;
            case 1: a1 = val; break;
            case 5: a5 = val; break;
            case 6: a6 = val; break;
            default: std::abort();
        }
    }
    ULONG getA(int) const { return a1; }
    unsigned getIPL() const { return ipl; }
    void setIPL(unsigned level) { ipl = level; }
    void setISP(ULONG stack) { isp = stack; }
    void engSetPC(u32 pc) { setPC0(pc); }
    void restoreLineAVector() {}
    void dispatchTrapCode(int) {}

#include "methods.inc"
};

#include "engine.inc"
#include "irq_stub.inc"
#include "audio_period.inc"

M68KTaskState *m68k_ts(M68KEmuContext *ctx) { return &ctx->orphan; }

ULONG M68KEmu_Call68k(M68KEmuContext *, void *outer, ULONG entry, const ULONG regs[15])
{
    auto &cpu = *static_cast<AROSMoira *>(outer);
    ++cpu.cause_calls;
    cpu.a1 = regs[9];
    cpu.a5 = entry;
    return 0;
}

#undef THUNK_D
#undef THUNK_A
#define THUNK_D(n) (static_cast<AROSMoira *>(cpu)->d0)
#define THUNK_A(n) (static_cast<AROSMoira *>(cpu)->a1)
#include "thunks.inc"

static void poll(AROSMoira &cpu, ULONG, unsigned long icount, bool eng_poll = false)
{
    cpu.pollChipsetIRQ((icount & 0x3FF) == 0 || eng_poll, cpu.ctx->irq_stack_top);
}

static ULONG enter_vector(AROSMoira &cpu, int vector, ULONG address)
{
    cpu.setPC0(address);
    cpu.didJumpToVector(vector, address);
    return cpu.getPC0();
}

static IPTR exec_irq(AROSMoira &cpu, unsigned lvo, ULONG source, ULONG interrupt)
{
    cpu.d0 = source;
    cpu.a1 = interrupt;
    for (const auto &thunk : irq_thunks)
        if (thunk.lvo == lvo)
            return thunk.thunk(cpu.ctx, &cpu);
    return 0;  /* the unbridged guest slot has no effect */
}

static bool start_irq(AROSMoira &cpu, unsigned level)
{
    auto *ctx = cpu.ctx;
    ULONG entry = m68k_read32(ctx, (24 + level) * 4);
    if (!entry || enter_vector(cpu, 24 + level, entry) != entry)
        return false;
    cpu.sr = 0x2000 | (level << 8);
    cpu.setPC0(M68KEMU_IRQ_FIRST);
    cpu.stepChipsetIRQ();
    return cpu.getPC0() == M68KEMU_IRQ_CALL;
}

/* A server returns D0 and the condition codes of its last instruction:
   moveq leaves Z set exactly when D0 is zero, unless zero says otherwise. */
static bool return_irq(AROSMoira &cpu, unsigned level, ULONG result, int zero = -1)
{
    auto *ctx = cpu.ctx;
    constexpr UWORD zero_flag = 1U << 2;
    cpu.sr = 0x2000 | (level << 8) | ((zero < 0 ? result == 0 : zero != 0) ? zero_flag : 0);
    cpu.d0 = result;
    cpu.setPC0(M68KEMU_IRQ_RETURN);
    cpu.stepChipsetIRQ();
    return cpu.getPC0() == M68KEMU_IRQ_CALL;
}

static ULONG cia_reg(unsigned chip, unsigned reg)
{
    return (chip ? 0xBFD000 : 0xBFE001) + (reg << 8);
}

static void test_beam(AROSMoira &cpu, const AROSMoira &other)
{
    expect("first beam read advances twice", cpu.read16(0xDFF006), 0x0002);
    ULONG value = 0;
    expect("engine high-byte read status", M68KEmu_EngineRead(nullptr, &cpu, 0xDFF016, 1, 0x800, &value), 0);
    expect("POTGOR high", value, 0x55);
    expect("POTGOR low", cpu.read8(0xDFF017), 0);
    expect("odd custom word offset", cpu.read16(0xDFF017), 0x5500);
    cpu.write8(0xDFF02A, 0x80);
    cpu.write8(0xDFF02D, 0xFF);
    expect("beam byte writes still dropped without extra ticks", cpu.read16(0xDFF006), 0x000A);
    expect("engine VPOSW status", M68KEmu_EngineWrite(nullptr, &cpu, 0xDFF02A, 2, 0x8001, 0x802), 0);
    cpu.write16(0xDFF02C, 0x38E2);
    expect("beam wraps at last PAL line", cpu.read16(0xDFF006), 0x0001);
    expect("wrap toggles LOF", cpu.read16(0xDFF004), 0);
    expect("high custom address does not decode", cpu.read16(0x01DFF016), 0);
    expect("beam state belongs to this context", other.read16(0xDFF006), 0x0002);
}

static void test_startup_softint(AROSMoira &cpu, ULONG node)
{
    auto *ctx = cpu.ctx;
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C, intreqr = 0xDFF01E;
    if ((cpu.read16(0xDFF01C) & INTF_SOFTINT) && !(cpu.read16(intreqr) & INTF_SOFTINT))
    {
        cpu.a1 = node;
        thunk_exec_Cause(cpu.ctx, &cpu);
    }
    poll(cpu, 0x800, 1);
    expect("Cause on an idle enabled SOFTINT calls once without an IRQ",
           cpu.cause_calls == 1 && cpu.a5 == 0x800 && cpu.a1 == 0x900 &&
           !(cpu.read16(intreqr) & INTF_SOFTINT) && !cpu.ipl, 1);

    cpu.write16(intreq, INTF_SETCLR | INTF_SOFTINT);
    poll(cpu, 0x800, 1);
    expect("startup SOFTINT is visible without dispatching an unowned request",
           (cpu.read16(0xDFF01C) & INTF_SOFTINT) && (cpu.read16(intreqr) & INTF_SOFTINT) &&
           !cpu.ipl, 1);
    cpu.write16(intena, INTF_SOFTINT);
    const UWORD masked = cpu.read16(0xDFF01C);
    cpu.write16(intena, INTF_SETCLR | INTF_SOFTINT);
    poll(cpu, 0x800, 1);
    const ULONG target = enter_vector(cpu, 25, m68k_read32(cpu.ctx, 25 * 4));
    expect("an explicit SOFTINT after Cause returns without a second call",
           masked == 0x6028 && cpu.read16(0xDFF01C) == 0x602C && cpu.ipl == 1 &&
           target == M68KEMU_RTE_ADDR &&
           !(cpu.read16(intreqr) & INTF_SOFTINT) && cpu.cause_calls == 1, 1);
    cpu.write16(intreq, INTF_SOFTINT);
}

static void test_startup_vblank(AROSMoira &cpu, ULONG node)
{
    constexpr ULONG intena = 0xDFF09A, intenar = 0xDFF01C, intreqr = 0xDFF01E;
    poll(cpu, 0x800, 1024);
    clock_lo += clock_frequency / 50 + 1;  /* a whole frame whatever its phase */
    poll(cpu, 0x800, 1024);
    expect("startup VERTB latches without raising an unowned IRQ",
           (cpu.read16(intenar) & INTF_VERTB) && (cpu.read16(intreqr) & INTF_VERTB) &&
           !cpu.ipl, 1);
    if (cpu.read16(intenar) & INTF_VERTB)
        exec_irq(cpu, 168, INTB_VERTB, node);
    poll(cpu, 0x800, 1);
    expect("the server added on enabled VERTB takes the frame",
           cpu.ipl == 3 && start_irq(cpu, 3) && cpu.a5 == 0x800 && cpu.a1 == 0x900 &&
           !return_irq(cpu, 3, 0) && !(cpu.read16(intreqr) & INTF_VERTB), 1);

    cpu.write16(intena, INTF_VERTB);
    clock_lo += clock_frequency / 50 + 1;  /* a whole frame whatever its phase */
    poll(cpu, 0x800, 1024);
    const bool masked = !cpu.ipl && !(cpu.read16(intenar) & INTF_VERTB) &&
                        (cpu.read16(intreqr) & INTF_VERTB);
    cpu.write16(intena, INTF_SETCLR | INTF_VERTB);
    poll(cpu, 0x800, 1);
    expect("clearing VERTB holds the next frame until re-enabled",
           masked && cpu.read16(intenar) == 0x602C && cpu.ipl == 3 &&
           start_irq(cpu, 3) && cpu.a5 == 0x800 && !return_irq(cpu, 3, 0), 1);
    exec_irq(cpu, 174, INTB_VERTB, node);
    expect("INTENAR keeps VERTB after the last server is removed",
           cpu.read16(intenar), 0x602C);
    clock_lo += clock_frequency / 50 + 1;  /* a whole frame whatever its phase */
    poll(cpu, 0x800, 1024);
    expect("VERTB left by the removed server raises no unowned IRQ",
           (cpu.read16(intreqr) & INTF_VERTB) && !cpu.ipl, 1);
    if (cpu.read16(intenar) & INTF_VERTB)
        exec_irq(cpu, 168, INTB_VERTB, node);
    poll(cpu, 0x800, 1);
    expect("a server added again on enabled VERTB takes the frame",
           cpu.ipl == 3 && start_irq(cpu, 3) && cpu.a5 == 0x800 && cpu.a1 == 0x900 &&
           !return_irq(cpu, 3, 0) && !(cpu.read16(intreqr) & INTF_VERTB), 1);

    cpu.write16(intena, INTF_VERTB);
    exec_irq(cpu, 174, INTB_VERTB, node);
    expect("VERTB the program cleared stays clear after the remove",
           cpu.read16(intenar), 0x600C);
}

static void test_startup()
{
    auto ctx = std::make_unique<M68KEmuContext>();
    std::array<UBYTE, 0x1000> memory{};
    ctx->mem = memory.data();
    ctx->mem_size = memory.size();
    AROSMoira cpu(ctx.get());
    clock_lo = 1000;
    m68k_chipset_start(ctx.get());
    expect("initial INTENAR", cpu.read16(0xDFF01C), 0x602C);
    expect("initial DMACONR", cpu.read16(0xDFF002), 0x03F0);
    expect("initial POTGOR", cpu.read16(0xDFF016), 0x5500);
    install_chipset_irq(ctx.get());
    constexpr ULONG node = 0x400;
    m68k_write32(ctx.get(), node + 14, 0x900);
    m68k_write32(ctx.get(), node + 18, 0x800);
    test_startup_softint(cpu, node);
    test_startup_vblank(cpu, node);
    m68k_chipset_close(ctx.get());
}

static void test_adkcon()
{
    constexpr ULONG adkcon = 0xDFF09E, adkconr = 0xDFF010;
    constexpr UWORD setclr = 0x8000, control_bits = 0x7FFF;
    auto ctx = std::make_unique<M68KEmuContext>();
    AROSMoira cpu(ctx.get());

    m68k_chipset_start(ctx.get());
    expect("initial ADKCONR", cpu.read16(adkconr), 0x1100);
    cpu.write16(adkcon, setclr | 1);
    expect("ADKCONR reads the bit ADKCON set", cpu.read16(adkconr), 0x1101);
    m68k_chipset_start(ctx.get());
    expect("a chipset start restores ADKCON", cpu.read16(adkconr), 0x1100);

    cpu.write16(adkcon, 0x1100);
    cpu.write16(adkcon, setclr | 0x0005);
    cpu.write16(adkcon, setclr | 0x4100);
    expect("ADKCON word sets preserve previously set bits", cpu.read16(adkconr), 0x4105);
    cpu.write16(adkcon, 0x0104);
    expect("ADKCON word clear preserves unrelated bits", cpu.read16(adkconr), 0x4001);
    cpu.write16(adkcon, setclr | control_bits);
    expect("ADKCONR reads all control bits without SET/CLR", cpu.read16(adkconr), control_bits);

    cpu.write16(adkcon, control_bits);
    const ULONG byte_status = M68KEmu_EngineWrite(nullptr, &cpu, adkcon + 1, 1, 0xC5, 0x800);
    const UWORD mirrored = cpu.read16(adkconr);
    expect("odd engine ADKCON byte sets bits in both lanes", byte_status == 0 && mirrored == 0x45C5, 1);
    cpu.write8(adkcon, 0x44);
    expect("even ADKCON byte clears bits in both lanes", cpu.read16(adkconr), 0x0181);

    ULONG saved = 0;
    const ULONG read_status = M68KEmu_EngineRead(nullptr, &cpu, adkconr, 2, 0x802, &saved);
    cpu.write16(adkcon, control_bits);
    const UWORD cleared = cpu.read16(adkconr);
    const ULONG write_status = M68KEmu_EngineWrite(nullptr, &cpu, adkcon, 2, setclr | saved, 0x804);
    const ULONG restored = cpu.read16(adkconr);
    expect("ADKCONR save, clear and restore", read_status == 0 && write_status == 0 &&
           saved == 0x0181 && cleared == 0 && restored == saved, 1);
    m68k_chipset_close(ctx.get());
}

static void test_cia_registers(AROSMoira &cpu, const AROSMoira &other)
{
    clock_lo = 0x345;
    expect("CIA-A PRA idle", cpu.read8(cia_reg(0, 0)), 0xFF);
    expect("CIA-A write status through engine",
           M68KEmu_EngineWrite(nullptr, &cpu, cia_reg(0, 0) + 0x40, 1, 0xA4, 0x804), 0);
    cpu.write8(cia_reg(0, 1), 0x41);
    cpu.write8(cia_reg(0, 2), 0x52);
    cpu.write8(cia_reg(0, 3), 0x63);
    cpu.write8(cia_reg(1, 0), 0xB5);
    expect("CIA-A PRA mirrored byte", cpu.read8(cia_reg(0, 0)), 0xA4);
    expect("CIA-A PRB", cpu.read8(cia_reg(0, 1)), 0x41);
    expect("CIA-A DDRA", cpu.read8(cia_reg(0, 2)), 0x52);
    expect("CIA-A DDRB", cpu.read8(cia_reg(0, 3)), 0x63);
    expect("CIA-B PRA", cpu.read8(cia_reg(1, 0)), 0xB5);
    expect("CIA-A even lane", cpu.read8(cia_reg(0, 0) - 1), 0);
    expect("CIA-B odd lane", cpu.read8(cia_reg(1, 0) + 1), 0);
    expect("CIA word is a memory access", cpu.read16(cia_reg(0, 0)), 0);
    expect("CIA high address does not decode", cpu.read8(0x01000000 + cia_reg(0, 0)), 0);
    expect("CIA state belongs to this context", other.read8(cia_reg(0, 0)), 0xFF);
    cpu.write8(cia_reg(0, 0), 0);
    expect("CIA-A zero PRA fallback", cpu.read8(cia_reg(0, 0)), 0xFF);
}


static void test_cia_icr()
{
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C, intreqr = 0xDFF01E;
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(0x10000);
    ctx->mem = memory.data();
    ctx->mem_size = memory.size();
    AROSMoira cpu(ctx.get());
    clock_lo = 1000;
    m68k_chipset_start(ctx.get());
    install_chipset_irq(ctx.get());
    auto write = [&](int chip, int reg, UBYTE val) { cpu.write8(cia_reg(chip, reg), val); };
    auto read_cia = [&](int chip, int reg) { return cpu.read8(cia_reg(chip, reg)); };
    auto run = [&] { poll(cpu, 0x800, 1024); return cpu.ipl; };

    expect("reset Timer A is stopped at ffff", read_cia(0, 4), 0xFF);
    write(0, 4, 3);
    write(0, 5, 0);
    write(0, 14, 1);
    ++clock_lo;
    expect("Timer A decrements while started", read_cia(0, 4), 2);
    write(0, 14, 0);
    clock_lo += 20;
    expect("Timer A holds its count while stopped", read_cia(0, 4), 2);
    write(0, 14, 1);
    clock_lo += 2;
    expect("Timer A resumes to zero", read_cia(0, 4), 0);
    expect("zero precedes underflow", read_cia(0, 13), 0);
    ++clock_lo;
    expect("masked raw underflow sets no IPL", run(), 0);
    expect("masked underflow is present in SetICR", ciaa_SetICR(ctx.get(), &cpu), 1);
    write(0, 13, 0x81);
    expect("enabling a pending source asserts PORTS", cpu.read16(intreqr), INTF_PORTS);
    cpu.write16(intreq, INTF_PORTS);
    expect("active CIA line reasserts after Paula ack", cpu.read16(intreqr), INTF_PORTS);
    expect("the wait path has a CIA line to acknowledge", m68k_chipset_wait_us(ctx.get(), 0, 0), 0);
    expect("a CIA line without a handler is no wait source",
           m68k_chipset_wait_source(ctx.get(), 0, 0), FALSE);
    expect("AbleICR sees the hardware mask", ciaa_AbleICR(ctx.get(), &cpu), 1);
    write(0, 13, 1);
    expect("ICR returns status and summary", read_cia(0, 13), 0x81);
    expect("ICR read clears status and summary", read_cia(0, 13), 0);
    expect("CIA read leaves Paula request latched", cpu.read16(intreqr), INTF_PORTS);
    cpu.write16(intreq, INTF_PORTS);
    expect("ack after ICR read clears request", cpu.read16(intreqr), 0);
    expect("AbleICR sees the hardware mask clear", ciaa_AbleICR(ctx.get(), &cpu), 0);
    expect("continuous timer reloaded its latch", read_cia(0, 4), 3);
    write(0, 4, 7);
    write(0, 5, 0);
    expect("running timer latch write preserves count", read_cia(0, 4), 3);
    write(0, 14, 0x11);
    expect("force load copies the new latch", read_cia(0, 4), 7);
    expect("force load bit reads as zero", read_cia(0, 14), 1);
    write(0, 14, 0);

    write(1, 6, 0);
    write(1, 7, 0);
    write(1, 15, 9);
    ++clock_lo;
    expect("one-shot stops without a vector", read_cia(1, 15), 8);
    expect("zero latch underflows after one tick", read_cia(1, 13), 2);
    clock_lo += 4;
    expect("one-shot does not fire twice", read_cia(1, 13), 0);

    cpu.d0 = 0x82;
    expect("ciab SetICR initially clear", ciab_SetICR(ctx.get(), &cpu), 0);
    cpu.d0 = 0;
    expect("ciaa SetICR uses a separate chip", ciaa_SetICR(ctx.get(), &cpu), 0);
    expect("ciab SetICR sees software pending", ciab_SetICR(ctx.get(), &cpu), 2);
    cpu.d0 = 2;
    expect("ciab SetICR clear returns old flags", ciab_SetICR(ctx.get(), &cpu), 2);
    expect("ciab SetICR clear reaches ICR", read_cia(1, 13), 0);

    m68k_write32(ctx.get(), 0x400 + 14, 0xA1);
    m68k_write32(ctx.get(), 0x400 + 18, 0x8A4);
    m68k_write32(ctx.get(), 0x420 + 14, 0xB1);
    m68k_write32(ctx.get(), 0x420 + 18, 0x8B4);
    cpu.d0 = 0;
    cpu.a1 = 0x400;
    expect("install CIA-A timer A server", ciaa_AddICRVector(ctx.get(), &cpu), 0);
    cpu.d0 = 1;
    cpu.a1 = 0x420;
    expect("install CIA-B timer B server", ciab_AddICRVector(ctx.get(), &cpu), 0);
    write(0, 14, 0x19);
    write(1, 6, 7);
    write(1, 7, 0);
    write(1, 15, 0x19);
    clock_lo += 7;
    expect("host Wait deadline is one PAL tick away", m68k_chipset_wait_us(ctx.get(), 0, 0), 2);
    ++clock_lo;
    ctx->disable = 1;
    expect("Disable gates delivery while CIA timers expire", run(), 0);
    cpu.write16(intena, INTF_SETCLR | INTF_AUD0);
    cpu.write16(intreq, INTF_SETCLR | INTF_AUD0);
    expect("both CIAs and audio are latched", cpu.read16(intreqr), INTF_PORTS | INTF_AUD0 | INTF_EXTER);
    ctx->disable = 0;
    expect("CIA-B precedes Paula audio", run(), 6);
    expect("guest level 6 vector stays installed", enter_vector(cpu, 30, 0x900), 0x900);
    expect("guest vector leaves EXTER pending", cpu.read16(intreqr), INTF_PORTS | INTF_AUD0 | INTF_EXTER);
    expect("default CIA-B entry", start_irq(cpu, 6), 1);
    expect("default CIA-B loads its handler", cpu.a5, 0x8B4);
    cpu.d0 = 0;
    expect("SetICR reports CIA-B source to its running handler", ciab_SetICR(ctx.get(), &cpu), 2);
    expect("CIA-B chain ends after its callback", return_irq(cpu, 6, 0), 0);
    expect("SetICR clears executing status after the CIA-B stub", ciab_SetICR(ctx.get(), &cpu), 0);
    expect("Paula audio precedes CIA-A", run(), 4);
    cpu.write16(intreq, INTF_AUD0);
    expect("CIA-A reaches level 2", run(), 2);
    expect("default CIA-A entry", start_irq(cpu, 2), 1);
    expect("default CIA-A loads its own handler", cpu.a5, 0x8A4);
    expect("both CIA requests acknowledged", cpu.read16(intreqr), 0);
    expect("CIA-A chain ends after its callback", return_irq(cpu, 2, 0), 0);
    expect("both one-shot callbacks ran once", run(), 0);

    write(1, 4, 1);
    write(1, 5, 0);
    write(1, 6, 2);
    write(1, 7, 0);
    write(1, 14, 1);
    write(1, 15, 0x49);
    clock_lo += 5;
    expect("Timer B counts two Timer A underflows", read_cia(1, 6), 0);
    expect("cascade Wait deadline follows Timer A", m68k_chipset_wait_us(ctx.get(), 0, 0), 2);
    ++clock_lo;
    M68KIrqCall call{};
    expect("Wait dispatch selects the due CIA-B vector", m68k_chipset_wait_irq(ctx.get(), 0, 0), 6);
    expect("Wait dispatch reaches the registered callback", m68k_chipset_irq_next(ctx.get(), 6, 0, &call), 1);
    expect("Wait dispatch uses the registered code", call.code, 0x8B4);
    expect("Wait dispatch uses the registered data", call.data, 0xB1);
    expect("Wait dispatch preserves masked Timer A status", read_cia(1, 13), 1);
    expect("Wait dispatch finishes", m68k_chipset_irq_next(ctx.get(), 6, 0, &call), 0);
    write(1, 14, 0);

    write(0, 10, 0x12);
    write(0, 9, 0x34);
    clock_lo += clock_frequency;
    expect("TOD high write stops counting", read_cia(0, 9), 0x34);
    write(0, 8, 0xFE);
    expect("TOD high read latches the sample", read_cia(0, 10), 0x12);
    clock_lo += clock_frequency;
    expect("TOD mid uses the high-byte snapshot", read_cia(0, 9), 0x34);
    expect("TOD low uses and releases the snapshot", read_cia(0, 8), 0xFE);
    expect("running TOD rolled into the middle byte", read_cia(0, 9), 0x35);
    expect("running CIA-A TOD adds 50 ticks", read_cia(0, 8), 0x30);

    cpu.d0 = 5;
    cpu.a1 = 0x400;
    expect("install VBlank server", thunk_exec_AddIntServer(ctx.get(), &cpu), 0);
    expect("VBlank still raises level 3", run(), 3);
    expect("VBlank enters its default stub", start_irq(cpu, 3), 1);
    expect("VBlank request stays pending for its stub", cpu.read16(intreqr), INTF_VERTB);
    expect("VBlank chain finishes", return_irq(cpu, 3, 0), 0);
    expect("VBlank ack clears delivery", run(), 0);

    /* One-shot timers start on the high byte write, with START clear. */
    write(1, 15, 0x08);
    read_cia(1, 13);
    write(1, 6, 5);
    expect("a one-shot TBLO write does not start timer B", read_cia(1, 15), 0x08);
    write(1, 7, 0);
    expect("a one-shot TBHI write starts timer B", read_cia(1, 15), 0x09);
    expect("TBHI loads the latch into timer B", read_cia(1, 6), 5);
    clock_lo += 6;
    expect("the started one-shot timer B underflows", read_cia(1, 13) & 0x02, 0x02);
    expect("timer B clears START after its one shot", read_cia(1, 15), 0x08);
    write(1, 14, 0x08);
    read_cia(1, 13);
    write(1, 4, 3);
    write(1, 5, 0);
    expect("a one-shot TAHI write starts timer A", read_cia(1, 14), 0x09);
    clock_lo += 4;
    expect("the started one-shot timer A underflows", read_cia(1, 13) & 0x01, 0x01);
    expect("timer A clears START after its one shot", read_cia(1, 14), 0x08);
    write(1, 14, 0);
    write(1, 15, 0);
    m68k_chipset_close(ctx.get());
}

/* Disable() is a write of $4000 to INTENA and a count. A program that turns
   the master bit on again behind it has the interrupts it enabled. */
static void test_disable_opened(AROSMoira &cpu)
{
    auto *ctx = cpu.ctx;
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C;
    auto level = [&] { poll(cpu, 0x800, 1); return cpu.ipl; };

    cpu.write16(intena, 0x7FFF);
    cpu.write16(intreq, 0x7FFF);
    cpu.write16(intena, INTF_SETCLR | INTF_INTEN | INTF_PORTS);
    cpu.write16(intreq, INTF_SETCLR | INTF_COPER);
    thunk_exec_Disable_m(ctx, &cpu);
    cpu.write16(intena, INTF_SETCLR | INTF_COPER);
    expect("a source alone does not open Disable", level(), 0);
    cpu.write16(intena, INTF_INTEN);
    expect("nor does clearing the master bit", level(), 0);
    cpu.write16(intena, INTF_SETCLR | INTF_INTEN | INTF_COPER);
    expect("the master bit written inside Disable lets the interrupt in", level(), 3);
    expect("the nesting is unchanged", ctx->disable, 1);
    thunk_exec_Disable_m(ctx, &cpu);
    expect("a further Disable closes it", level(), 0);
    thunk_exec_Enable_m(ctx, &cpu);
    expect("and its Enable, still inside the first, leaves it closed", level(), 0);
    cpu.write8(intena, 0xC0);
    expect("a byte write drives both halves of INTENA", level(), 3);
    thunk_exec_Enable_m(ctx, &cpu);
    expect("the last Enable lets it in", level(), 3);
    thunk_exec_Disable_m(ctx, &cpu);
    expect("the next Disable starts closed", level(), 0);
    thunk_exec_Enable_m(ctx, &cpu);
    cpu.write16(intena, 0x7FFF);
    cpu.write16(intreq, 0x7FFF);
    level();
}

static void test_custom_irq(AROSMoira &cpu, const AROSMoira &other)
{
    auto *ctx = cpu.ctx;
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C;
    constexpr ULONG intenar = 0xDFF01C, intreqr = 0xDFF01E;
    constexpr UWORD sources = INTF_SOFTINT | INTF_PORTS | INTF_COPER | INTF_AUD0 | INTF_DSKSYNC | INTF_EXTER;
    const struct { UWORD bit; unsigned level; } priorities[] = {
        { INTF_INTEN, 6 }, { INTF_EXTER, 6 }, { INTF_DSKSYNC, 5 }, { INTF_AUD0, 4 },
        { INTF_COPER, 3 }, { INTF_PORTS, 2 }, { INTF_SOFTINT, 1 }
    };

    cpu.write16(intreq, INTF_SETCLR | sources);
    poll(cpu, 0x800, 1);
    expect("masked pending sources remain readable", cpu.read16(intreqr), sources);
    expect("masked sources do not raise IPL", cpu.ipl, 0);
    cpu.write16(intena, INTF_SETCLR | sources);
    poll(cpu, 0x800, 1);
    expect("source enables cannot bypass master mask", cpu.ipl, 0);
    expect("readback excludes the SET/CLR bit", cpu.read16(intenar), sources);
    expect("other context interrupt enables are clear", other.read16(intenar), 0);
    expect("other context interrupt requests are clear", other.read16(intreqr), 0);
    cpu.write16(intena, INTF_SETCLR | INTF_INTEN);
    poll(cpu, 0x800, 1);
    expect("enabling master delivers pending level 6", cpu.ipl, 6);
    cpu.write16(intena, INTF_EXTER);
    poll(cpu, 0x800, 1);
    expect("masking highest source reveals next interrupt", cpu.ipl, 5);
    expect("masked EXTER stays pending", cpu.read16(intreqr), sources);
    cpu.write16(intena, INTF_INTEN);
    poll(cpu, 0x800, 1);
    expect("clearing master lowers IPL", cpu.ipl, 0);
    expect("clearing master preserves enabled sources", cpu.read16(intenar), sources & ~INTF_EXTER);
    cpu.write16(intena, INTF_SETCLR | INTF_INTEN | INTF_EXTER);
    cpu.write16(intreq, INTF_SETCLR | INTF_INTEN);

    for (const auto &source : priorities)
    {
        poll(cpu, 0x800, 1);
        expect("highest unacknowledged level", cpu.ipl, source.level);
        expect("guest autovector is left in place", enter_vector(cpu, 24 + source.level, 0x900), 0x900);
        poll(cpu, 0x900, 1);
        expect("entering a guest vector does not acknowledge the source", cpu.ipl, source.level);
        cpu.write16(intreq, source.bit);
    }
    poll(cpu, 0x800, 1);
    expect("acknowledging last pending bit drops IPL", cpu.ipl, 0);
    expect("all requests cleared", cpu.read16(intreqr), 0);
    expect("acknowledgement leaves enable bits intact", cpu.read16(intenar), INTF_INTEN | sources);

    cpu.write16(intena, 0x7FFF);
    expect("engine byte INTENA write", M68KEmu_EngineWrite(nullptr, &cpu, intena + 1, 1, 0xC0, 0x806), 0);
    expect("odd INTENA byte is mirrored", cpu.read16(intenar), 0x40C0);
    cpu.write8(intena, 0x40);
    expect("even INTENA byte clears both written lanes", cpu.read16(intenar), 0x0080);
    cpu.write16(intena, INTF_SETCLR | INTF_INTEN);
    cpu.write8(intreq, 0x80);
    expect("even INTREQ byte sets AUD0", cpu.read16(intreqr), INTF_AUD0);
    poll(cpu, 0x800, 1);
    expect("byte request raises IPL", cpu.ipl, 4);
    cpu.write8(intreq + 1, 0x04);
    expect("odd byte acknowledgement preserves unrelated requests", cpu.read16(intreqr), INTF_AUD0);
    cpu.write16(intreq, INTF_SETCLR | INTF_AUD3);
    cpu.write8(intreq + 1, 0x04);
    expect("odd INTREQ byte clears the high lane as well", cpu.read16(intreqr), INTF_AUD0);
    cpu.write16(intreq, INTF_AUD0);
    poll(cpu, 0x800, 1);
    expect("cleared byte request lowers IPL", cpu.ipl, 0);
    expect("idle default IRQ is spurious", enter_vector(cpu, 27, M68KEMU_IRQ_STUB), M68KEMU_RTE_ADDR);
    cpu.write16(intena, INTF_SETCLR | INTF_COPER);
    cpu.write16(intreq, INTF_SETCLR | INTF_COPER);
    expect("an empty COPER chain returns at once", enter_vector(cpu, 27, M68KEMU_IRQ_STUB), M68KEMU_RTE_ADDR);
    expect("an empty COPER chain acknowledges the request", cpu.read16(intreqr) & INTF_COPER, 0);
    /* move.w #$C020,$DFF09A with the level 3 vector still at the stub. */
    cpu.write16(intreq, INTF_SETCLR | INTF_VERTB);
    cpu.write16(intena, INTF_SETCLR | INTF_INTEN | INTF_VERTB);
    poll(cpu, 0x800, 1);
    expect("a pending VERTB with no server raises level 3", cpu.ipl, 3);
    expect("an empty VERTB chain keeps the program running", enter_vector(cpu, 27, M68KEMU_IRQ_STUB), M68KEMU_RTE_ADDR);
    expect("an empty VERTB chain acknowledges the request", cpu.read16(intreqr) & INTF_VERTB, 0);
    poll(cpu, 0x800, 1);
    expect("the acknowledged VERTB lowers IPL", cpu.ipl, 0);
    cpu.write16(intena, INTF_SETCLR | INTF_PORTS | INTF_EXTER);
    cpu.write16(intreq, INTF_SETCLR | INTF_PORTS | INTF_EXTER);
    expect("an empty EXTER chain returns at once", enter_vector(cpu, 30, M68KEMU_IRQ_STUB), M68KEMU_RTE_ADDR);
    expect("an empty PORTS chain returns at once", enter_vector(cpu, 26, M68KEMU_IRQ_STUB), M68KEMU_RTE_ADDR);
    expect("empty CIA chains acknowledge their requests", cpu.read16(intreqr) & (INTF_PORTS | INTF_EXTER), 0);
    cpu.write16(intena, INTF_SETCLR | INTF_BLIT);
    cpu.write16(intreq, INTF_SETCLR | INTF_BLIT);
    expect("a vector source with no handler uses the fault path", enter_vector(cpu, 27, M68KEMU_IRQ_STUB), M68KEMU_FAULT_STUB);
    expect("a jump to the old vector faults on the same request", m68k_chipset_irq_chain(ctx, 3), M68KEMU_FAULT_STUB);
    expect("the fault path leaves the request pending", cpu.read16(intreqr) & INTF_BLIT, INTF_BLIT);
    cpu.write16(intreq, INTF_BLIT);
    cpu.write16(intena, 0x7FFF);
}

static bool vblank_at(M68KEmuContext *ctx, UQUAD now)
{
    clock_hi = static_cast<ULONG>(now >> 32);
    clock_lo = static_cast<ULONG>(now);
    return m68k_vbl_due(ctx);
}

static void test_vblank_pal(M68KEmuContext *ctx)
{
    constexpr UQUAD start = (1ULL << 32) - clock_frequency;
    vblank_at(ctx, start);
    bool on_grid = true;
    for (ULONG frame = 1; frame <= 50; ++frame)
    {
        UQUAD boundary = start + (frame * clock_frequency + 49) / 50;
        on_grid &= !vblank_at(ctx, boundary - 1);
        on_grid &= vblank_at(ctx, boundary);
    }
    expect("PAL VBlank follows each fractional boundary for a full second", on_grid, 1);

    constexpr UQUAD second = start + clock_frequency;
    vblank_at(ctx, second + 15000);
    expect("PAL wait after late VBlank ends at E tick 28376 of the second",
           m68k_chipset_wait_us(ctx, 0, 0), 18856);
    bool due = vblank_at(ctx, second + 75000);
    bool burst = vblank_at(ctx, second + 75000);
    bool early = vblank_at(ctx, second + 85125);
    expect("PAL gap preserves fractional VBlank phase",
           due && !burst && !early && vblank_at(ctx, second + 85126), 1);
}

static void test_vblank_late(M68KEmuContext *ctx)
{
    vblank_at(ctx, 0);
    unsigned ticks = 0;
    for (ULONG us : {23000u, 42000u, 61000u, 80000u})
        ticks += vblank_at(ctx, us);
    expect("late VBlank polls through 80 ms", ticks, 4);

    bool due = vblank_at(ctx, 161000);
    expect("wait after a late VBlank ends at 180 ms",
           m68k_chipset_wait_us(ctx, 0, 0), 19000);
    bool burst = vblank_at(ctx, 161000);
    bool early = vblank_at(ctx, 179999);
    expect("one VBlank after a gap then the next on time",
           due && !burst && !early && vblank_at(ctx, 180000), 1);
}

static void test_vblank_clock()
{
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(0x10000);
    ctx->mem = memory.data();
    ctx->mem_size = memory.size();
    m68k_chipset_start(ctx.get());
    install_chipset_irq(ctx.get());
    m68k_write32(ctx.get(), 0x400 + IRQ_IS_CODE, 0x800);
    m68k_chipset_add_int_server(ctx.get(), INTB_VERTB, 0x400);

    test_vblank_pal(ctx.get());
    m68k_vbl_close(ctx.get());
    clock_hz = 1000000;
    test_vblank_late(ctx.get());
    m68k_vbl_close(ctx.get());
    constexpr UQUAD start = (1ULL << 32) - 21000;
    vblank_at(ctx.get(), start);
    bool wrapped = vblank_at(ctx.get(), start + 23000);
    expect("late poll across E clock rollover keeps the previous boundary",
           wrapped && vblank_at(ctx.get(), start + 40000), 1);
    ++clock_hi;
    expect("wait sees a full low-word cycle as overdue", m68k_chipset_wait_us(ctx.get(), 0, 0), 0);
    expect("VBlank sees a full low-word cycle as overdue", m68k_vbl_due(ctx.get()), 1);
    m68k_chipset_close(ctx.get());
    clock_hi = 0;
    clock_hz = clock_frequency;
}

static void test_masked_server(AROSMoira &cpu, UWORD bit, unsigned level)
{
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C, intreqr = 0xDFF01E;

    cpu.write16(intena, bit);
    cpu.write16(intreq, INTF_SETCLR | bit);
    poll(cpu, 0x900, 1);
    expect("masked request does not raise IPL", cpu.ipl, 0);
    expect("masked request cannot call a server", start_irq(cpu, level), 0);
    expect("masked request stays latched", cpu.read16(intreqr), bit);
    cpu.write16(intena, INTF_SETCLR | bit);
    poll(cpu, 0x900, 1);
    expect("unmasking raises the pending level", cpu.ipl, level);
    expect("unmasking calls the server", start_irq(cpu, level), 1);
    expect("the first server runs after unmasking", cpu.a5, 0x824);
    expect("Z clear ends the chain even with D0 zero", return_irq(cpu, level, 0, 0), 0);
    expect("the claimed request is acknowledged", cpu.read16(intreqr), 0);
    poll(cpu, 0x900, 1);
    expect("no repeated interrupt after unmasking", cpu.ipl, 0);
}

static void test_forced_servers(AROSMoira &cpu, ULONG low, ULONG high, ULONG owner)
{
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C, intreqr = 0xDFF01E;
    constexpr std::pair<ULONG, unsigned> cases[] = {
        {INTB_PORTS, 2}, {INTB_EXTER, 6}, {INTB_AUD0, 4}
    };

    for (const auto &[source, level] : cases)
    {
        const UWORD bit = 1U << source;
        cpu.write16(intena, bit);  /* PORTS and EXTER start enabled. */
        exec_irq(cpu, 168, source, low);
        expect("AddIntServer enables the source", cpu.read16(0xDFF01C) & bit, bit);
        exec_irq(cpu, 168, source, high);
        cpu.write16(intreq, INTF_SETCLR | bit);
        poll(cpu, 0x900, 1);
        expect("forced request raises its level", cpu.ipl, level);
        expect("forced request starts the chain", start_irq(cpu, level), 1);
        expect("higher priority runs first", cpu.a5, 0x824);
        expect("D1 identifies the forced source", cpu.d1, bit);
        expect("Z set continues even with D0 nonzero", return_irq(cpu, level, 1, 1), 1);
        expect("the lower priority server runs", cpu.a5, 0x804);
        expect("the chain finishes", return_irq(cpu, level, 0), 0);
        expect("the request is acknowledged", cpu.read16(intreqr), 0);

        cpu.sr = 0;
        test_masked_server(cpu, bit, level);
        cpu.sr = 0;
        exec_irq(cpu, 162, source, owner);
        cpu.write16(intreq, INTF_SETCLR | bit);
        expect("the vector takes the request", start_irq(cpu, level), 1);
        expect("the owner precedes both servers", cpu.a5, 0x844);
        expect("the owner finds its request set", cpu.read16(intreqr) & bit, bit);
        cpu.write16(intreq, bit);
        expect("the owner bypasses the chain", return_irq(cpu, level, 0), 0);
        exec_irq(cpu, 162, source, 0);
        exec_irq(cpu, 174, source, high);
        exec_irq(cpu, 174, source, low);
        cpu.sr = 0;
    }

    /* the number is a word: the rest of D0 is an old value */
    constexpr ULONG dirty = 0x12340000 | INTB_AUD0;
    exec_irq(cpu, 168, dirty, low);
    expect("AddIntServer reads the low word of D0", cpu.read16(0xDFF01C) & INTF_AUD0, INTF_AUD0);
    exec_irq(cpu, 174, dirty, low);
    expect("RemIntServer reads the low word of D0", cpu.read16(0xDFF01C) & INTF_AUD0, 0);
    exec_irq(cpu, 162, dirty, owner);
    expect("SetIntVector reads the low word of D0", exec_irq(cpu, 162, INTB_AUD0, 0), owner);
}

static void test_wait_audio(AROSMoira &cpu, ULONG source, ULONG server)
{
    auto *ctx = cpu.ctx;
    const UWORD bit = 1U << source;
    constexpr ULONG vbr = 0x1000, slot = vbr + (24 + 4) * 4;
    m68k_write32(ctx, slot, 0x900);
    exec_irq(cpu, 168, source, server);
    cpu.write16(0xDFF09C, INTF_SETCLR | bit);
    expect("no deadline for a program vector", m68k_chipset_wait_us(ctx, vbr, 0), 0xFFFFFFFFu);
    expect("the program owns its level 4 vector", m68k_chipset_wait_irq(ctx, vbr, 0), 0);
    expect("Wait leaves the program vector intact", m68k_read32(ctx, slot), 0x900);
    expect("Wait respects IPL 4", m68k_chipset_wait_irq(ctx, 0, 4), 0);
    expect("the audio request is still pending", cpu.read16(0xDFF01E), bit);

    expect("audio IRQ is due without private audio", m68k_chipset_wait_us(ctx, 0, 0), 0);
    expect("a pending audio server is a wait source", m68k_chipset_wait_source(ctx, 0, 0), TRUE);
    const unsigned level = m68k_chipset_wait_irq(ctx, 0, 0);
    expect("Wait dispatches the audio IRQ", level, 4);
    if (level == 4)
    {
        M68KIrqCall call{};
        expect("Wait calls the audio server", m68k_chipset_irq_next(ctx, level, 0, &call), 1);
        expect("Wait selects the registered code", call.code, 0x824);
        expect("Wait passes the server data", call.data, 0x1200);
        expect("Wait passes the audio bit", call.mask, bit);
        expect("the chain finishes", m68k_chipset_irq_next(ctx, level, 0, &call), 0);
        expect("Wait releases the interrupt level", ctx->chipset.irq_active, 0);
    }
    expect("Wait acknowledges the request", cpu.read16(0xDFF01E), 0);
    expect("Wait cannot dispatch the request twice", m68k_chipset_wait_irq(ctx, 0, 0), 0);
    expect("no audio deadline remains", m68k_chipset_wait_us(ctx, 0, 0), 0xFFFFFFFFu);
    exec_irq(cpu, 174, source, server);
    cpu.write16(0xDFF09C, bit);
}

static void test_audio_retry(AROSMoira &cpu)
{
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C, intreqr = 0xDFF01E;

    cpu.sr = 0;
    expect("a missed acknowledgement requests a yield", cpu.ctx->eng_yield_needed, TRUE);
    poll(cpu, 0x900, 1);
    expect("AUD0 stays latched without immediate reentry",
           !cpu.ipl && (cpu.read16(intreqr) & INTF_AUD0), 1);
    poll(cpu, 0x900, 1024);
    expect("the next clock poll retries enabled AUD0", cpu.ipl, 4);
    cpu.write16(intena, INTF_AUD0);
    poll(cpu, 0x900, 1025);
    expect("masking suppresses the retry and preserves AUD0",
           !cpu.ipl && (cpu.read16(intreqr) & INTF_AUD0), 1);
    cpu.write16(intena, INTF_SETCLR | INTF_AUD0);
    poll(cpu, 0x900, 1026);
    expect("unmasking delivers the outstanding request", cpu.ipl, 4);
    expect("the retried handler is entered", start_irq(cpu, 4), 1);
    expect("the retried handler finds AUD0 set", cpu.read16(intreqr) & INTF_AUD0, INTF_AUD0);
    cpu.write16(intreq, INTF_AUD0);
    expect("the handler that cleared AUD0 ends the dispatch", return_irq(cpu, 4, 0), 0);
    cpu.sr = 0;
    poll(cpu, 0x900, 2048);
    expect("the acknowledged request gets no further call",
           !cpu.ipl && !(cpu.read16(intreqr) & INTF_AUD0), 1);
}

static ULONG call68k(M68KEmuContext *, AROSMoira *cpu, ULONG, const ULONG[15], unsigned,
                     UWORD * = nullptr)
{
    ++cpu->wait_calls;
    cpu->wait_entry = cpu->read16(0xDFF01E) & INTF_AUD0;
    if (cpu->wait_ack)
        cpu->write16(0xDFF09C, INTF_AUD0);
    return 0;
}

#include "wait_irqs.inc"

static void test_wait_audio_retry(AROSMoira &cpu)
{
    constexpr ULONG intreq = 0xDFF09C, intreqr = 0xDFF01E;
    auto *ctx = cpu.ctx;

    cpu.write16(intreq, INTF_SETCLR | INTF_AUD0);
    expect("software AUD0 is due without private playback", m68k_chipset_wait_us(ctx, 0, 0), 0);
    M68KEmu_ServiceWaitIRQs(ctx, &cpu);
    expect("Wait calls the handler once with AUD0 pending",
           cpu.wait_calls == 1 && cpu.wait_entry, 1);
    ULONG us = m68k_chipset_wait_us(ctx, 0, 0);
    expect("Wait schedules a finite delay for the latched request",
           us && us != 0xFFFFFFFFu && (cpu.read16(intreqr) & INTF_AUD0), 1);
    cpu.wait_ack = true;
    M68KEmu_ServiceWaitIRQs(ctx, &cpu);
    expect("Wait retries AUD0 once and the handler clears it",
           cpu.wait_calls == 2 && cpu.wait_entry && !(cpu.read16(intreqr) & INTF_AUD0), 1);
    M68KEmu_ServiceWaitIRQs(ctx, &cpu);
    expect("Wait does not repeat the acknowledged request", cpu.wait_calls, 2);
}

static void test_wait_vector_retries(AROSMoira &cpu, ULONG interrupt)
{
    auto *ctx = cpu.ctx;
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C;
    cpu.wait_ack = false;
    for (unsigned source : {INTB_VERTB, INTB_PORTS, INTB_EXTER, INTB_BLIT})
    {
        UWORD bit = 1U << source;
        exec_irq(cpu, 162, source, interrupt);
        cpu.write16(intena, INTF_SETCLR | bit);
        cpu.write16(intreq, INTF_SETCLR | bit);
        unsigned before = cpu.wait_calls;
        M68KEmu_ServiceWaitIRQs(ctx, &cpu);
        ULONG us = m68k_chipset_wait_us(ctx, 0, 0);
        expect("a sole vector left pending has one call and a finite positive deadline",
               cpu.wait_calls == before + 1 && (cpu.read16(0xDFF01E) & bit) &&
               us && us != 0xFFFFFFFFu, 1);
        cpu.write16(intreq, INTF_SETCLR | INTF_AUD0);
        expect("another enabled source is due immediately", m68k_chipset_wait_us(ctx, 0, 0), 0);
        M68KIrqCall call{};
        bool delivered = m68k_chipset_wait_irq_next(ctx, 0, 0) == 4 &&
            m68k_chipset_irq_next(ctx, 4, 0, &call) && call.mask == INTF_AUD0;
        cpu.write16(intreq, INTF_AUD0);
        expect("the unrelated source runs without retrying the first",
               delivered && !m68k_chipset_irq_next(ctx, 4, 0, &call), 1);
        M68KEmu_ServiceWaitIRQs(ctx, &cpu);
        expect("a fresh wait service retries the pending vector", cpu.wait_calls, before + 2);
        cpu.write16(intreq, bit);
        exec_irq(cpu, 162, source, 0);
        if (source == INTB_VERTB || source == INTB_BLIT)
            cpu.write16(intena, bit);
    }
}

static void test_audio_pair(AROSMoira &cpu, ULONG interrupt)
{
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C;

    exec_irq(cpu, 162, INTB_AUD1, interrupt);
    cpu.write16(intena, INTF_SETCLR | INTF_AUD1);
    cpu.write16(intreq, INTF_SETCLR | INTF_AUD0 | INTF_AUD1);
    expect("the first of two audio handlers is entered", start_irq(cpu, 4), 1);
    cpu.write16(intreq, INTF_AUD0 | INTF_AUD1);
    expect("clearing both channels skips the second handler", return_irq(cpu, 4, 0), 0);
    cpu.sr = 0;
    cpu.write16(intena, INTF_AUD1);
    exec_irq(cpu, 162, INTB_AUD1, 0);
}

static void test_exec_irq()
{
    constexpr ULONG intena = 0xDFF09A, intreq = 0xDFF09C, intreqr = 0xDFF01E;
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(0x10000);
    ctx->mem = memory.data();
    ctx->mem_size = memory.size();
    ctx->m68k_sysbase = 0x2000;
    clock_lo = 2000;
    m68k_chipset_start(ctx.get());
    install_chipset_irq(ctx.get());
    AROSMoira cpu(ctx.get());

    constexpr ULONG low = 0x400, high = 0x420, peer = 0x440, extra = 0x460;
    auto server = [&](ULONG addr, BYTE priority, ULONG code, ULONG data) {
        memory[addr + 9] = static_cast<UBYTE>(priority);
        m68k_write32(ctx.get(), addr + 14, data);
        m68k_write32(ctx.get(), addr + 18, code);
    };
    server(low, -30, 0x804, 0x1100);
    server(high, 30, 0x824, 0x1200);
    server(peer, 30, 0x844, 0x1300);
    server(extra, 125, 0x864, 0x1400);

    test_forced_servers(cpu, low, high, peer);
    for (ULONG source = INTB_AUD0; source <= INTB_AUD3; ++source)
        test_wait_audio(cpu, source, high);

    expect("SetIntVector starts with no handler", exec_irq(cpu, 162, INTB_AUD0, low), 0);
    expect("replacement returns the previous guest Interrupt", exec_irq(cpu, 162, INTB_AUD0, high), low);
    expect("invalid pointer leaves the current handler in place", exec_irq(cpu, 162, INTB_AUD0, 0xFFFFFFFEu), high);
    cpu.write16(intreq, INTF_SETCLR | INTF_AUD0);
    poll(cpu, 0x900, 1);
    expect("SetIntVector leaves the source masked", cpu.ipl, 0);
    cpu.write16(intena, INTF_SETCLR | INTF_AUD0);
    poll(cpu, 0x900, 1);
    expect("pending audio reaches its hardware level", cpu.ipl, 4);
    expect("guest level 4 autovector stays in control", enter_vector(cpu, 28, 0x900), 0x900);
    expect("guest vector leaves the request pending", cpu.read16(intreqr), INTF_AUD0);
    expect("default vector calls the replacement handler", start_irq(cpu, 4), 1);
    expect("A0 is the Amiga custom base", cpu.a0, M68KEMU_CUSTOM_BASE);
    expect("A1 is the replacement Interrupt data", cpu.a1, 0x1200);
    expect("A5 is the replacement Interrupt code", cpu.a5, 0x824);
    expect("A6 is the guest SysBase", cpu.a6, ctx->m68k_sysbase);
    expect("D1 is the pending and enabled level mask", cpu.d1, INTF_AUD0);
    expect("a sole handler sees AUD0 on entry", cpu.read16(intreqr), INTF_AUD0);
    expect("sole handler returns through the stub", return_irq(cpu, 4, 0), 0);
    test_audio_retry(cpu);
    m68k_gil_obtain(ctx.get());
    test_wait_audio_retry(cpu);
    test_wait_vector_retries(cpu, high);
    m68k_gil_release(ctx.get());
    test_audio_pair(cpu, low);
    expect("removing a vector returns its guest Interrupt", exec_irq(cpu, 162, INTB_AUD0, 0), high);
    expect("removing it again returns zero", exec_irq(cpu, 162, INTB_AUD0, 0), 0);
    cpu.write16(intreq, INTF_AUD0);

    exec_irq(cpu, 168, INTB_VERTB, low);
    exec_irq(cpu, 168, INTB_VERTB, high);
    exec_irq(cpu, 168, INTB_VERTB, peer);
    exec_irq(cpu, 168, INTB_VERTB, high);
    expect("AddIntServer enables VBlank", cpu.read16(0xDFF01C) & INTF_VERTB, INTF_VERTB);
    cpu.write16(intreq, INTF_SETCLR | INTF_VERTB);
    poll(cpu, 0x900, 1);
    expect("VBlank raises level 3", cpu.ipl, 3);
    expect("VBlank has an Exec chain", start_irq(cpu, 3), 1);
    expect("highest priority is first", cpu.a5, 0x824);
    expect("VBlank stays latched while the chain runs", cpu.read16(intreqr), INTF_VERTB);
    expect("zero result continues the chain", return_irq(cpu, 3, 0), 1);
    expect("equal priority preserves insertion order", cpu.a5, 0x844);
    expect("lower signed priority comes last", return_irq(cpu, 3, 0), 1);
    expect("negative priority handler is selected", cpu.a5, 0x804);
    expect("a duplicate registration did not add a callback", return_irq(cpu, 3, 0), 0);
    expect("Exec acknowledges VBlank at the end", cpu.read16(intreqr), 0);

    cpu.write16(intreq, INTF_SETCLR | INTF_VERTB);
    expect("the program takes level 3 first", enter_vector(cpu, 27, 0x900), 0x900);
    cpu.sr = 0x2300;
    cpu.setPC0(M68KEMU_IRQ_FIRST);
    poll(cpu, M68KEMU_IRQ_FIRST, 1);
    expect("a jump to the old vector starts the VBlank chain",
           cpu.getPC0() == M68KEMU_IRQ_CALL && cpu.a5 == 0x824 && cpu.d1 == INTF_VERTB, 1);
    expect("claiming the chained VBlank ends the dispatch", return_irq(cpu, 3, 1), 0);
    expect("the chained VBlank is acknowledged", cpu.read16(intreqr), 0);
    cpu.setPC0(M68KEMU_IRQ_FIRST);
    poll(cpu, M68KEMU_IRQ_FIRST, 1);
    expect("with no request the stub restores the registers before RTE", cpu.getPC0(), M68KEMU_IRQ_EXIT);

    /* Exec tests the Z flag after jsr (a5), not D0. */
    cpu.write16(intreq, INTF_SETCLR | INTF_VERTB);
    expect("the flag cases start the VBlank chain", start_irq(cpu, 3), 1);
    expect("D0 = 0 with Z clear claims the chain", return_irq(cpu, 3, 0, 0), 0);
    expect("the chain claimed by Z clear is acknowledged", cpu.read16(intreqr), 0);
    cpu.write16(intreq, INTF_SETCLR | INTF_VERTB);
    expect("the VBlank chain starts again", start_irq(cpu, 3), 1);
    expect("D0 != 0 with Z set continues the chain", return_irq(cpu, 3, 1, 1), 1);
    expect("the next server follows the Z set return", cpu.a5, 0x844);
    expect("the last server runs after it", return_irq(cpu, 3, 0), 1);
    expect("the chain ends after the last server", return_irq(cpu, 3, 0), 0);

    exec_irq(cpu, 174, INTB_VERTB, extra);
    cpu.write16(intreq, INTF_SETCLR | INTF_VERTB);
    expect("removing an unrelated node preserves the chain", start_irq(cpu, 3), 1);
    expect("a non-zero result claims the chain", return_irq(cpu, 3, 1), 0);
    expect("claimed VBlank is acknowledged", cpu.read16(intreqr), 0);
    exec_irq(cpu, 168, INTB_COPER, extra);
    cpu.write16(intreq, INTF_SETCLR | INTF_COPER | INTF_VERTB);
    expect("pending Copper and VBlank share level 3", start_irq(cpu, 3), 1);
    expect("Copper is dispatched first", cpu.a5, 0x864);
    expect("D1 contains both enabled requests", cpu.d1, INTF_COPER | INTF_VERTB);
    expect("claiming Copper leaves a separate VBlank chain", return_irq(cpu, 3, 1), 1);
    expect("VBlank still runs after Copper is claimed", cpu.a5, 0x824);
    expect("claiming VBlank finishes level 3", return_irq(cpu, 3, 1), 0);
    exec_irq(cpu, 174, INTB_COPER, extra);
    cpu.write16(intreq, INTF_COPER | INTF_VERTB);

    exec_irq(cpu, 174, INTB_VERTB, high);
    exec_irq(cpu, 174, INTB_VERTB, low);
    cpu.write16(intreq, INTF_SETCLR | INTF_VERTB);
    expect("removing two nodes leaves the third", start_irq(cpu, 3), 1);
    expect("only the unremoved node is called", cpu.a5, 0x844);
    expect("chain ends after the remaining server", return_irq(cpu, 3, 0), 0);
    exec_irq(cpu, 174, INTB_VERTB, peer);
    cpu.write16(intreq, INTF_SETCLR | INTF_VERTB);
    poll(cpu, 0x800, 1);
    expect("removing last VBlank server masks its source", cpu.ipl, 0);
    cpu.write16(intreq, INTF_VERTB);

    for (unsigned chip = 0; chip < 2; chip++)
    {
        const ULONG source = chip ? INTB_EXTER : INTB_PORTS;
        const UWORD bit = 1U << source;
        const unsigned level = chip ? 6 : 2;
        cpu.d0 = 0;
        cpu.a1 = peer;
        if (chip)
            ciab_AddICRVector(ctx.get(), &cpu);
        else
            ciaa_AddICRVector(ctx.get(), &cpu);
        exec_irq(cpu, 168, source, low);
        exec_irq(cpu, 168, source, extra);
        cpu.write8(cia_reg(chip, 4), 0);
        cpu.write8(cia_reg(chip, 5), 0);
        cpu.write8(cia_reg(chip, 14), 9);  /* start one-shot Timer A */
        ++clock_lo;
        poll(cpu, 0x900, 1024);
        expect("CIA one-shot raises its Paula level", cpu.ipl, level);
        expect("CIA line enters the Exec chain", start_irq(cpu, level), 1);
        expect("priority above the CIA resource runs first", cpu.a5, 0x864);
        expect("the resource callback runs next", return_irq(cpu, level, 0), 1);
        expect("the resource supplies its own handler", cpu.a5, 0x844);
        expect("the resource does not claim the Exec chain", return_irq(cpu, level, 1), 1);
        expect("low-priority Exec server runs after CIA", cpu.a5, 0x804);
        expect("low server receives its Interrupt data", cpu.a1, 0x1100);
        expect("CIA level ends after the low server", return_irq(cpu, level, 0), 0);
        expect("CIA Paula request is acknowledged", cpu.read16(intreqr) & bit, 0);
        cpu.write8(cia_reg(chip, 13), 0x82);
        cpu.write8(cia_reg(chip, 6), 0);
        cpu.write8(cia_reg(chip, 7), 0);
        cpu.write8(cia_reg(chip, 15), 9);  /* Timer B with no resource vector */
        ++clock_lo;
        poll(cpu, 0x900, 1024);
        expect("raw CIA request enters the shared chain", start_irq(cpu, level), 1);
        expect("guest server can read raw CIA flags", cpu.read8(cia_reg(chip, 13)), 0x82);
        expect("guest claim ends the raw CIA chain", return_irq(cpu, level, 1), 0);
        expect("ICR read and Paula ack clear the raw request", cpu.read16(intreqr) & bit, 0);

        exec_irq(cpu, 174, source, low);
        exec_irq(cpu, 174, source, extra);
        expect("removing guest servers keeps CIA resource enabled", cpu.read16(0xDFF01C) & bit, bit);
        cpu.write16(intreq, bit);
    }

    m68k_chipset_close(ctx.get());
}

static void test_paula(const AROSMoira &cpu, const AROSMoira &other)
{
    auto *ctx = cpu.ctx;
    audio_memory = ctx->mem;
    cpu.write16(0xDFF096, 0x8001);
    expect("DMACONR retains channel bit before audio attach", cpu.read16(0xDFF002), 1);
    IOAudio holder = {};
    holder.ioa_Request.io_Device = &audio_device;
    holder.ioa_Request.io_Unit = reinterpret_cast<struct Unit *>(1);
    holder.ioa_AllocKey = 0x35;
    m68k_paula_attach(ctx, &holder.ioa_Request);
    cpu.write16(0xDFF0A0, 0xFFE0);
    cpu.write16(0xDFF0A2, 0x0201);
    cpu.write16(0xDFF0A4, 4);
    cpu.write16(0xDFF0A6, 321);
    cpu.write16(0xDFF0A8, 0xFF);
    cpu.write16(0xDFF096, 0xF803);
    expect("DMACONR ignores writes to status and reserved bits", cpu.read16(0xDFF002), 3);
    expect("selected channels are silent with DMAEN clear", audio_events.size(), 0);
    expect("other context DMA is idle", other.read16(0xDFF002), 0);
    cpu.write8(0xDFF096, 0x82);
    expect("even DMACON byte sets DMAEN and other mirrored bits", cpu.read16(0xDFF002), 0x283);
    expect("DMACONR high byte", cpu.read8(0xDFF002), 2);
    expect("DMACONR low byte", cpu.read8(0xDFF003), 0x83);
    expect("DMAEN starts only the allocated channel", audio_events.size(), 1);
    cpu.write16(0xDFF096, 0x8203);
    expect("setting enabled bits again does not restart output", audio_events.size(), 1);
    cpu.write8(0xDFF097, 0x02);
    expect("odd DMACON byte clears DMAEN and AUD1", cpu.read16(0xDFF002), 0x81);
    expect("clearing DMAEN flushes active output", audio_events.size(), 2);
    cpu.write16(0xDFF096, 0x8200);
    expect("restoring DMAEN restarts retained AUD0 selection", audio_events.size(), 3);
    cpu.write16(0xDFF0A2, 0x0223);
    cpu.write16(0xDFF0A4, 3);
    cpu.write16(0xDFF0A6, 400);
    cpu.write16(0xDFF0A8, 7);
    expect("quick period and volume controls skip WaitIO", pervol_waits, 0);
    cpu.write16(0xDFF096, 1);
    expect("clearing AUD0 leaves DMAEN and Copper selected", cpu.read16(0xDFF002), 0x280);
    cpu.write16(0xDFF0A0, 0);
    cpu.write16(0xDFF0A2, 0xFFFF);
    cpu.write16(0xDFF0A4, 2);
    cpu.write16(0xDFF096, 0x8001);
    expect("out-of-range sample leaves the channel selected", cpu.read16(0xDFF002), 0x281);
    expect("out-of-range span emits no additional write", audio_events.size(), 7);
    m68k_paula_free(ctx);
    expect("DMACONR retains control bits after detach", cpu.read16(0xDFF002), 0x281);
    cpu.write16(0xDFF096, 0x07FF);
    expect("DMACON clear while detached", cpu.read16(0xDFF002), 0);
    constexpr ULONG quick = ADIOF_PERVOL | IOF_QUICK;
    const AudioEvent golden[] = {
        {CMD_WRITE,    1, 0x35, ADIOF_PERVOL, 0x200, 8, 321, 64, 1},
        {CMD_FLUSH,    1, 0x35, quick,        0,     0, 321, 64, 0},
        {CMD_WRITE,    1, 0x35, ADIOF_PERVOL, 0x200, 8, 321, 64, 1},
        {CMD_WRITE,    1, 0x35, ADIOF_PERVOL, 0x222, 6, 321, 64, 0},
        {ADCMD_PERVOL, 1, 0x35, quick,        0,     0, 400, 64, 0},
        {ADCMD_PERVOL, 1, 0x35, quick,        0,     0, 400,  7, 0},
        {CMD_FLUSH,    1, 0x35, quick,        0,     0, 400,  7, 0},
        {CMD_FLUSH,    1, 0x35, quick,        0,     0, 400,  7, 0}
    };
    const char *fields[] = {"command", "unit", "key", "flags", "offset", "length",
                            "period", "volume", "cycles"};
    expect("native Paula requests including detach flush", audio_events.size(), std::size(golden));
    for (unsigned i = 0; i < std::size(golden) && i < audio_events.size(); ++i)
        for (unsigned j = 0; j < golden[i].size(); ++j)
        {
            char label[32];
            std::snprintf(label, sizeof(label), "BeginIO event %u %s", i, fields[j]);
            expect(label, audio_events[i][j], golden[i][j]);
        }
}

static void complete_audio(unsigned ch, BYTE error = 0)
{
    expect("native channel has a write to complete", audio_pending[ch] != nullptr, 1);
    if (auto *io = audio_pending[ch])
    {
        io->io_Error = error;
        if (error == ADIOERR_NOALLOCATION)
            io->io_Unit = nullptr;
        next_audio(ch);
    }
}

static void expect_pcm_write(unsigned index, const AudioEvent &golden)
{
    bool present = index < audio_events.size();
    const AudioEvent actual = present ? audio_events[index] : AudioEvent{};
    expect("PCM write exists", present, 1);
    for (unsigned field = 0; field < golden.size(); ++field)
    {
        char label[32];
        std::snprintf(label, sizeof(label), "PCM write %u field %u", index, field);
        expect(label, actual[field], golden[field]);
    }
}

/* The program holds AUD0 and writes its loop on every tick, as players do. */
static void test_held_loop()
{
    constexpr ULONG dmacon = 0xDFF096, aud0 = 0xDFF0A0;
    constexpr ULONG sample = 0x2000, loop = 0x2010, other_loop = 0x2400;
    constexpr ULONG key = 0x51;
    const IPTR channel = 1;
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(0x10000);
    ctx->mem = audio_memory = memory.data();
    ctx->mem_size = memory.size();
    AROSMoira cpu(ctx.get());
    IOAudio holder = {};
    holder.ioa_Request.io_Device = &audio_device;
    holder.ioa_Request.io_Unit = reinterpret_cast<struct Unit *>(channel);
    holder.ioa_AllocKey = key;
    audio_async = true;
    m68k_paula_attach(ctx.get(), &holder.ioa_Request);
    auto write_loop = [&](ULONG address, UWORD words) {
        cpu.write16(aud0, address >> 16);
        cpu.write16(aud0 + 2, address & 0xFFFF);
        cpu.write16(aud0 + 4, words);
    };
    auto tick = [&](ULONG address, UWORD words) {
        for (unsigned i = 0; i < 100; ++i)
            write_loop(address, words);
    };
    auto start = [&] {
        write_loop(sample, 0x100);
        cpu.write16(aud0 + 6, 320);
        cpu.write16(aud0 + 8, 40);
        audio_events.clear();
        cpu.write16(dmacon, 0x8201);
        audio_aborts = 0;
    };
    start();
    expect_pcm_write(0, {CMD_WRITE, 1, key, ADIOF_PERVOL, sample, 0x200, 320, 40, 1});
    tick(loop, 0xF8);
    expect("a loop written during the first pass is sent once", audio_events.size(), 2);
    expect_pcm_write(1, {CMD_WRITE, 1, key, 0, loop, 0x1F0, 320, 40, 0});
    cpu.write16(aud0 + 6, 160);
    expect("a period change leaves the waiting loop alone",
           audio_events.size() == 3 && audio_events[2][0] == ADCMD_PERVOL && !audio_aborts, 1);
    write_loop(other_loop, 0x20);
    expect("another loop replaces the one that waits",
           audio_events.size() == 4 && audio_aborts == 1 && audio_waiting[0].size() == 1, 1);
    expect_pcm_write(3, {CMD_WRITE, 1, key, 0, other_loop, 0x40, 160, 40, 0});
    write_loop(loop, 0xF8);
    audio_events.clear();
    audio_aborts = 0;
    complete_audio(0);
    auto *playing = audio_pending[0];
    expect("the loop follows the first pass", playing != nullptr, 1);
    tick(loop, 0xF8);
    expect("a playing loop is neither aborted nor sent again",
           audio_events.empty() && !audio_aborts && audio_pending[0] == playing, 1);
    write_loop(0xFFFE, 4);
    expect("a loop outside memory leaves the playing one alone",
           audio_events.empty() && !audio_aborts && audio_pending[0] == playing, 1);
    tick(other_loop, 0x20);
    expect("another loop waits for the end of the pass that plays",
           audio_events.size() == 2 && !audio_aborts && audio_pending[0] == playing &&
           audio_waiting[0].size() == 1 && audio_finishing == playing, 1);
    expect_pcm_write(0, {CMD_WRITE, 1, key, 0, other_loop, 0x40, 160, 40, 0});
    expect_pcm_write(1, {ADCMD_FINISH, 1, key, ADIOF_SYNCCYCLE | IOF_QUICK, 0, 0, 160, 40, 0});
    tick(loop, 0x40);
    expect("a third loop replaces the one that waits",
           audio_events.size() == 3 && audio_aborts == 1 && audio_pending[0] == playing &&
           audio_waiting[0].size() == 1, 1);
    expect_pcm_write(2, {CMD_WRITE, 1, key, 0, loop, 0x80, 160, 40, 0});
    complete_audio(0, IOERR_ABORTED);
    playing = audio_pending[0];
    tick(loop, 0x40);
    expect("the new loop plays on", playing && audio_events.size() == 3 && audio_aborts == 1 &&
           audio_pending[0] == playing, 1);
    write_loop(other_loop, 0x20);
    expect("the next loop waits in turn",
           audio_events.size() == 5 && audio_aborts == 1 && audio_pending[0] == playing &&
           audio_waiting[0].size() == 1 && audio_finishing == playing, 1);
    cpu.write16(dmacon, 1);
    expect("DMA off ends every write", !audio_pending[0] && audio_waiting[0].empty(), 1);

    start();
    complete_audio(0);
    audio_events.clear();
    tick(loop, 0xF8);
    expect("a loop written after the first pass is sent once", audio_events.size(), 1);
    expect_pcm_write(0, {CMD_WRITE, 1, key, ADIOF_PERVOL, loop, 0x1F0, 320, 40, 0});
    complete_audio(0, IOERR_ABORTED);
    write_loop(loop, 0xF8);
    expect("a loop that failed is sent again", audio_events.size(), 2);

    /* The control request could not be allocated. */
    auto &held = ctx->chipset.paula->ch[0];
    FreeMem(held.ctl, sizeof(*held.ctl));
    held.ctl = nullptr;
    audio_events.clear();
    write_loop(other_loop, 0x20);
    expect("without a control request another loop starts at once",
           audio_events.size() == 1 && audio_waiting[0].empty() && audio_pending[0] &&
           reinterpret_cast<IOAudio *>(audio_pending[0])->ioa_Data == memory.data() + other_loop, 1);
    m68k_paula_free(ctx.get());
    expect("no write is left after the free", !audio_pending[0] && audio_waiting[0].empty(), 1);
    audio_async = false;
}

static void test_native_ntsc_periods()
{
    constexpr ULONG aud0 = 0xDFF0A0, dmacon = 0xDFF096, sample = 0x2000;
    constexpr ULONG key = 0x51, quick = ADIOF_PERVOL | IOF_QUICK;
    const IPTR channel = 1;
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(0x10000);
    ctx->mem = audio_memory = memory.data();
    ctx->mem_size = memory.size();
    AROSMoira cpu(ctx.get());
    IOAudio holder = {};
    holder.ioa_Request.io_Device = &audio_device;
    holder.ioa_Request.io_Unit = reinterpret_cast<struct Unit *>(channel);
    holder.ioa_AllocKey = key;
    gfx_base.DisplayFlags = 0;
    m68k_paula_attach(ctx.get(), &holder.ioa_Request);
    cpu.write16(aud0 + 2, sample);
    cpu.write16(aud0 + 4, 4);
    cpu.write16(aud0 + 6, 321);
    cpu.write16(aud0 + 8, 40);
    audio_events.clear();
    cpu.write16(dmacon, 0x8201);
    expect_pcm_write(0, {CMD_WRITE, 1, key, ADIOF_PERVOL, sample, 8, 324, 40, 1});
    const UWORD periods[][2] = {{400, 404}, {100, 125}, {0, 65535}, {65000, 65535}};
    for (const auto &period : periods)
    {
        audio_events.clear();
        cpu.write16(aud0 + 6, period[0]);
        expect("a period control counts native clocks", audio_events.size() == 1 &&
               audio_events[0] == AudioEvent{ADCMD_PERVOL, 1, key, quick, 0, 0, period[1], 40, 0}, 1);
        expect("the register keeps the PAL period", ctx->chipset.paula->ch[0].per, period[0]);
    }
    m68k_paula_free(ctx.get());
    gfx_base.DisplayFlags = PAL;
    audio_events.clear();
}

static void test_register_pcm()
{
    constexpr ULONG dmacon = 0xDFF096, intena = 0xDFF09A, intreqr = 0xDFF01E;
    constexpr UWORD dma_set = 0x8000, dma_master = 0x0200;
    constexpr UWORD dma_aud0 = 1U << 0, dma_aud2 = 1U << 2, dma_aud3 = 1U << 3;
    constexpr ULONG aud0 = 0xDFF0A0, aud2 = 0xDFF0C0, aud3 = 0xDFF0D0;
    constexpr ULONG sample = M68KEMU_HEAP_BASE + 0x20, handler = 0x900;
    constexpr ULONG loop = sample + 0x40, interrupt = 0x400;
    constexpr ULONG audio_bits = INTF_AUD0 | INTF_AUD1 | INTF_AUD2 | INTF_AUD3;
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(M68KEMU_CHIP_END + 0x10000);
    ctx->mem = memory.data();
    ctx->mem_size = memory.size();
    ctx->m68k_sysbase = 0x2000;
    m68k_chipset_start(ctx.get());
    install_chipset_irq(ctx.get());
    AROSMoira cpu(ctx.get());

    audio_events.clear();
    audio_memory = ctx->mem;
    audio_async = true;
    audio_busy = true;
    unsigned ports_before_open = allocated_ports;

    auto set_sample = [&](ULONG reg, ULONG addr, UWORD words) {
        cpu.write16(reg, addr >> 16);
        cpu.write16(reg + 2, addr & 0xFFFF);
        cpu.write16(reg + 4, words);
    };
    auto audio_poll = [&] { poll(cpu, handler, 1024); };

    m68k_write32(ctx.get(), interrupt + 14, 0x1234);
    m68k_write32(ctx.get(), interrupt + 18, handler);
    exec_irq(cpu, 162, INTB_AUD0, interrupt);
    cpu.write16(intena, INTF_SETCLR | INTF_AUD0);
    cpu.write16(dmacon, dma_master);
    set_sample(aud2, 0x400, 1);
    cpu.write16(dmacon, dma_set | dma_master | dma_aud2);
    expect("the reserved area below the program chip heap cannot open audio", audio_opens, 0);
    cpu.write16(dmacon, dma_master);
    set_sample(aud2, M68KEMU_CHIP_END - 2, 2);
    cpu.write16(dmacon, dma_set | dma_master | dma_aud2);
    expect("a span crossing the chip ceiling cannot open audio", audio_opens, 0);
    expect("a span crossing the chip ceiling cannot submit a write", audio_events.size(), 0);

    cpu.write16(dmacon, dma_master | dma_aud2);
    set_sample(aud0, sample | 1, 4);
    cpu.write16(aud0 + 6, 321);
    cpu.write16(aud0 + 8, 37);
    cpu.write16(dmacon, dma_set | dma_aud0);
    expect("channel selection with master clear leaves audio closed", audio_opens, 0);
    cpu.write16(dmacon, dma_set | dma_master | dma_aud0);
    expect("register DMA attempts a native allocation", audio_opens, 1);
    expect("failed allocation submits no write", audio_events.size(), 0);
    audio_poll();
    expect("a failed allocation is not retried on each CPU poll", audio_opens, 1);
    expect("failed allocation raises no audio IRQ", cpu.read16(intreqr) & audio_bits, 0);

    audio_busy = false;
    cpu.write16(dmacon, dma_master);
    cpu.write16(dmacon, dma_set | dma_master | dma_aud0);
    expect("a new DMA enable retries the allocation", audio_opens, 2);
    expect("register-driven audio open allocates no user signal port", allocated_ports, ports_before_open);
    expect("native open requests the four Paula channels", audio_open_mask, 0x0F);
    expect("native open does not preempt another allocation", audio_open_priority - ADALLOC_MINPREC, 0);
    expect("AUD0 DMA alone submits one native write", audio_events.size(), 1);
    expect_pcm_write(0, {CMD_WRITE, 1, audio_key, ADIOF_PERVOL, sample, 8, 321, 37, 1});

    cpu.write16(dmacon, dma_set | dma_aud2);
    expect("invalid AUD2 span is refused with native audio already open", audio_events.size(), 1);
    set_sample(aud3, M68KEMU_CHIP_END - 0x20000, 0);
    cpu.write16(aud3 + 6, 500);
    cpu.write16(aud3 + 8, 6);
    cpu.write16(dmacon, dma_set | dma_aud3);
    expect("valid AUD3 submits one additional write", audio_events.size(), 2);
    expect_pcm_write(1, {CMD_WRITE, 8, audio_key, ADIOF_PERVOL, M68KEMU_CHIP_END - 0x20000,
                         0x20000, 500, 6, 1});
    audio_poll();
    expect("active native requests do not raise an early IRQ", cpu.read16(intreqr) & audio_bits, 0);
    expect("the guest wait path polls in-flight PCM", m68k_chipset_wait_us(ctx.get(), 0, 0), 1000);

    expect("playing audio with a handler is a wait source",
           m68k_chipset_wait_source(ctx.get(), 0, 0), TRUE);
    expect("the CPU mask hides the audio source", m68k_chipset_wait_source(ctx.get(), 0, 4), FALSE);
    cpu.write16(intena, INTF_AUD0);
    expect("private audio still needs polling", m68k_chipset_wait_us(ctx.get(), 0, 0), 1000);
    expect("polling alone is no wait source", m68k_chipset_wait_source(ctx.get(), 0, 0), FALSE);
    cpu.write16(intena, INTF_SETCLR | INTF_AUD0);

    complete_audio(0);
    audio_poll();
    expect("AUD0 completion latches only the AUD0 IRQ", cpu.read16(intreqr) & audio_bits, INTF_AUD0);
    expect("AUD0 completion requests hardware level 4", cpu.ipl, 4);
    audio_poll();
    expect("reload waits for an enabled IRQ to enter its handler", audio_events.size(), 2);
    expect("level 4 enters the installed Exec vector", start_irq(cpu, 4), 1);
    expect("the registered audio handler is selected", cpu.a5, handler);
    expect("the audio handler receives its data", cpu.a1, 0x1234);
    expect("the vector gets the AUD0 request mask", cpu.d1, INTF_AUD0);
    expect("private AUD0 is pending on entry", cpu.read16(intreqr) & audio_bits, INTF_AUD0);
    cpu.write16(0xDFF09C, INTF_AUD0);
    cpu.write16(aud0, loop >> 16);
    audio_poll();
    expect("reload waits while the handler is still running", audio_events.size(), 2);
    cpu.write16(aud0 + 2, loop & 0xFFFF);
    cpu.write16(aud0 + 4, 3);
    cpu.write16(aud0 + 6, 400);
    cpu.write16(aud0 + 8, 12);
    expect("handler writes only update the reload registers", audio_events.size(), 2);
    expect("the audio handler returns through Exec", return_irq(cpu, 4, 0), 0);
    cpu.sr = 0;
    audio_poll();
    expect("reload submits one new write", audio_events.size(), 3);
    expect_pcm_write(2, {CMD_WRITE, 1, audio_key, ADIOF_PERVOL, loop, 6, 400, 12, 1});

    complete_audio(3);
    expect("the wait path leaves a masked PCM IRQ pending", m68k_chipset_wait_irq(ctx.get(), 0, 0), 0);
    expect("masked AUD3 completion still latches INTREQ", cpu.read16(intreqr) & audio_bits, INTF_AUD3);
    expect("masked AUD3 completion does not assert IPL", cpu.ipl, 0);
    complete_audio(0);
    expect("the wait path dispatches an audio completion", m68k_chipset_wait_irq(ctx.get(), 0, 0), 4);
    struct M68KIrqCall call = {};
    expect("the wait path calls the same Exec vector", m68k_chipset_irq_next(ctx.get(), 4, 0, &call), 1);
    expect("the wait path selects the same handler", call.code, handler);
    expect("Wait delivers private AUD0 alongside masked AUD3",
           cpu.read16(intreqr) & audio_bits, INTF_AUD0 | INTF_AUD3);
    cpu.write16(0xDFF09C, INTF_AUD0);
    expect("the wait dispatcher finishes the audio handler", m68k_chipset_irq_next(ctx.get(), 4, 0, &call), 0);
    expect_pcm_write(3, {CMD_WRITE, 8, audio_key, ADIOF_PERVOL, M68KEMU_CHIP_END - 0x20000,
                         0x20000, 500, 6, 1});
    audio_poll();
    expect_pcm_write(4, {CMD_WRITE, 1, audio_key, ADIOF_PERVOL, loop, 6, 400, 12, 1});
    complete_audio(0, ADIOERR_NOALLOCATION);
    audio_poll();
    expect("an errored write does not raise an IRQ", cpu.read16(intreqr) & audio_bits, INTF_AUD3);
    cpu.write16(dmacon, dma_master);
    expect("DMA master clear aborts the pending write", audio_aborts, 1);
    cpu.write16(0xDFF09C, INTF_AUD3);
    audio_poll();
    expect("no audio request before the first word ends", cpu.read16(intreqr) & audio_bits, 0);
    cpu.write16(dmacon, dma_set | dma_master | dma_aud0);
    expect("restart replaces the lost allocation", audio_opens, 3);
    m68k_paula_free(ctx.get());
    expect("teardown drains all remaining writes", audio_aborts, 3);
    expect("each owned allocation closes once", audio_closes, 2);

    audio_async = false;
    m68k_chipset_close(ctx.get());
}

#include "test_audio_allocations.inc"
#include "test_audio_vector.inc"

static void test_paula_dma_stop()
{
    constexpr ULONG dmacon = 0xDFF096, intena = 0xDFF09A, intreq = 0xDFF09C, intreqr = 0xDFF01E;
    constexpr ULONG aud0 = 0xDFF0A0, aud1 = 0xDFF0B0, aud2 = 0xDFF0C0, aud3 = 0xDFF0D0;
    constexpr ULONG sample = M68KEMU_HEAP_BASE, node = 0x400, handler = 0x900;
    constexpr UWORD audio = INTF_AUD0 | INTF_AUD1 | INTF_AUD2 | INTF_AUD3;
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(M68KEMU_CHIP_END);
    ctx->mem = audio_memory = memory.data();
    ctx->mem_size = memory.size();
    clock_lo = 1000;
    clock_hi = 0;
    clock_hz = clock_frequency;
    audio_async = true;
    m68k_chipset_start(ctx.get());
    install_chipset_irq(ctx.get());
    AROSMoira cpu(ctx.get());
    for (unsigned ch = 0; ch < 4; ++ch)
    {
        ULONG reg = aud0 + ch * 16;
        cpu.write16(reg, sample >> 16);
        cpu.write16(reg + 2, sample & 0xFFFF);
        cpu.write16(reg + 4, 4);
        cpu.write16(reg + 6, 320);
    }
    auto requests = [&] { return cpu.read16(intreqr) & audio; };
    auto stop = [&](UWORD channels, UWORD period) {
        cpu.write16(dmacon, 0x8000 | channels);
        for (unsigned ch = 0; ch < 4; ++ch)
            if (channels & (1U << ch))
                cpu.write16(aud0 + ch * 16 + 6, period);
        cpu.write16(intreq, channels << INTB_AUD0);
        cpu.write16(dmacon, channels);
    };

    /* The device plays period 1 as 124: words end at 49.6 and 99.2 ticks. */
    for (UWORD channels : {1, 15})
    {
        cpu.write16(intreq, INTF_SETCLR | (channels << INTB_AUD0));
        stop(channels, 1);
        auto events = audio_events.size();
        auto wakes = chipset_wakeups;
        expect("period 1 starts with no audio request", requests(), 0);
        clock_lo += 49;
        expect("a stopped word is not timed below the shortest period", requests(), 0);
        clock_lo += 51;
        expect("two short words request just the stopped channels",
               requests(), channels << INTB_AUD0);
        expect("the word end wakes chipset waiters", chipset_wakeups - wakes, 1);
        cpu.write16(intreq, audio);
        clock_lo += 100;
        expect("the second word already went idle", requests(), 0);
        expect("word timing submits no native writes", audio_events.size(), events);
    }

    /* Word ends at 128.4, 256.8 and 385.2 ticks, measured from DMACON. */
    stop(1, 321);
    clock_lo += 128;
    expect("the first word is still running at tick 128", requests(), 0);
    ++clock_lo;
    expect("ordinary period rounds up to tick 129", requests(), INTF_AUD0);
    cpu.write16(intreq, INTF_AUD0);
    clock_lo += 127;
    expect("the second word is still running at tick 256", requests(), 0);
    ++clock_lo;
    expect("clearing AUD0 permits a second request at tick 257", requests(), INTF_AUD0);
    clock_lo += 129;
    expect("the second request remains pending at idle", requests(), INTF_AUD0);
    cpu.write16(intreq, INTF_AUD0);
    clock_lo += 129;
    expect("a pending second request stops further requests", requests(), 0);

    stop(1, 0);
    clock_lo += 26214;
    expect("period zero is still running at tick 26214", requests(), 0);
    ++clock_lo;
    expect("period zero takes 131072 colour clocks", requests(), INTF_AUD0);
    cpu.write16(dmacon, 0x8003);
    cpu.write16(intreq, INTF_SETCLR | INTF_AUD0);
    cpu.write16(aud0 + 6, 200);
    cpu.write16(aud1 + 6, 200);
    cpu.write16(dmacon, 3);  /* AUD0 still pending, AUD1 clear */
    clock_lo += 80;
    expect("AUD1 joins the pending AUD0 request", requests(), INTF_AUD0 | INTF_AUD1);
    cpu.write16(intreq, audio);
    clock_lo += 80;
    expect("only the channel clear at the first word end continues", requests(), INTF_AUD1);
    clock_lo += 80;
    expect("AUD1 remains latched at idle", requests(), INTF_AUD1);
    cpu.write16(intreq, audio);

    auto catch_up = [&](bool step) {
        stop(1, 200);
        for (unsigned word = 1; word <= 4; ++word)
        {
            clock_lo += 80;
            if (step)
                expect("each observed word leaves AUD0 pending", requests(), INTF_AUD0);
        }
        if (!step)
            expect("one late read finds AUD0 pending", requests(), INTF_AUD0);
        cpu.write16(intreq, INTF_AUD0);
        clock_lo += 80;
        expect(step ? "stepped reads leave AUD0 idle" : "one late read leaves AUD0 idle", requests(), 0);
    };
    catch_up(true);
    catch_up(false);

    /* AUD0's handler spans the next word without a poll or register access. */
    constexpr ULONG node1 = 0x420, handler1 = 0x920;
    m68k_write32(ctx.get(), node + 18, handler);
    m68k_write32(ctx.get(), node1 + 18, handler1);
    exec_irq(cpu, 162, INTB_AUD0, node);
    exec_irq(cpu, 162, INTB_AUD1, node1);
    cpu.write16(intena, INTF_SETCLR | INTF_AUD0 | INTF_AUD1);
    stop(3, 200);
    clock_lo += 80;
    M68KIrqCall call{};
    expect("both stopped channels reach level 4", m68k_chipset_wait_irq(ctx.get(), 0, 0), 4);
    expect("Exec offers the first vector", m68k_chipset_irq_next(ctx.get(), 4, 0, &call), 1);
    expect("AUD0 runs first", call.code, handler);
    expect("both requests were pending at entry", call.mask, INTF_AUD0 | INTF_AUD1);
    expect("a sole vector sees both requests before clearing its own", ctx->chipset.intreq & audio,
           INTF_AUD0 | INTF_AUD1);
    cpu.write16(intreq, INTF_AUD0);
    expect("only AUD1 is still pending", ctx->chipset.intreq & audio, INTF_AUD1);
    clock_lo += 81;
    expect("Exec offers the second vector", m68k_chipset_irq_next(ctx.get(), 4, 0, &call), 1);
    expect("AUD1 runs second", call.code, handler1);
    cpu.write16(intreq, INTF_AUD1);
    expect("only AUD0 requested again during the handler", ctx->chipset.intreq & audio, INTF_AUD0);
    expect("the new AUD0 request waits for the next dispatch",
           m68k_chipset_irq_next(ctx.get(), 4, 0, &call), 0);
    clock_lo += 80;
    expect("the late acknowledgement leaves AUD1 idle", requests(), INTF_AUD0);
    cpu.write16(intena, INTF_AUD0 | INTF_AUD1);
    exec_irq(cpu, 162, INTB_AUD0, 0);
    exec_irq(cpu, 162, INTB_AUD1, 0);

    /* Shared requests stay latched until the chain finishes or its task exits. */
    exec_irq(cpu, 168, INTB_AUD0, node);
    for (bool drop : {false, true})
    {
        stop(1, 200);
        clock_lo += 80;
        expect("the stopped channel reaches its server", m68k_chipset_wait_irq(ctx.get(), 0, 0), 4);
        expect("Exec offers the audio server", m68k_chipset_irq_next(ctx.get(), 4, 0, &call), 1);
        clock_lo += 81;
        if (drop)
            m68k_chipset_irq_task_drop(ctx.get(), FindTask(NULL));
        else
            expect("the audio chain finishes", m68k_chipset_irq_next(ctx.get(), 4, 0, &call), 0);
        clock_lo += 80;
        expect(drop ? "dropping the chain leaves AUD0 idle" : "ending the chain leaves AUD0 idle",
               requests(), 0);
    }
    exec_irq(cpu, 174, INTB_AUD0, node);

    /* The program puts the old, empty vector back before it masks AUD0. */
    exec_irq(cpu, 162, INTB_AUD0, node);
    cpu.write16(intena, INTF_SETCLR | INTF_AUD0 | INTF_AUD1);
    stop(1, 200);
    exec_irq(cpu, 162, INTB_AUD0, 0);
    clock_lo += 80;
    poll(cpu, 0, 1024);
    expect("a word end still raises level 4 without a vector", cpu.ipl, 4);
    expect("an audio request without a vector keeps the program running",
           enter_vector(cpu, 28, M68KEMU_IRQ_STUB), M68KEMU_RTE_ADDR);
    expect("the request without a vector is acknowledged", requests(), 0);
    expect("only the source without a vector is switched off",
           cpu.read16(0xDFF01C) & audio, INTF_AUD1);
    cpu.write16(intena, INTF_AUD1);

    stop(1, 1);
    clock_lo += 100;
    cpu.write16(intreq, INTF_AUD0);
    expect("a late period 1 clear acknowledges the unobserved request", requests(), 0);
    clock_lo += 100;
    expect("period 1 was already idle at the clear", requests(), 0);

    auto stop_pending = [&] {
        cpu.write16(dmacon, 0x8001);
        cpu.write16(aud0 + 6, 200);
        cpu.write16(intreq, INTF_SETCLR | INTF_AUD0);
        cpu.write16(dmacon, 1);
    };
    stop_pending();
    clock_lo += 80;
    cpu.write16(intreq, INTF_AUD0);
    expect("the due word sees AUD0 pending before the clear", ctx->chipset.intreq & audio, 0);
    clock_lo += 80;
    expect("clearing at the word end leaves AUD0 idle", requests(), 0);

    stop_pending();
    clock_lo += 79;
    cpu.write16(intreq, INTF_AUD0);
    expect("an early clear removes the pending request", requests(), 0);
    ++clock_lo;
    expect("the first word end after an early clear requests AUD0", requests(), INTF_AUD0);

    stop(1, 200);
    clock_lo += 80;
    cpu.write16(intreq, INTF_SETCLR | INTF_AUD0);
    cpu.write16(intreq, INTF_AUD0);
    clock_lo += 80;
    expect("setting AUD0 after a due word keeps the next word running", requests(), INTF_AUD0);

    /* A failed native reply can be waiting for the next private poll. */
    cpu.write16(dmacon, 0x8005);
    cpu.write16(aud2 + 6, 200);
    complete_audio(2, IOERR_ABORTED);
    cpu.write16(intreq, audio);
    cpu.write16(dmacon, 5);
    clock_lo += 80;
    expect("only a successful channel can continue after a failed write", requests(), INTF_AUD0);

    stop(5, 200);
    clock_lo += 79;
    cpu.write16(dmacon, 0x8001);
    ++clock_lo;
    expect("AUD0 restarts before the first word end", audio_pending[0] != nullptr, 1);
    expect("restarting AUD0 leaves only AUD2 due", requests(), INTF_AUD2);
    clock_lo += 80;
    expect("no stray AUD0 after restart", requests(), INTF_AUD2);
    cpu.write16(intreq, audio);

    /* Taking the allocation stops AUD0 while AUD2 has a word due. */
    stop(4, 200);
    IOAudio holder = {};
    holder.ioa_Request.io_Device = &audio_device;
    holder.ioa_Request.io_Unit = reinterpret_cast<struct Unit *>(static_cast<IPTR>(10));
    holder.ioa_AllocKey = 17;
    m68k_paula_attach(ctx.get(), &holder.ioa_Request);
    clock_lo += 80;
    expect("changing allocations adds no request for AUD0", requests(), INTF_AUD2);
    clock_lo += 80;
    expect("the original AUD2 request stays pending", requests(), INTF_AUD2);
    cpu.write16(intreq, audio);

    /* AUD3 is selected with a buffer that crosses the chip RAM boundary. */
    cpu.write16(aud3, 0x1F);
    cpu.write16(aud3 + 2, 0xFFFE);
    stop(10, 200);
    clock_lo += 80;
    expect("only a playing channel stopped through DMACON requests audio", requests(), INTF_AUD1);

    stop(2, 200);
    clock_lo += 81;
    cpu.write16(dmacon, 0x8002);
    expect("AUD1 restarts after an unobserved word end", audio_pending[1] != nullptr, 1);
    expect("restart preserves the request due before DMACON", requests(), INTF_AUD1);
    cpu.write16(intreq, INTF_AUD1);
    clock_lo += 80;
    expect("restart cancels the next word", requests(), 0);

    /* The attached channel started before its repeat failed. */
    complete_audio(1);
    cpu.write16(aud1 + 4, 3);
    complete_audio(1, IOERR_ABORTED);
    expect("a failed repeat leaves AUD1 DMA selected", cpu.read16(0xDFF002) & 2, 2);
    expect("the failed repeat raises no request", requests(), 0);
    cpu.write16(dmacon, 2);
    clock_lo += 80;
    expect("stopping AUD1 after a successful first write requests audio", requests(), INTF_AUD1);

    m68k_write32(ctx.get(), node + 18, handler);
    exec_irq(cpu, 162, INTB_AUD1, node);
    cpu.write16(intena, INTF_SETCLR | INTF_AUD1);
    cpu.write16(dmacon, 0x8002);
    cpu.write16(intreq, audio);
    auto wakes = chipset_wakeups;
    cpu.write16(dmacon, 0x0200);
    expect("master clear wakes tasks to recompute the deadline", chipset_wakeups - wakes, 1);
    clock_lo += 79;
    expect("IPL 4 masks the audio deadline", m68k_chipset_wait_us(ctx.get(), 0, 4), 0xFFFFFFFFu);
    expect("one E tick remains below IPL 4", m68k_chipset_wait_us(ctx.get(), 0, 0), 2);
    expect("a stopped channel with a word to end is a wait source",
           m68k_chipset_wait_source(ctx.get(), 0, 0), TRUE);
    expect("the CPU mask hides its word end", m68k_chipset_wait_source(ctx.get(), 0, 4), FALSE);
    ++clock_lo;
    unsigned level = m68k_chipset_wait_irq(ctx.get(), 0, 0);
    expect("a parked task takes level 4 at the first word end", level, 4);
    bool offered = level == 4 && m68k_chipset_irq_next(ctx.get(), level, 0, &call);
    expect("the wait offers the installed audio vector", offered, 1);
    if (offered)
    {
        expect("the wait selects the audio handler", call.code, handler);
        expect("the wait supplies the AUD1 mask", call.mask, INTF_AUD1);
        expect("the wait handler sees its request on entry", requests(), INTF_AUD1);
        cpu.write16(intreq, INTF_AUD1);
        expect("the wait handler finishes", m68k_chipset_irq_next(ctx.get(), level, 0, &call), 0);
    }
    clock_lo += 80;
    expect("the wait deadline itself latches the next request", m68k_chipset_wait_us(ctx.get(), 0, 0), 0);
    cpu.write16(intreq, INTF_AUD1);
    clock_lo += 80;
    poll(cpu, handler, 1024);
    expect("the periodic poll offers level 4 without a register read", cpu.ipl, 4);
    bool entered = start_irq(cpu, 4);
    expect("level 4 enters the audio vector", entered, 1);
    if (entered)
    {
        expect("level 4 selects the installed audio handler", cpu.a5, handler);
        cpu.write16(intreq, INTF_AUD1);
        expect("level 4 returns from the audio handler", return_irq(cpu, 4, 0), 0);
    }

    /* At 1 MHz a 400 colour clock word first shows up at tick 113. */
    cpu.write16(dmacon, 0x8200);
    m68k_vbl_close(ctx.get());
    clock_hz = 1000000;
    clock_lo = 0xFFFFFFC0u;
    stop(2, 200);
    clock_lo = 48;
    ++clock_hi;
    expect("the word is still running after rollover at tick 112", requests(), 0);
    ++clock_lo;
    expect("the word spans native clock rollover", requests(), INTF_AUD1);
    stop(2, 200);
    ++clock_hi;
    expect("a full low-word wrap leaves AUD1 pending", requests(), INTF_AUD1);
    cpu.write16(intreq, INTF_AUD1);
    clock_lo += 113;
    expect("a full low-word wrap also leaves AUD1 idle", requests(), 0);
    m68k_paula_free(ctx.get());
    m68k_chipset_close(ctx.get());
    clock_hz = clock_frequency;
    clock_hi = 0;
    audio_async = false;
}

static void test_paula_restart(BYTE error, bool clear_first, bool stolen)
{
    constexpr ULONG dmacon = 0xDFF096, dmaconr = 0xDFF002, intreqr = 0xDFF01E;
    constexpr ULONG sample = M68KEMU_HEAP_BASE;
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(M68KEMU_CHIP_END);
    ctx->mem = audio_memory = memory.data();
    ctx->mem_size = memory.size();
    m68k_chipset_start(ctx.get());
    AROSMoira cpu(ctx.get());
    audio_async = true;
    cpu.write16(0xDFF0A0, sample >> 16);
    cpu.write16(0xDFF0A2, sample & 0xFFFF);
    cpu.write16(0xDFF0A4, 4);
    const UWORD idle = cpu.read16(dmaconr);
    cpu.write16(dmacon, 0x8001);
    const unsigned opens = audio_opens;
    audio_events.clear();
    audio_stolen = stolen;
    complete_audio(0, error);
    poll(cpu, 0, 1024);
    poll(cpu, 0, 1024);
    expect("failed AUD0 stops without an IRQ or retry",
           !(cpu.read16(intreqr) & INTF_AUD0) && cpu.read16(dmaconr) == idle &&
           audio_events.empty() && audio_opens == opens, 1);

    if (clear_first)
        cpu.write16(dmacon, 1);
    cpu.write16(dmacon, 0x8001);
    unsigned writes = 0;
    ULONG key = 0;
    for (const auto &event : audio_events)
        if (event[0] == CMD_WRITE)
        {
            ++writes;
            key = event[2];
        }
    expect("AUD0 restarts once with the current allocation",
           writes == 1 && audio_pending[0] && key == audio_key &&
           audio_opens == opens + stolen && !(cpu.read16(intreqr) & INTF_AUD0), 1);
    complete_audio(0);
    poll(cpu, 0, 1024);
    expect("the restarted write raises AUD0", cpu.read16(intreqr) & INTF_AUD0, INTF_AUD0);
    m68k_paula_free(ctx.get());
    m68k_chipset_close(ctx.get());
    audio_stolen = audio_async = false;
}

static void run_delayed_audio_case(struct M68KEmuContext *ctx, DelayedAudioOp op,
                                   const char *label, void (*operation)(struct M68KEmuContext *),
                                   bool guest_may_run = true)
{
    DelayedAudioReply reply{};
    reply.op = op;
    delayed_audio = &reply;
    struct Task other_task{};
    auto *waiting_task = FindTask(NULL);
    BOOL peer_out = FALSE;
    UWORD during_flush = 0;
    std::thread device([&] {
        std::unique_lock lock(reply.lock);
        if (!reply.changed.wait_for(lock, audio_timeout, [&] { return reply.waiting || reply.timed_out; }) ||
            !reply.waiting)
            return;

        /* The native device gets to this request only after WaitIO starts.
           Give a second guest task a turn while the first one sleeps. */
        if (!ctx->gil.owner && !ctx->gil.depth)
        {
            m68kemu_host_task = &other_task;
            m68k_gil_obtain(ctx);
            constexpr UWORD set_vertb = INTF_SETCLR | INTF_VERTB;
            m68k_chipset_write16(ctx, 0x09A, set_vertb);
            reply.guest_ran = (m68k_chipset_read16(ctx, 0x01C) & INTF_VERTB) != 0;
            m68k_chipset_write16(ctx, 0x09A, INTF_VERTB);
            if (op == DelayedAudioOp::flush)
            {
                clock_lo += 80;
                during_flush = m68k_chipset_read16(ctx, 0x01E);
            }
            peer_out = m68k_chipset_peer_out(ctx);
            m68k_gil_release(ctx);
            m68kemu_host_task = waiting_task;
        }

        auto *io = reply.waiting;
        for (auto &pending : audio_pending)
            if (pending == io)
                pending = nullptr;
        auto *port = io->io_Message.mn_ReplyPort;
        io->io_Message.mn_Node.ln_Type = NT_REPLYMSG;
        reply.replied = true;
        if ((port->mp_Flags & PF_ACTION) == PA_SIGNAL && port->mp_SigTask == waiting_task)
            reply.signal = 1UL << port->mp_SigBit;
        reply.changed.notify_one();
    });
    operation(ctx);
    device.join();
    delayed_audio = nullptr;

    expect("native device posted the delayed reply", reply.replied, 1);
    expect(label, reply.timed_out, 0);
    expect("reply wakes the current waiter on the private bit", reply.signal, SIGF_M68KEMU);
    if (op == DelayedAudioOp::flush)
        expect("INTREQR sees both word ends during the first flush", during_flush, INTF_AUD0 | INTF_AUD1);
    expect(guest_may_run ? "another 68k task executes while WaitIO blocks" :
           "no other 68k task runs while the lock must stay", reply.guest_ran, guest_may_run);
    expect("another task sees the audio I/O of the waiter", peer_out, guest_may_run);
    expect("no audio I/O or engine call is out afterwards", m68k_chipset_peer_out(ctx), 0);
    struct Task engine_task{};
    ctx->eng_active = TRUE;
    ctx->eng_caller = &engine_task;
    expect("the engine call of another task is seen", m68k_chipset_peer_out(ctx), 1);
    ctx->eng_caller = waiting_task;
    expect("the task's own engine call does not count", m68k_chipset_peer_out(ctx), 0);
    ctx->eng_active = FALSE;
    ctx->eng_caller = nullptr;
    expect("the original task owns the GIL after WaitIO", ctx->gil.owner == waiting_task, 1);
    expect("the original GIL nesting depth is restored", ctx->gil.depth, 2);
}

static void test_delayed_group_stop(AROSMoira &cpu)
{
    IOAudio holder{};
    start_mixer(cpu, holder, 3);
    cpu.write16(0xDFF0A6, 200);
    cpu.write16(0xDFF0B6, 200);
    expect("the pair starts with both pass requests", cpu.read16(0xDFF01E) & mixer_bits,
           INTF_AUD0 | INTF_AUD1);
    cpu.write16(0xDFF09C, mixer_bits);

    m68k_gil_obtain(cpu.ctx);
    m68k_gil_obtain(cpu.ctx);
    run_delayed_audio_case(cpu.ctx, DelayedAudioOp::flush, "the vector pair flush completes",
                           [](M68KEmuContext *ctx) { m68k_chipset_write16(ctx, 0x096, 3); });
    /* AUD1 left the group after the other task observed its word end. */
    expect("the second group removal preserves the request raised during the first flush",
           cpu.read16(0xDFF01E) & mixer_bits, INTF_AUD0 | INTF_AUD1);
    m68k_paula_free(cpu.ctx);
    m68k_gil_release(cpu.ctx);
    m68k_gil_release(cpu.ctx);
}

static void test_delayed_paula_reply()
{
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(M68KEMU_CHIP_END);
    ctx->mem = memory.data();
    ctx->mem_size = memory.size();
    audio_memory = ctx->mem;
    audio_async = true;
    constexpr ULONG sample = M68KEMU_HEAP_BASE;
    const unsigned ports_before = allocated_ports;

    m68k_gil_obtain(ctx.get());
    m68k_chipset_write16(ctx.get(), 0x0A0, sample >> 16);
    m68k_chipset_write16(ctx.get(), 0x0A2, sample & 0xFFFF);
    m68k_chipset_write16(ctx.get(), 0x0A4, 4);
    m68k_chipset_write16(ctx.get(), 0x096, 0x8201);
    auto *io = audio_pending[0];
    expect("Paula submitted the write before handing off to another task", io != nullptr, 1);
    if (!io)
        std::abort();
    auto *port = io->io_Message.mn_ReplyPort;
    expect("Paula's queue has no owner between operations", port->mp_SigTask == nullptr, 1);
    m68k_gil_release(ctx.get());

    struct Task reclaimer{};
    reclaimer.tc_SigAlloc = 0xFFFFFFFFu;
    m68kemu_host_task = &reclaimer;
    m68k_gil_obtain(ctx.get());
    m68k_gil_obtain(ctx.get());
    auto stop = +[](struct M68KEmuContext *c) { m68k_chipset_write16(c, 0x096, 1); };
    run_delayed_audio_case(ctx.get(), DelayedAudioOp::abort_write,
                           "aborted Paula write completes before timeout", stop);
    expect("reclaim leaves the reply port task-neutral", port->mp_SigTask == nullptr, 1);
    expect("the reclaimed write is idle", io->io_Message.mn_Node.ln_Type, 0);

    m68k_chipset_write16(ctx.get(), 0x0A6, 200);
    m68k_chipset_write16(ctx.get(), 0x0B0, sample >> 16);
    m68k_chipset_write16(ctx.get(), 0x0B2, sample & 0xFFFF);
    m68k_chipset_write16(ctx.get(), 0x0B4, 4);
    m68k_chipset_write16(ctx.get(), 0x0B6, 200);
    m68k_chipset_write16(ctx.get(), 0x096, 0x8003);
    auto stop_both = +[](struct M68KEmuContext *c) { m68k_chipset_write16(c, 0x096, 3); };
    run_delayed_audio_case(ctx.get(), DelayedAudioOp::flush,
                           "queued Paula flush completes before timeout", stop_both);
    m68k_chipset_write16(ctx.get(), 0x09C, INTF_AUD0 | INTF_AUD1);

    /* A CIA-B replay writes AUD0VOL from its level 6 handler. The native
       request completes, but a second task queued on the lock must not run
       until the RTE. The same holds under Forbid() and Disable(). */
    m68k_chipset_write16(ctx.get(), 0x096, 0x8001);
    expect("AUD0 plays again before the handler cases", io->io_Message.mn_Node.ln_Type != 0, 1);
    static UWORD volume = 10;
    auto set_volume = +[](struct M68KEmuContext *c) { m68k_chipset_write16(c, 0x0A8, ++volume); };
    ctx->chipset.irq_active = 1U << 6;
    run_delayed_audio_case(ctx.get(), DelayedAudioOp::pervol,
                           "AUD0VOL from a level 6 handler completes before timeout", set_volume, false);
    ctx->chipset.intena = INTF_INTEN | INTF_VERTB;
    ctx->chipset.intreq = INTF_VERTB;
    expect("a level 6 handler keeps level 3 from starting", m68k_chipset_poll_irq(ctx.get(), FALSE, 0x2000), 0);
    ctx->chipset.irq_active = 1U << 3;
    expect("a level 3 handler keeps level 3 from starting again", m68k_chipset_poll_irq(ctx.get(), FALSE, 0x2000), 0);
    ctx->chipset.irq_active = 1U << 2;
    expect("a level 2 handler lets level 3 in", m68k_chipset_poll_irq(ctx.get(), FALSE, 0x2000), 3);
    ctx->chipset.intena = ctx->chipset.intreq = 0;
    ctx->chipset.irq_active = 0;
    ctx->forbid = 1;
    run_delayed_audio_case(ctx.get(), DelayedAudioOp::pervol,
                           "AUD0VOL under Forbid completes before timeout", set_volume, false);
    ctx->forbid = 0;
    ctx->disable = 1;
    run_delayed_audio_case(ctx.get(), DelayedAudioOp::pervol,
                           "AUD0VOL under Disable completes before timeout", set_volume, false);
    ctx->disable = 0;
    ctx->packet_held = TRUE;
    run_delayed_audio_case(ctx.get(), DelayedAudioOp::pervol,
                           "AUD0VOL during a private DOS wait completes before timeout", set_volume, false);
    ctx->packet_held = FALSE;
    run_delayed_audio_case(ctx.get(), DelayedAudioOp::pervol,
                           "AUD0VOL after the RTE completes before timeout", set_volume);
    m68k_chipset_write16(ctx.get(), 0x096, 1);
    run_delayed_audio_case(ctx.get(), DelayedAudioOp::close,
                           "Paula device close completes before timeout", m68k_paula_free);
    expect("the full signal allocation is unchanged", reclaimer.tc_SigAlloc, 0xFFFFFFFFu);
    expect("Paula allocated no signal port", allocated_ports, ports_before);
    m68k_gil_release(ctx.get());
    m68k_gil_release(ctx.get());
    m68kemu_host_task = &test_task;
    audio_async = false;
    m68k_vbl_close(ctx.get());
}

/* Keep the pre-module audio DMA checks on the real register bus. Use
   backing memory past chip RAM so the chip boundary is tested independently. */
static void test_audio_dma_enable()
{
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(M68KEMU_CHIP_END + 4096);
    ctx->mem = audio_memory = memory.data();
    ctx->mem_size = memory.size();
    IOAudio holder = {};
    holder.ioa_Request.io_Device = &audio_device;
    holder.ioa_Request.io_Unit = reinterpret_cast<struct Unit *>(1);
    holder.ioa_AllocKey = 17;
    AROSMoira cpu(ctx.get());
    constexpr ULONG dmacon = 0xDFF096, dmaconr = 0xDFF002, aud0 = 0xDFF0A0;

    audio_async = track_audio_replies = true;
    m68k_chipset_start(ctx.get());
    expect("chipset starts with master DMA enabled", cpu.read16(dmaconr) & 0x020F, 0x0200);
    cpu.write16(dmacon, 0x05F0);  /* leave unrelated DMA channels clear */
    m68k_paula_attach(ctx.get(), &holder.ioa_Request);
    cpu.write16(aud0 + 2, 0x100);
    cpu.write16(aud0 + 4, 6);
    cpu.write16(dmacon, 0x8001);
    const auto writes = [] {
        unsigned count = 0;
        for (const auto &event : audio_events)
            count += event[0] == CMD_WRITE;
        return count;
    };
    expect("AUD0 starts one buffer with the default master bit", writes(), 1);
    if (!audio_events.empty())
    {
        expect("first buffer length", audio_events.front()[5], 12);
        expect("first buffer cycles", audio_events.front()[8], 1);
        expect("first buffer flags", audio_events.front()[3], ADIOF_PERVOL);
    }
    expect("master DMA and AUD0 are visible", cpu.read16(dmaconr), 0x0201);

    cpu.write16(dmacon, 0x8201);
    expect("a redundant enable does not send a new write", writes(), 1);
    cpu.write16(dmacon, 0x0200);
    expect("clearing master DMA aborts the write", audio_aborts, 1);
    expect("clearing master DMA keeps AUD0 selected", cpu.read16(dmaconr), 1);
    m68k_paula_attach(ctx.get(), &holder.ioa_Request);
    expect("reattach preserves master DMA off", cpu.read16(dmaconr), 1);
    cpu.write16(dmacon, 0x8200);
    expect("reenabling master DMA starts a second write", writes(), 2);
    expect("master DMA and AUD0 are enabled again", cpu.read16(dmaconr), 0x0201);

    cpu.write16(dmacon, 1);
    cpu.write16(aud0, 0x001F);
    cpu.write16(aud0 + 2, 0xFFFC);
    cpu.write16(aud0 + 4, 3);
    const unsigned before = writes();
    cpu.write16(dmacon, 0x8201);
    expect("six-byte write crosses chip RAM end", writes(), before);
    cpu.write16(aud0 + 4, 0);
    expect("zero length means 65536 words and crosses chip RAM end", writes(), before);
    cpu.write16(aud0 + 4, 2);
    expect("four-byte write fits at chip RAM end", writes(), before + 1);
    if (!audio_events.empty())
    {
        expect("repeat buffer length", audio_events.back()[5], 4);
        expect("repeat buffer cycles", audio_events.back()[8], 0);
    }

    m68k_paula_free(ctx.get());
    expect("Paula state is freed", ctx->chipset.paula == nullptr, 1);
    expect("all replies were removed exactly once", bad_audio_unlinks | queued_audio_replies, 0);
    m68k_chipset_close(ctx.get());
}


int main(int argc, char **argv)
{
    if (argc == 2 && std::strcmp(argv[1], "dma-enable") == 0)
    {
        test_audio_dma_enable();
        std::printf("%u/%u audio DMA observations matched\n", checks - failures, checks);
        return failures ? EXIT_FAILURE : EXIT_SUCCESS;
    }
    if (argc == 2 && std::strcmp(argv[1], "vector") == 0)
    {
        test_audio_vector();
        std::printf("%u/%u audio vector observations matched\n", checks - failures, checks);
        return failures ? EXIT_FAILURE : EXIT_SUCCESS;
    }
    const bool paula_only = argc == 2 && std::strcmp(argv[1], "paula") == 0;
    auto ctx = std::make_unique<M68KEmuContext>();
    auto other = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(0x10000), other_memory(0x10000);
    ctx->mem = memory.data();
    ctx->mem_size = memory.size();
    other->mem = other_memory.data();
    other->mem_size = other_memory.size();
    AROSMoira cpu(ctx.get()), other_cpu(other.get());
    if (!paula_only)
    {
        test_beam(cpu, other_cpu);
        test_startup();
        test_adkcon();
        test_cia_registers(cpu, other_cpu);
        test_custom_irq(cpu, other_cpu);
        test_disable_opened(cpu);
        test_cia_icr();
        test_vblank_clock();
        test_exec_irq();
    }
    test_paula(cpu, other_cpu);
    test_register_pcm();
    test_held_loop();
    test_native_ntsc_periods();
    test_paula_restart(ADIOERR_NOALLOCATION, false, true);
    test_paula_restart(ADIOERR_NOALLOCATION, true, true);
    test_paula_restart(IOERR_ABORTED, false, false);
    test_paula_restart(IOERR_ABORTED, true, true);
    test_delayed_paula_reply();
    test_program_allocations(test_delayed_group_stop);
    test_paula_dma_stop();
    test_program_allocations(test_separate_keys);
    test_program_allocations([](AROSMoira &bus) { test_end_loops(bus, false); });
    test_program_allocations([](AROSMoira &bus) { test_end_loops(bus, true); });
    test_program_allocations([](AROSMoira &bus) { test_stopped_channel(bus, false); });
    test_program_allocations([](AROSMoira &bus) { test_stopped_channel(bus, true); });
    test_program_allocations(test_channel_takeover);
    test_program_allocations(test_crossed_attach);
    test_program_allocations(test_deleted_copy);
    test_program_allocations([](AROSMoira &bus) { test_uncollected_allocation(bus, false); });
    test_program_allocations([](AROSMoira &bus) { test_uncollected_allocation(bus, true); });
    test_program_allocations([](AROSMoira &bus) { test_late_reply(bus, false); });
    test_program_allocations([](AROSMoira &bus) { test_late_reply(bus, true); });
    test_program_allocations(test_waiting_allocations);
    test_program_allocations([](AROSMoira &bus) { test_misleading_grants(bus, false, false); });
    test_program_allocations([](AROSMoira &bus) { test_misleading_grants(bus, false, true); });
    test_program_allocations([](AROSMoira &bus) { test_misleading_grants(bus, true, false); });
    test_program_allocations([](AROSMoira &bus) { test_misleading_grants(bus, true, true); });
    test_program_allocations([](AROSMoira &bus) { test_same_key_grant(bus, false); });
    test_program_allocations([](AROSMoira &bus) { test_same_key_grant(bus, true); });
    test_program_allocations(test_shared_key);
    test_program_allocations([](AROSMoira &bus) { test_unreserved_allocation(bus, false, false); });
    test_program_allocations([](AROSMoira &bus) { test_unreserved_allocation(bus, true, false); });
    test_program_allocations([](AROSMoira &bus) { test_unreserved_allocation(bus, false, true); });
    test_program_allocations([](AROSMoira &bus) { test_unreserved_allocation(bus, true, true); });
    test_program_allocations(test_stopped_wait);
    test_program_allocations([](AROSMoira &bus) { test_unreserved_open(bus, 0); });
    test_program_allocations([](AROSMoira &bus) { test_unreserved_open(bus, 29); });
    test_program_allocations(test_open_without_length);
    test_program_allocations(test_merged_grant);
    test_program_allocations([](AROSMoira &bus) { test_unused_record(bus, false, Unused::failed); });
    test_program_allocations([](AROSMoira &bus) { test_unused_record(bus, true, Unused::failed); });
    test_program_allocations([](AROSMoira &bus) { test_unused_record(bus, false, Unused::aborted); });
    test_program_allocations([](AROSMoira &bus) { test_unused_record(bus, true, Unused::aborted); });
    test_program_allocations([](AROSMoira &bus) { test_unused_record(bus, false, Unused::closed); });
    test_program_allocations([](AROSMoira &bus) { test_unused_record(bus, true, Unused::closed); });
    test_program_allocations([](AROSMoira &bus) { test_unused_record(bus, true, Unused::exited); });
    test_program_allocations([](AROSMoira &bus) { test_unused_record(bus, true, Unused::empty); });
    test_program_allocations([](AROSMoira &bus) { test_open_after_grant(bus, false); });
    test_program_allocations([](AROSMoira &bus) { test_open_after_grant(bus, true); });

    test_program_allocations(test_busy_free);
    test_program_allocations(test_locked_subset);
    test_program_allocations(test_masked_lock);
    test_program_allocations(test_masked_requests);
    test_program_allocations([](AROSMoira &bus) { test_masked_failure(bus, BadBuffer::first_outside); });
    test_program_allocations([](AROSMoira &bus) { test_masked_failure(bus, BadBuffer::first_refused); });
    test_program_allocations([](AROSMoira &bus) { test_masked_failure(bus, BadBuffer::loop_outside); });
    test_program_allocations([](AROSMoira &bus) { test_masked_failure(bus, BadBuffer::loop_refused); });
    test_program_allocations([](AROSMoira &bus) { test_masked_span(bus, 0xFFFC, 4); });
    test_program_allocations([](AROSMoira &bus) { test_masked_span(bus, 0x8000, 0xFFFF); });

    test_program_allocations([](AROSMoira &bus) { test_locked_join(bus, false); });
    test_program_allocations([](AROSMoira &bus) { test_locked_join(bus, true); });
    test_program_allocations(test_locked_loops);
    test_program_allocations(test_two_lock_keys);
    test_program_allocations(test_late_enable);
    test_program_allocations(test_busy_enable);
    test_program_allocations(test_opener_exit);
    test_program_allocations(test_reused_key_close);
    test_program_allocations([](AROSMoira &bus) { test_lock_exit(bus, 0); });
    test_program_allocations([](AROSMoira &bus) { test_lock_exit(bus, 1); });
    test_program_allocations(test_rejected_exit_free);
    test_locked_audio(LockedEnd::free_channel);
    test_locked_audio(LockedEnd::stolen);
    test_locked_audio(LockedEnd::lost_key);
    test_audio_vector();
    m68k_vbl_close(ctx.get());
    m68k_vbl_close(other.get());
    std::printf("%u/%u chipset observations matched\n", checks - failures, checks);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
