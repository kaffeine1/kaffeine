/* Copyright (C) 2026, The AROS Development Team. All rights reserved. */

/* No write-start messages or child holds in these cases. */
static void audio_discard_write_msg(const Message *msg)
{
    if (msg->mn_ReplyPort || msg->mn_Node.ln_Type)
        std::abort();
}

MsgPort *m68k_port_twin(M68KEmuContext *ctx, ULONG addr, BOOL *own)
{
    *own = FALSE;
    for (unsigned i = 0; i < ctx->num_shadows; ++i)
        if (ctx->shadow_map[i].m68k_addr == addr)
            return static_cast<MsgPort *>(ctx->shadow_map[i].native_ptr);
    std::abort();
}
void m68k_child_hold_clear(M68KEmuContext *, ULONG) { std::abort(); }
static void ReplyMsg(Message *msg) { reply_audio(reinterpret_cast<IORequest *>(msg)); }

static void Disable() {}
static void Enable() {}
static void Remove(Node *) { std::abort(); }
static void Delay(ULONG) { std::abort(); }
static const BOOL *stop_flag;
const BOOL *m68k_task_stop_flag(M68KEmuContext *)
{
    if (!stop_flag)
        std::abort();
    return stop_flag;
}
void m68k_exec_detach(M68KEmuContext *, Task *) { std::abort(); }

/* The bus stub declares WaitIO void. Exec also returns the device error. */
static BYTE wait_audio_result(IORequest *io)
{
    WaitIO(io);
    return io->io_Error;
}
static void *shadow_lookup(M68KEmuContext *, ULONG) { std::abort(); }
void m68k_log(M68KEmuContext *, const char *, ...) { std::abort(); }
ULONG m68k_bptr_out(M68KEmuContext *, BPTR) { std::abort(); }
ULONG M68KEmu_GetA(void *cpu, int n)
{
    auto *c = static_cast<AROSMoira *>(cpu);
    return n ? c->a1 : c->a0;
}
ULONG M68KEmu_GetD(void *cpu, int n)
{
    auto *c = static_cast<AROSMoira *>(cpu);
    return n ? c->d1 : c->d0;
}

static const M68KThunkEntry dev_std_tab[2]{}, dev_console_tab[3]{}, dev_timer_tab[7]{};
ULONG M68KEmu_FindLibBase(M68KEmuContext *, const char *) { return 0x800; }
ULONG M68KEmu_SetupDeviceOrResource(M68KEmuContext *, const char *, UWORD,
                                    const M68KThunkEntry *, ULONG) { std::abort(); }

/* No request here belongs to a console window or a timer. */
APTR m68k_windowptr_in(M68KEmuContext *, ULONG) { std::abort(); }
static BOOL m68k_console_unit_create(M68KEmuContext *, M68KEmuContext::M68KIoMap *) { std::abort(); }
static void m68k_console_unit_out(M68KEmuContext *, const M68KEmuContext::M68KIoMap *) {}
static void m68k_console_unit_free(M68KEmuContext *, M68KEmuContext::M68KIoMap *) { std::abort(); }
static BOOL m68k_wait_timer(M68KEmuContext *, const M68KEmuContext::M68KIoMap *) { std::abort(); }

#define WaitIO wait_audio_result
#include "audio_result.inc"
#undef WaitIO

static void audio_result(M68KEmuContext *ctx, unsigned slot, IOAudio &audio, UWORD command,
                         ULONG mask, WORD key, BYTE error = 0)
{
    auto &io = audio.ioa_Request;
    io.io_Device = &audio_device;
    io.io_Command = command;
    io.io_Unit = reinterpret_cast<Unit *>(static_cast<IPTR>(mask));
    io.io_Error = error;
    audio.ioa_AllocKey = key;
    auto &map = ctx->ioreqs[slot];
    map.native = &io;
    map.kind = DEV_AUDIO;
    map.paula_saved = FALSE;
    map.m68k = 0x1000 + slot * IOA_SIZE;
    if (command == ADCMD_ALLOCATE && !error && !m68k_paula_reserve(ctx, slot))
        std::abort();
    m68k_ioreq_out(ctx, &io);
}

static bool playing(std::array<WORD, ADHARD_CHANNELS> keys)
{
    for (unsigned ch = 0; ch < keys.size(); ++ch)
    {
        auto *io = audio_pending[ch];
        if (!keys[ch] && !io)
            continue;
        if (!keys[ch] || !io || io->io_Error || io->io_Command != CMD_WRITE ||
            io->io_Device != &audio_device || reinterpret_cast<IPTR>(io->io_Unit) != (1U << ch) ||
            reinterpret_cast<IOAudio *>(io)->ioa_AllocKey != keys[ch])
            return false;
    }
    return true;
}

static void start_voices(AROSMoira &cpu)
{
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
    {
        ULONG reg = CUSTOM_BASE + PAULA_AUD0 + 16 * ch;
        cpu.write16(reg + 2, 0x200 + 16 * ch);
        cpu.write16(reg + 4, 4);
    }
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, 0x8000 | DMA_MASTER | DMA_AUDIO);
}

static void lose_repeat(AROSMoira &cpu, IOAudio &holder)
{
    audio_events.clear();
    complete_audio(1, IOERR_ABORTED);
    audio_stolen = true;
    poll(cpu, 0, 1024);
    audio_stolen = false;
    expect("an aborted repeat with a lost key retires only AUD1",
           !audio_events.empty() && audio_events[0][0] == CMD_READ &&
           audio_events[0][1] == 2 && audio_events[0][2] == 2 &&
           !m68k_paula_holder(cpu.ctx, &holder.ioa_Request) && playing({1, 0, 3, 0}), 1);
}

static void test_separate_keys(AROSMoira &cpu)
{
    std::array<IOAudio, ADHARD_CHANNELS> holders{};
    auto *ctx = cpu.ctx;
    const unsigned opens = audio_opens;
    for (unsigned ch = 0; ch < holders.size(); ++ch)
        audio_result(ctx, ch, holders[ch], ADCMD_ALLOCATE, 1U << ch, ch + 1);
    start_voices(cpu);
    expect("each allocation starts with its own unit and key",
           audio_events.size() == holders.size() && playing({1, 2, 3, 4}) &&
           audio_opens == opens, 1);

    audio_events.clear();
    cpu.write16(0xDFF0B6, 321);
    complete_audio(1);
    cpu.write16(0xDFF0B4, 3);
    expect("AUD1 control and repeat keep the second key",
           audio_events.size() == 2 && audio_events[0][0] == ADCMD_PERVOL &&
           audio_events[0][1] == 2 && audio_events[0][2] == 2 &&
           audio_events[1][8] == 0 && playing({1, 2, 3, 4}), 1);

    audio_events.clear();
    complete_audio(3, IOERR_ABORTED);
    audio_result(ctx, 3, holders[3], ADCMD_FREE, 8, 4);
    expect("FREE collects AUD3 alone without another flush",
           audio_events.empty() && playing({1, 2, 3, 0}) &&
           !m68k_paula_holder(ctx, &holders[3].ioa_Request) &&
           m68k_paula_holder(ctx, &holders[0].ioa_Request), 1);
    lose_repeat(cpu, holders[1]);
    m68k_paula_free(ctx);
}

/* Native FREE and a takeover reply the loop that plays and the one that
   waits behind it. */
static void test_end_loops(AROSMoira &cpu, bool stolen)
{
    auto *ctx = cpu.ctx;
    IOAudio holder{};
    audio_result(ctx, 0, holder, ADCMD_ALLOCATE, 3, 17);
    start_voices(cpu);
    complete_audio(0);
    cpu.write16(0xDFF0A4, 3);
    cpu.write16(0xDFF0A4, 2);
    expect("a changed loop waits on the channel of its key",
           playing({17, 17, 0, 0}) && audio_waiting[0].size() == 1, 1);
    while (auto *io = audio_pending[0])
    {
        complete_audio(0, IOERR_ABORTED);
        reply_audio(io);
    }
    audio_stolen = stolen;
    if (stolen)
        poll(cpu, 0, 1024);
    else
        audio_result(ctx, 0, holder, ADCMD_FREE, 1, 17);
    audio_stolen = false;
    /* AUD1 keeps the port, so a reply left behind is counted, not lost. */
    auto *p = ctx->chipset.paula;
    expect(stolen ? "the loss of the key collects both loops" : "FREE collects both loops",
           !queued_audio_replies && p && p->mask == 2, 1);
    if (queued_audio_replies && p)
    {
        NEWLIST(&p->port->mp_MsgList);  /* the nodes are freed by now */
        queued_audio_replies = 0;
    }
    m68k_paula_free(ctx);
}

/* A word ends after DMA was stopped. Its interrupt must not outlive the
   allocation, whether the program frees the channel or another open takes it. */
static void test_stopped_channel(AROSMoira &cpu, bool taken)
{
    auto *ctx = cpu.ctx;
    auto &chip = ctx->chipset;
    IOAudio holder{}, other{};
    audio_result(ctx, 0, holder, ADCMD_ALLOCATE, 3, 17);
    start_voices(cpu);
    cpu.write16(0xDFF096, 3);
    clock_lo += 1000000;
    const UWORD both = INTF_AUD0 | INTF_AUD1;
    bool due = (cpu.read16(0xDFF01E) & both) == both;
    chip.irq[4].pending = chip.irq_retry = both;
    if (taken)
        audio_result(ctx, 1, other, ADCMD_ALLOCATE, 1, 23);
    else
        audio_result(ctx, 0, holder, ADCMD_FREE, 1, 17);
    expect(taken ? "taking a stopped channel withdraws the request of its last word"
                 : "freeing a stopped channel withdraws the request of its last word",
           due && (cpu.read16(0xDFF01E) & both) == INTF_AUD1 &&
           chip.irq[4].pending == INTF_AUD1 && chip.irq_retry == INTF_AUD1, 1);
    clock_lo += 1000000;
    expect("no later word of that channel requests", cpu.read16(0xDFF01E) & INTF_AUD0, 0);
    chip.irq[4].pending = chip.irq_retry = 0;
    m68k_paula_free(ctx);
}

static void test_channel_takeover(AROSMoira &cpu)
{
    auto *ctx = cpu.ctx;
    IOAudio group{}, replacement{}, copy{};
    audio_result(ctx, 0, group, ADCMD_ALLOCATE, DMA_AUDIO, 17);
    start_voices(cpu);
    bool together = audio_events.size() == ADHARD_CHANNELS && playing({17, 17, 17, 17});
    cpu.write16(0xDFF0B6, 331);
    cpu.write16(0xDFF0B8, 41);
    audio_events.clear();
    audio_result(ctx, 1, replacement, ADCMD_ALLOCATE, 4, 23);
    expect("one allocation starts all voices and keeps the three outside the takeover",
           together && playing({17, 17, 23, 17}) && audio_events.size() == 2 &&
           audio_events[0][0] == CMD_FLUSH && audio_events[0][1] == 4 &&
           audio_events[0][2] == 17 && audio_events[1][0] == CMD_WRITE &&
           m68k_paula_holder(ctx, &group.ioa_Request), 1);

    audio_events.clear();
    ctx->ioreqs[2].audio_owner = &ctx->ioreqs[0];
    complete_audio(1, IOERR_ABORTED);
    audio_result(ctx, 2, copy, ADCMD_FREE, 2, 17, ADIOERR_NOALLOCATION);
    expect("a partial FREE through a copy drops only the returned old-key bit",
           playing({17, 0, 23, 17}) && audio_events.empty() && !queued_audio_replies, 1);
    cpu.write16(0xDFF096, 2);
    audio_result(ctx, 2, copy, ADCMD_ALLOCATE, 2, 31);
    cpu.write16(0xDFF096, INTF_SETCLR | 2);
    const AudioEvent restored{CMD_WRITE, 2, 31, ADIOF_PERVOL, 0x210, 8, 331, 41, 1};
    expect("reallocation uses the programmed LC, LEN, PER and VOL without another write",
           playing({17, 31, 23, 17}) && audio_events.size() == 1 && audio_events[0] == restored, 1);
    m68k_paula_free(ctx);
}

static M68KEmuContext::M68KIoMap *open_audio(AROSMoira &cpu, ULONG addr, UBYTE mask, WORD key)
{
    auto *ctx = cpu.ctx;
    std::memcpy(ctx->mem + 0x600, AUDIONAME, sizeof(AUDIONAME));
    ctx->mem[0x700] = mask;
    m68k_write32(ctx, addr + IOA_DATA, 0x700);
    m68k_write32(ctx, addr + IOA_LENGTH, 1);
    cpu.a0 = 0x600;
    cpu.a1 = addr;
    cpu.d0 = cpu.d1 = 0;
    next_open_key = key;
    expect("open the requested audio allocation", m68k_OpenDevice(ctx, &cpu), 0);
    next_open_key = 0;
    return io_find(ctx, addr);
}

static IORequest *submit_lock(M68KEmuContext *ctx, ULONG addr, UWORD mask, MsgPort &port)
{
    constexpr ULONG original = 0x5000;
    ULONG reply = addr + IOA_SIZE;
    NEWLIST(&port.mp_MsgList);
    port.mp_SigTask = FindTask(NULL);
    auto &shadow = ctx->shadow_map[ctx->num_shadows++];
    shadow.m68k_addr = reply;
    shadow.native_ptr = &port;
    shadow.type = SHADOW_PORT_TWIN;
    std::memcpy(ctx->mem + addr, ctx->mem + original, IOA_SIZE);
    m68k_write32(ctx, addr + IO_REPLYPORT, reply);
    m68k_write32(ctx, addr + IO_UNIT, mask);
    m68k_write16(ctx, addr + IO_COMMAND, ADCMD_LOCK);
    auto *copy = io_submit_map(ctx, addr);
    if (!copy)
        std::abort();
    copy->native->io_Command = ADCMD_LOCK;
    io_in(ctx, copy);
    audio_begin(ctx, copy, 0);
    expect("the lock copy is pending on the original open",
           copy->audio_owner == io_find(ctx, original) && copy->queued &&
           copy->submitter == FindTask(NULL) && !CheckIO(copy->native), 1);
    return copy->native;
}

static void test_reused_key_close(AROSMoira &cpu)
{
    auto *ctx = cpu.ctx;
    MsgPort port{};
    auto *open = open_audio(cpu, 0x5000, 1, 17);
    auto *peer = open_audio(cpu, 0x5400, 4, 29);
    submit_lock(ctx, 0x5100, 1, port);
    auto *request = reinterpret_cast<IOAudio *>(open->native);
    request->ioa_Request.io_Command = ADCMD_ALLOCATE;
    request->ioa_Request.io_Unit = reinterpret_cast<Unit *>(2);
    request->ioa_AllocKey = 23;
    audio_begin(ctx, open, IOF_QUICK);
    start_voices(cpu);
    expect("reuse retains the locked allocation and both later keys",
           playing({17, 23, 29, 0}), 1);
    audio_events.clear();
    const unsigned closes = audio_closes;
    audio_close(ctx, open, false);
    std::vector<AudioEvent> frees;
    for (const auto &event : audio_events)
        if (event[0] == ADCMD_FREE)
            frees.push_back(event);
    expect("close frees both owned subsets under their saved keys",
           frees.size() == 2 && frees[0][1] == 1 && frees[0][2] == 17 &&
           frees[1][1] == 2 && frees[1][2] == 23 && audio_closes == closes + 1 &&
           !open->native && !GetMsg(&port) && playing({0, 0, 29, 0}), 1);
    audio_close(ctx, peer, false);
}

/* What the other tasks do while one waits for the Paula port. */
static void (*port_wait)();
static M68KEmuContext *port_context;
static Task control_owner;
static Task *port_woken;

#ifndef CHIPSET_BLITTER_BUS
static ULONG Wait(ULONG mask)
{
    if (!port_wait || mask != SIGF_M68KEMU)
        std::abort();
    auto *waiter = m68kemu_host_task;
    port_wait();
    m68kemu_host_task = waiter;
    return mask;
}

static void Signal(Task *task, ULONG)
{
    if (!port_wait)
        std::abort();
    port_woken = task;
}
#endif

/* A task is inside a native control operation and will release the port. */
static void bind_port(M68KEmuContext *ctx, void (*wait)())
{
    port_context = ctx;
    port_wait = wait;
    port_woken = nullptr;
    paula_port_task(ctx->chipset.paula->port, &control_owner);
}

static void release_port()
{
    m68kemu_host_task = &control_owner;
    paula_end_wait(port_context->chipset.paula);
}

static void free_waiting_key()
{
    static IOAudio copy;
    copy = {};
    port_context->ioreqs[4].audio_owner = &port_context->ioreqs[3];
    audio_result(port_context, 4, copy, ADCMD_FREE, 4, 31);
}

static void test_crossed_attach(AROSMoira &cpu)
{
    static IOAudio winner;
    static Task peer;
    auto *ctx = cpu.ctx;
    IOAudio first{}, loser{}, late{};
    winner = {};
    audio_result(ctx, 0, first, ADCMD_ALLOCATE, 2, 29);
    start_voices(cpu);
    bind_port(ctx, [] {
        /* The peer takes the unit under its own key, then waits as well.
           The port owner wakes the last waiter first. */
        port_wait = release_port;
        m68kemu_host_task = &peer;
        audio_result(port_context, 2, winner, ADCMD_ALLOCATE, 1, 23);
    });
    audio_result(ctx, 1, loser, ADCMD_ALLOCATE, 1, 17);
    expect("a stale attachment leaves the channel to the open that took it",
           playing({23, 29, 0, 0}) && ctx->ioreqs[2].paula_key[0] == 23 &&
           !ctx->ioreqs[1].paula_key[0] && m68k_paula_holder(ctx, &winner.ioa_Request) &&
           !m68k_paula_holder(ctx, &loser.ioa_Request), 1);

    bind_port(ctx, [] { free_waiting_key(); release_port(); });
    audio_result(ctx, 3, late, ADCMD_ALLOCATE, 4, 31);
    port_wait = nullptr;
    expect("an allocation freed during the wait is not attached",
           playing({23, 29, 0, 0}) && !m68k_paula_holder(ctx, &late.ioa_Request), 1);

    /* This time the channel is taken over, and the free comes during its flush. */
    audio_result(ctx, 1, loser, ADCMD_ALLOCATE, 4, 17);
    expect("the third channel plays under the old key", playing({23, 29, 17, 0}), 1);
    audio_flush_hook = [] { free_waiting_key(); };
    audio_result(ctx, 3, late, ADCMD_ALLOCATE, 4, 31);
    audio_flush_hook = nullptr;
    expect("an allocation freed during the flush is not attached",
           playing({23, 29, 0, 0}) && !m68k_paula_holder(ctx, &late.ioa_Request), 1);
    m68k_paula_free(ctx);
}

static M68KEmuContext::M68KIoMap *copy_request(M68KEmuContext *ctx, UWORD command, ULONG mask, WORD key,
                                             ULONG addr = 0x5100)
{
    constexpr ULONG original = 0x5000;
    std::memcpy(ctx->mem + addr, ctx->mem + original, IOA_SIZE);
    auto *copy = io_submit_map(ctx, addr);
    if (!copy)
        std::abort();
    copy->native->io_Command = command;
    copy->native->io_Unit = reinterpret_cast<Unit *>(static_cast<IPTR>(mask));
    reinterpret_cast<IOAudio *>(copy->native)->ioa_AllocKey = key;
    return copy;
}

/* Submit an allocation like BeginIO(). One that waits is granted later. */
static void submit_allocation(M68KEmuContext *ctx, M68KEmuContext::M68KIoMap *slot, ULONG mask,
                              WORD key, BYTE precedence, bool waits = false)
{
    auto *io = slot->native;
    io->io_Command = ADCMD_ALLOCATE;
    io->io_Unit = reinterpret_cast<Unit *>(static_cast<IPTR>(mask));
    io->io_Message.mn_Node.ln_Pri = precedence;
    reinterpret_cast<IOAudio *>(io)->ioa_AllocKey = key;
    audio_allocation_waits = waits;
    audio_begin(ctx, slot, 0);
    audio_allocation_waits = false;
}

static void collect_allocation(M68KEmuContext *ctx, M68KEmuContext::M68KIoMap *slot)
{
    WaitIO(slot->native);
    slot->queued = false;
    m68k_ioreq_out(ctx, slot->native);
    slot->native->io_Message.mn_Node.ln_Type = NT_FREEMSG;
}

static void test_deleted_copy(AROSMoira &cpu)
{
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 1, 17);
    auto *copy = copy_request(ctx, ADCMD_ALLOCATE, 2, 23);
    submit_allocation(ctx, copy, 2, 23, 0);
    collect_allocation(ctx, copy);
    start_voices(cpu);
    expect("the copy holds the channel it allocated",
           playing({17, 23, 0, 0}) && m68k_paula_holder(ctx, copy->native), 1);
    audio_events.clear();
    expect("the idle copy can be deleted", m68k_release_copy(ctx, copy), 1);
    expect("deleting the copy leaves its channel playing under the open",
           playing({17, 23, 0, 0}) && audio_events.empty() && !copy->native &&
           ctx->chipset.paula->ch[1].holder == open->native, 1);
    audio_close(ctx, open, false);
    expect("closing the open frees both channels", playing({}) && !ctx->chipset.paula, 1);
}

static bool freed_key(UWORD mask, UWORD key)
{
    for (const auto &event : audio_events)
        if (event[0] == ADCMD_FREE && event[1] == mask && event[2] == key)
            return true;
    return false;
}

/* The program drops a request whose successful allocation it never collected.
   The open must free it under its key. The device then leaves alone a channel
   that another open has taken since. */
static void test_uncollected_allocation(AROSMoira &cpu, bool deleted)
{
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 1, 17);
    auto *other = open_audio(cpu, 0x5400, 8, 31);
    auto *copy = copy_request(ctx, ADCMD_ALLOCATE, 6, 23);
    submit_allocation(ctx, copy, 6, 23, 0);
    submit_allocation(ctx, other, 2, 29, 1);
    collect_allocation(ctx, other);
    if (deleted)
        expect("a request with an uncollected allocation can be deleted", m68k_release_copy(ctx, copy), 1);
    audio_events.clear();
    audio_close(ctx, open, false);
    expect("close frees the allocation that was never collected", freed_key(6, 23) && !open->native, 1);
    expect("another open that took the channel keeps its key", other->paula_key[1], 29);
    audio_close(ctx, other, false);
}

/* The device grants AUD0 to one open and then to another, but the program
   collects the older reply last. */
static void test_late_reply(AROSMoira &cpu, bool copied)
{
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 2, 17);
    auto *older = open_audio(cpu, 0x5400, 4, 29);
    auto *winner = open, *dropped = open;
    if (copied)
    {
        winner = copy_request(ctx, ADCMD_ALLOCATE, 1, 23);
        dropped = copy_request(ctx, ADCMD_ALLOCATE, 1, 21, 0x5300);
        submit_allocation(ctx, dropped, 1, 21, 0);
    }
    submit_allocation(ctx, older, 1, 19, 1);
    submit_allocation(ctx, winner, 1, 23, 2);
    collect_allocation(ctx, winner);
    start_voices(cpu);
    expect("both opens play before the late reply", playing({23, 17, 29, 0}), 1);
    audio_events.clear();
    collect_allocation(ctx, older);
    expect("a late reply leaves the channel to the later allocation",
           playing({23, 17, 29, 0}) && open->paula_key[0] == 23 && !older->paula_key[0] &&
           ctx->chipset.paula->ch[0].holder == winner->native && audio_events.empty(), 1);
    if (copied)
    {
        /* Its request dropped uncollected must not replace the key either. */
        expect("an older allocation of the same open can be dropped", m68k_release_copy(ctx, dropped), 1);
        expect("dropping it leaves the key of the later one", open->paula_key[0], 23);
    }
    audio_events.clear();
    audio_close(ctx, open, false);
    expect("closing the open frees the later allocation under its key",
           freed_key(1, 23) && !open->native && playing({0, 0, 29, 0}), 1);
    audio_close(ctx, older, false);
}

/* An open takes the channel before the older reply is collected. */
static void test_open_after_grant(AROSMoira &cpu, bool waits)
{
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 2, 17);
    submit_allocation(ctx, open, 1, 23, 0, waits);
    if (waits)
        reply_audio(open->native);
    auto *winner = open_audio(cpu, 0x5400, 1, 29);
    collect_allocation(ctx, open);
    start_voices(cpu);
    expect("the open keeps the channel it took from a grant not yet collected",
           playing({29, 17, 0, 0}) && winner->paula_key[0] == 29 && !open->paula_key[0], 1);
    audio_close(ctx, open, false);
    audio_close(ctx, winner, false);
}

/* AUD0 as the native device keeps it. Each free retries the waiting requests
   in the order of their submission: the first takes the free channel, and a
   later one takes it from that only with a higher precedence. */
struct NativeChannel
{
    WORD key = 0;
    BYTE precedence = 0;
    std::vector<IORequest *> waiting;

    void take(WORD new_key, BYTE new_precedence)
    {
        key = new_key;
        precedence = new_precedence;
    }
    void release(WORD freed)
    {
        if (!key || freed != key)
            return;
        key = 0;
        auto retry = std::move(waiting);
        waiting.clear();
        for (auto *io : retry)
        {
            const BYTE wanted = io->io_Message.mn_Node.ln_Pri;
            if (key && wanted <= precedence)
            {
                waiting.push_back(io);
                continue;
            }
            take(reinterpret_cast<IOAudio *>(io)->ioa_AllocKey, wanted);
            reply_audio(io);
        }
    }
};

static NativeChannel native_channel;

/* A native program holds the channel under key 99. */
static void hold_channel()
{
    native_channel = {};
    native_channel.take(99, 5);
    audio_freed_hook = [](IORequest *io) {
        if (reinterpret_cast<IPTR>(io->io_Unit) & 1)
            native_channel.release(reinterpret_cast<IOAudio *>(io)->ioa_AllocKey);
    };
}

static void wait_for_channel(M68KEmuContext *ctx, M68KEmuContext::M68KIoMap *slot, WORD key, BYTE precedence)
{
    submit_allocation(ctx, slot, 1, key, precedence, true);
    native_channel.waiting.push_back(slot->native);
}

/* Two allocations wait in the device. One free grants the first, and the
   second takes the channel by its higher precedence. */
static void test_waiting_allocations(AROSMoira &cpu)
{
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 2, 17);
    auto *winner = copy_request(ctx, ADCMD_ALLOCATE, 1, 23);
    auto *loser = open_audio(cpu, 0x5400, 4, 29);
    hold_channel();
    wait_for_channel(ctx, loser, 19, 1);
    wait_for_channel(ctx, winner, 23, 2);
    auto *older = open_audio(cpu, 0x5600, 8, 31);
    expect("an allocation that waits saves no key", !open->paula_key[0] && !loser->paula_key[0], 1);
    native_channel.release(99);
    expect("the device grants both in turn", native_channel.key == 23 && native_channel.waiting.empty(), 1);
    collect_allocation(ctx, winner);
    start_voices(cpu);
    collect_allocation(ctx, loser);
    expect("the last of the waiting allocations has the channel",
           playing({23, 17, 29, 31}) && open->paula_key[0] == 23 && !loser->paula_key[0], 1);
    audio_freed_hook = nullptr;

    /* The program knows the key it chose and can free it before the reply. */
    auto *release = copy_request(ctx, ADCMD_FREE, 1, 23, 0x5300);
    audio_begin(ctx, release, IOF_QUICK);
    submit_allocation(ctx, winner, 1, 27, 0);
    reinterpret_cast<IOAudio *>(release->native)->ioa_AllocKey = 27;
    audio_begin(ctx, release, IOF_QUICK);
    collect_allocation(ctx, winner);
    expect("an allocation freed before its reply is collected is not attached",
           !open->paula_key[0] && !m68k_paula_holder(ctx, winner->native) &&
           playing({0, 17, 29, 31}), 1);
    audio_close(ctx, open, false);
    audio_close(ctx, loser, false);
    audio_close(ctx, older, false);
}

/* A native program with a higher precedence takes the channel between two
   grants, so the lower precedence comes last. Whatever order the bridge
   assumes, closing one open frees its own channel and not the other's. */
static void test_misleading_grants(AROSMoira &cpu, bool collect_last, bool close_first)
{
    auto *ctx = cpu.ctx;
    auto *first = open_audio(cpu, 0x5400, 4, 29);
    auto *last = open_audio(cpu, 0x5000, 2, 17);
    auto *copy = copy_request(ctx, ADCMD_ALLOCATE, 1, 23);
    hold_channel();
    wait_for_channel(ctx, first, 19, 2);
    wait_for_channel(ctx, copy, 23, 1);
    native_channel.release(99);
    expect("the higher precedence gets the free channel", native_channel.key, 19);
    native_channel.take(98, 3);
    native_channel.release(98);
    expect("the lower precedence gets it after the native program", native_channel.key, 23);
    if (collect_last)
        collect_allocation(ctx, first);
    expect("the request of the last grant can be deleted", m68k_release_copy(ctx, copy), 1);
    if (!collect_last)
        collect_allocation(ctx, first);

    /* A new copy that names the key belongs to the open that was granted it. */
    m68k_write16(ctx, 0x5000 + IOA_ALLOCKEY, 23);
    copy = copy_request(ctx, CMD_CLEAR, 1, 23, 0x5300);
    expect("a copy with the last key belongs to its open", copy->audio_owner == last, 1);
    expect("the new copy can be deleted", m68k_release_copy(ctx, copy), 1);

    audio_close(ctx, close_first ? first : last, false);
    expect("closing one open frees only its own grant", native_channel.key, close_first ? 23 : 0);
    audio_close(ctx, close_first ? last : first, false);
    expect("closing both opens leaves the channel free",
           native_channel.key == 0 && freed_key(1, 19) && freed_key(1, 23) && !last->native && !first->native, 1);
    audio_freed_hook = nullptr;
}

/* A free can be followed by a grant under the same key: to a request that
   waited, or to a new one sent before the reply of the free is collected. */
static void test_same_key_grant(AROSMoira &cpu, bool waited)
{
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 1, 17);
    auto *other = open_audio(cpu, 0x5400, 4, 29);
    auto *release = copy_request(ctx, ADCMD_FREE, 1, 17);
    hold_channel();
    native_channel.take(17, 0);
    if (waited)
        wait_for_channel(ctx, other, 17, 0);
    audio_begin(ctx, release, 0);
    if (!waited)
    {
        submit_allocation(ctx, other, 1, 17, 0);
        native_channel.take(17, 0);
    }
    collect_allocation(ctx, release);
    collect_allocation(ctx, other);
    start_voices(cpu);
    expect("the new grant plays under the key that was freed before",
           playing({17, 0, 29, 0}) && native_channel.key == 17, 1);
    audio_close(ctx, open, false);
    expect("closing the open that freed the key leaves the new grant",
           playing({17, 0, 29, 0}) && native_channel.key == 17, 1);
    audio_close(ctx, other, false);
    expect("closing the other open frees it", native_channel.key, 0);
    audio_freed_hook = nullptr;
}

/* A program can choose its key. One open lost the channel, and another was
   granted it later under the same key. */
static void test_shared_key(AROSMoira &cpu)
{
    auto *ctx = cpu.ctx;
    auto *lost = open_audio(cpu, 0x5000, 2, 17);
    auto *other = open_audio(cpu, 0x5400, 4, 29);
    hold_channel();
    submit_allocation(ctx, lost, 1, 23, 0);
    collect_allocation(ctx, lost);
    submit_allocation(ctx, other, 1, 23, 0);
    native_channel.take(23, 0);
    collect_allocation(ctx, other);
    audio_close(ctx, lost, false);
    expect("the first close leaves the key that the other open was granted too", native_channel.key, 23);
    audio_close(ctx, other, false);
    expect("the last close frees it", native_channel.key, 0);
    audio_freed_hook = nullptr;
}

/* A child that submits a request with a reply port of its own and ends. */
struct Child
{
    M68KEmuContext::M68KIoMap *slot;
    Task task{};
    MsgPort port{};
    Task *parent = m68kemu_host_task;
    MsgPort *bound, *private_port;

    explicit Child(M68KEmuContext::M68KIoMap *request) :
        slot(request), bound(request->native->io_Message.mn_ReplyPort), private_port(request->ownport)
    {
        port.mp_SigTask = m68kemu_host_task = &task;
        NEWLIST(&port.mp_MsgList);
        slot->native->io_Message.mn_ReplyPort = &port;
        slot->ownport = nullptr;
    }
    void end(M68KEmuContext *ctx)
    {
        m68k_gil_obtain(ctx);
        m68k_devices_task_end(ctx, &task, nullptr);
        m68k_gil_release(ctx);
        m68kemu_host_task = parent;
        expect("the exit of the submitter collects the reply",
               !slot->queued && !slot->pending && !GetMsg(&port), 1);
        slot->native->io_Message.mn_ReplyPort = bound;
        slot->ownport = private_port;
    }
};

static bool shows_failure(M68KEmuContext *ctx, ULONG addr, UWORD submitted)
{
    return static_cast<BYTE>(ctx->mem[addr + IO_ERROR]) == ADIOERR_ALLOCFAILED &&
           m68k_read32(ctx, addr + IO_UNIT) == 0 && m68k_read16(ctx, addr + IOA_ALLOCKEY) == submitted;
}

/* Without memory for the record of a grant, the device must not see the
   allocation, and the program must see the failure that the device gives
   without a free channel. */
static void test_unreserved_allocation(AROSMoira &cpu, bool copied, bool exits)
{
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 2, 17);
    const UWORD submitted = copied ? 23 : 0;
    auto *slot = copied ? copy_request(ctx, ADCMD_ALLOCATE, 1, submitted) : open;
    const ULONG addr = slot->m68k;
    const auto *io = slot->native;
    m68k_write16(ctx, addr + IOA_ALLOCKEY, submitted);
    m68k_write32(ctx, addr + IO_UNIT, 1);
    ctx->mem[addr + IO_ERROR] = 0;
    std::optional<Child> child;
    if (exits)
        child.emplace(slot);
    audio_events.clear();
    no_records = true;
    submit_allocation(ctx, slot, 1, submitted, 0);
    no_records = false;
    expect("the device sees no allocation without a record", audio_events.empty() && records.size() == 1, 1);
    expect("the failure shows before the reply is collected",
           io->io_Error == ADIOERR_ALLOCFAILED && shows_failure(ctx, addr, submitted) &&
           slot->queued && io->io_Message.mn_Node.ln_Type == NT_REPLYMSG, 1);
    if (child)
        child->end(ctx);
    else
        collect_allocation(ctx, slot);
    start_voices(cpu);
    expect("the program sees a failed allocation without a unit, with its own key",
           shows_failure(ctx, addr, submitted) && !open->paula_key[0] && playing({0, 17, 0, 0}), 1);

    submit_allocation(ctx, slot, 1, 31, 0);
    collect_allocation(ctx, slot);
    expect("the request can allocate again", playing({31, 17, 0, 0}) && open->paula_key[0] == 31, 1);
    audio_close(ctx, open, false);
    expect("no record outlives the open", records.size(), 0);
}

/* The program had this key before, so its new grant needs no new record. */
static void test_merged_grant(AROSMoira &cpu)
{
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 2, 17);
    auto *copy = copy_request(ctx, ADCMD_ALLOCATE, 1, 17);
    submit_allocation(ctx, copy, 1, 17, 0);
    collect_allocation(ctx, copy);
    start_voices(cpu);
    expect("one record holds two grants of one key",
           records.size() == 1 && !copy->paula_spare && playing({17, 17, 0, 0}), 1);
    audio_events.clear();
    audio_close(ctx, open, false);
    expect("closing the open frees both at once", freed_key(3, 17) && records.empty(), 1);
}

/* A waiting allocation gets no channel. Its record must go, at the latest
   when the slot is released. An allocation of nothing succeeds without a unit. */
enum class Unused { failed, aborted, exited, empty, closed };

static void test_unused_record(AROSMoira &cpu, bool copied, Unused end)
{
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 2, 17);
    auto *slot = copied ? copy_request(ctx, ADCMD_ALLOCATE, 1, 23) : open;
    auto *io = slot->native;
    std::optional<Child> child;
    if (end == Unused::exited)
        child.emplace(slot);
    submit_allocation(ctx, slot, 1, 23, 0, true);
    expect("a waiting allocation has its record", records.size() == 2 && slot->paula_spare, 1);
    if (end == Unused::failed || end == Unused::empty)
    {
        io->io_Error = end == Unused::failed ? ADIOERR_ALLOCFAILED : 0;
        io->io_Unit = nullptr;
        reply_audio(io);
    }
    else if (end == Unused::aborted)
        AbortIO(io);
    if (child)
        child->end(ctx);
    else if (end != Unused::closed)
        collect_allocation(ctx, slot);
    if (end != Unused::closed && end != Unused::empty)
        expect("an allocation that got no channel leaves no record",
               records.size() == 1 && !slot->paula_spare && !open->paula_key[0], 1);
    audio_close(ctx, open, false);
    expect("no record outlives the open", records.size(), 0);
}

/* The device grants a waiting allocation just before its waiter is stopped.
   Nothing is copied to the program, but the grant must be on record. */
static void test_stopped_wait(AROSMoira &cpu)
{
    static const BOOL stopped = TRUE;
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 2, 17);
    auto *copy = copy_request(ctx, ADCMD_ALLOCATE, 1, 23);
    hold_channel();
    wait_for_channel(ctx, copy, 23, 0);
    native_channel.release(99);
    stop_flag = &stopped;
    removed_audio_task = FindTask(NULL);
    m68k_gil_obtain(ctx);
    cpu.a1 = copy->m68k;
    m68k_WaitIO(ctx, &cpu);
    m68k_gil_release(ctx);
    removed_audio_task = nullptr;
    stop_flag = nullptr;
    expect("a stopped wait records the grant", open->paula_key[0] == 23 && !copy->pending, 1);
    m68k_paula_granted(ctx, copy->native);
    expect("the grant is recorded once", records.size() == 2 && !copy->paula_spare, 1);
    copy->queued = FALSE;
    audio_close(ctx, open, false);
    expect("closing the open frees the channel of the stopped wait",
           native_channel.key == 0 && records.empty(), 1);
    audio_freed_hook = nullptr;
}

/* The same for an open that asks for channels, also with the key of another
   open. The device is not opened. */
static void test_unreserved_open(AROSMoira &cpu, UWORD submitted)
{
    constexpr ULONG addr = 0x5000;
    auto *ctx = cpu.ctx;
    auto *other = open_audio(cpu, 0x5400, 4, 29);
    std::memcpy(ctx->mem + addr, ctx->mem + 0x5400, IOA_SIZE);
    m68k_write16(ctx, addr + IOA_ALLOCKEY, submitted);
    ctx->mem[0x700] = 1;
    cpu.a0 = 0x600;
    cpu.a1 = addr;
    const unsigned opens = audio_opens, closes = audio_closes;
    audio_events.clear();
    no_records = true;
    const auto result = static_cast<LONG>(m68k_OpenDevice(ctx, &cpu));
    no_records = false;
    expect("an open without a record for its grant fails",
           result == ADIOERR_ALLOCFAILED && !m68k_read32(ctx, addr + IO_DEVICE) &&
           shows_failure(ctx, addr, submitted), 1);
    expect("the device sees nothing of the failed open",
           !io_find(ctx, addr) && audio_opens == opens && audio_closes == closes &&
           audio_events.empty() && other->paula_key[2] == 29 && records.size() == 1, 1);

    audio_busy = true;
    const auto busy = static_cast<LONG>(m68k_OpenDevice(ctx, &cpu));
    audio_busy = false;
    expect("an open that the device refuses leaves no record",
           busy == ADIOERR_ALLOCFAILED && !io_find(ctx, addr) && records.size() == 1, 1);

    auto *open = open_audio(cpu, addr, 1, 31);
    start_voices(cpu);
    expect("the program can open it again", playing({31, 0, 29, 0}) && open->paula_key[0] == 31, 1);
    audio_close(ctx, open, false);
    audio_close(ctx, other, false);
    expect("no record outlives the opens", records.size(), 0);
}

/* An open without a length allocates nothing and needs no record. Exec clears
   io_Unit first. The native double does not, so the length alone decides. */
static void test_open_without_length(AROSMoira &cpu)
{
    constexpr ULONG addr = 0x5000;
    auto *ctx = cpu.ctx;
    std::memcpy(ctx->mem + 0x600, AUDIONAME, sizeof(AUDIONAME));
    m68k_write32(ctx, addr + IO_UNIT, 1);
    m68k_write16(ctx, addr + IOA_ALLOCKEY, 17);
    cpu.a0 = 0x600;
    cpu.a1 = addr;
    expect("open without an allocation", m68k_OpenDevice(ctx, &cpu), 0);
    auto *open = io_find(ctx, addr);
    expect("an open without a length records no grant",
           records.empty() && !open->paula_key[0] && !m68k_paula_holder(ctx, open->native), 1);
    audio_close(ctx, open, false);
}

static void expect_unsent(const M68KEmuContext::M68KIoMap *slot)
{
    expect("the free waits marked and unsent",
           slot->draining && !slot->pending && !slot->queued && audio_events.empty(), 1);
}

static void test_busy_free(AROSMoira &cpu)
{
    static M68KEmuContext::M68KIoMap *slot;
    static Task stopped;
    auto *ctx = cpu.ctx;
    auto *open = open_audio(cpu, 0x5000, 3, 17);
    slot = copy_request(ctx, ADCMD_FREE, 1, 17);
    start_voices(cpu);
    audio_events.clear();

    auto *saved = m68kemu_host_task;
    m68kemu_host_task = &stopped;
    bind_port(ctx, [] {
        expect_unsent(slot);
        removed_audio_task = &stopped;
    });
    audio_begin(ctx, slot, 0);
    removed_audio_task = nullptr;
    m68kemu_host_task = saved;
    expect("a task stopped in the wait returns an aborted free and keeps both channels",
           slot->native->io_Error == IOERR_ABORTED && (slot->native->io_Flags & IOF_QUICK) &&
           slot->native->io_Message.mn_Node.ln_Type == NT_FREEMSG && !slot->draining &&
           !slot->pending && !slot->queued && audio_events.empty() &&
           !ctx->chipset.paula->waiters && playing({17, 17, 0, 0}), 1);

    bind_port(ctx, [] {
        expect_unsent(slot);
        release_port();
        /* The native free ends the write before it replies. */
        complete_audio(0, IOERR_ABORTED);
    });
    audio_begin(ctx, slot, IOF_QUICK);
    port_wait = nullptr;
    expect("the free is sent once the port is released",
           port_woken == saved && audio_events.size() == 1 && audio_events[0][0] == ADCMD_FREE &&
           playing({0, 17, 0, 0}) && !slot->draining && !slot->pending, 1);
    audio_close(ctx, open, false);
}

static void test_program_allocations(void (*scenario)(AROSMoira &))
{
    auto ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> memory(0x10000);
    ctx->mem = audio_memory = memory.data();
    ctx->mem_size = memory.size();
    AROSMoira cpu(ctx.get());
    audio_events.clear();
    records.clear();
    audio_async = track_audio_replies = true;
    m68k_chipset_start(ctx.get());
    scenario(cpu);
    expect("all channel replies collected once", bad_audio_unlinks | queued_audio_replies, 0);
    m68k_chipset_close(ctx.get());
    audio_async = track_audio_replies = false;
}
