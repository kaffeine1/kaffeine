/* Copyright (C) 2026, The AROS Development Team. All rights reserved. */

static constexpr ULONG mixer_code = 0x900;
static constexpr UWORD mixer_bits = INTF_AUD0 | INTF_AUD1 | INTF_AUD2 | INTF_AUD3;

static void mixer_buffers(AROSMoira &cpu, ULONG base)
{
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
    {
        ULONG reg = CUSTOM_BASE + PAULA_AUD0 + 16 * ch;
        ULONG sample = base + ch * 0x400;
        cpu.write16(reg, sample >> 16);
        cpu.write16(reg + 2, sample & 0xFFFF);
    }
}

static void start_mixer(AROSMoira &cpu, IOAudio &holder, UWORD mask = DMA_AUDIO)
{
    constexpr ULONG interrupt = 0x400;
    audio_result(cpu.ctx, 0, holder, ADCMD_ALLOCATE, mask, 17);
    install_chipset_irq(cpu.ctx);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, mixer_bits);
    m68k_write32(cpu.ctx, interrupt + IRQ_IS_CODE, mixer_code);
    exec_irq(cpu, 162, INTB_AUD0, interrupt);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTENA, INTF_SETCLR | INTF_AUD0);
    mixer_buffers(cpu, 0x2000);
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
    {
        ULONG reg = CUSTOM_BASE + PAULA_AUD0 + 16 * ch;
        cpu.write16(reg + 4, 0x100);
        cpu.write16(reg + 6, 208);
        cpu.write16(reg + 8, 0);
    }
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, INTF_SETCLR | DMA_AUDIO);
}

static bool mixer_pass(AROSMoira &cpu, ULONG base, ULONG bytes)
{
    if (audio_events.size() != ADHARD_CHANNELS || !playing({17, 17, 17, 17}) ||
        (snapshot_requests & mixer_bits) || (cpu.read16(0xDFF01E) & mixer_bits) != mixer_bits)
        return false;
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
    {
        const AudioEvent pass{CMD_WRITE, 1U << ch, 17, ADIOF_PERVOL,
                              base + ch * 0x400, bytes, 208, 0, 1};
        if (audio_events[ch] != pass)
            return false;
    }
    return true;
}

static void mixer_handler(AROSMoira &cpu)
{
    poll(cpu, mixer_code, 1024);
    bool entered = cpu.ipl == 4 && start_irq(cpu, 4);
    bool called = entered && cpu.a5 == mixer_code && cpu.d1 == INTF_AUD0 &&
                  (cpu.read16(0xDFF01E) & mixer_bits) == mixer_bits;
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, mixer_bits);
    expect("Wait polls the acknowledged unlocked pass",
           m68k_chipset_wait_us(cpu.ctx, 0, 0), PAULA_WAIT_US);
    mixer_buffers(cpu, 0x2200);
    /* Write each LEN during the pass that plays and after its end. */
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
    {
        cpu.write16(CUSTOM_BASE + PAULA_AUD0 + 16 * ch + 4, 0x80);
        complete_audio(ch);
        cpu.write16(CUSTOM_BASE + PAULA_AUD0 + 16 * ch + 4, 0x80);
    }
    poll(cpu, mixer_code, 1024);
    bool another = entered && return_irq(cpu, 4, 0);
    cpu.sr = 0;
    expect("only AUD0 dispatches and the handler sees every request on entry", called && !another, 1);
    expect("LEN writes in the handler queue no repeat or early reload",
           audio_events.empty() && !queued_audio_replies, 1);
}

static void test_vector_audio(AROSMoira &cpu)
{
    IOAudio holder{};
    snapshot_chip = &cpu.ctx->chipset;
    snapshot_requests = 0;
    start_mixer(cpu, holder);
    const UWORD latched = cpu.ctx->chipset.intreq;
    cpu.ctx->chipset.intreq &= ~mixer_bits;
    expect("a vector group that plays is a wait source",
           m68k_chipset_wait_source(cpu.ctx, 0, 0) && !m68k_chipset_wait_source(cpu.ctx, 0, 4), 1);
    cpu.ctx->chipset.intreq = latched;
    expect("unlocked DMA snapshots every voice before latching all requests",
           mixer_pass(cpu, 0x2000, 0x200) && !cpu.ctx->ioreqs[0].paula_task[0], 1);
    audio_events.clear();
    mixer_handler(cpu);
    poll(cpu, mixer_code, 1024);
    expect("the next AUD0 request follows all updated one-cycle spans",
           cpu.ipl == 4 && mixer_pass(cpu, 0x2200, 0x100), 1);
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
        complete_audio(ch);
    m68k_chipset_poll_irq(cpu.ctx, TRUE, 0x2400);
    expect("a masked poll drains the group without passing the pending AUD0",
           !queued_audio_replies && playing({}) && audio_events.size() == ADHARD_CHANNELS, 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, mixer_bits);
    audio_events.clear();
    mixer_buffers(cpu, 0x2000);
    poll(cpu, mixer_code, 1024);
    expect("the acknowledged group takes the updated pointers together",
           mixer_pass(cpu, 0x2000, 0x100), 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, mixer_bits);
    audio_events.clear();
    bool together = true;
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
    {
        complete_audio(ch);
        poll(cpu, mixer_code, 1024);
        if (ch + 1 < ADHARD_CHANNELS && (cpu.ipl || !audio_events.empty()))
            together = false;
    }
    expect("staggered replies produce one complete set of new spans",
           together && cpu.ipl == 4 && mixer_pass(cpu, 0x2000, 0x100), 1);
    snapshot_chip = nullptr;
    bool pending = cpu.ipl == 4;
    m68k_paula_free(cpu.ctx);
    poll(cpu, mixer_code, 1024);
    expect("holder teardown cancels the pending group and drains every reply",
           pending && !cpu.ipl && !cpu.ctx->chipset.paula && playing({}) &&
           !(cpu.read16(0xDFF01E) & mixer_bits) && !(cpu.read16(0xDFF002) & DMA_AUDIO) &&
           !queued_audio_replies && !bad_audio_unlinks, 1);
}

static void test_vector_master_off(AROSMoira &cpu)
{
    IOAudio holder{};
    cpu.write16(CUSTOM_BASE + CUSTOM_INTENA, INTF_INTEN);
    start_mixer(cpu, holder, 3);
    poll(cpu, mixer_code, 1024);
    expect("DMA started with INTEN off waits with the requests of the group",
           !cpu.ipl && playing({17, 17, 0, 0}) &&
           (cpu.read16(0xDFF01E) & mixer_bits) == (INTF_AUD0 | INTF_AUD1), 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTENA, INTF_SETCLR | INTF_INTEN);
    poll(cpu, mixer_code, 1024);
    expect("turning INTEN on calls the vector",
           cpu.ipl == 4 && start_irq(cpu, 4) && cpu.a5 == mixer_code && cpu.d1 == INTF_AUD0, 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, mixer_bits);
    expect("the first request ends the dispatch", return_irq(cpu, 4, 0), 0);
    cpu.sr = 0;
    m68k_paula_free(cpu.ctx);
}

static void test_vector_stop(AROSMoira &cpu)
{
    IOAudio holder{}, peer{};
    audio_result(cpu.ctx, 1, peer, ADCMD_ALLOCATE, 12, 23);
    start_mixer(cpu, holder, 3);
    constexpr UWORD pair = INTF_AUD0 | INTF_AUD1;
    bool grouped = (cpu.read16(0xDFF01E) & mixer_bits) == pair && playing({17, 17, 23, 23});
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, 3);
    expect("stopping the vector pair preserves its requests and leaves the other key playing",
           grouped && (cpu.read16(0xDFF01E) & mixer_bits) == pair && playing({0, 0, 23, 23}) &&
           m68k_chipset_wait_us(cpu.ctx, 0, 0) == 0, 1);
    clock_lo += 84;  /* two periods of 208 colour clocks */
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, pair);
    expect("acknowledging after the word end leaves the pair idle and the other key playing",
           !(cpu.read16(0xDFF01E) & mixer_bits) && playing({0, 0, 23, 23}) &&
           m68k_chipset_wait_us(cpu.ctx, 0, 0) == 0xFFFFFFFFu, 1);
    clock_lo += 84;
    expect("neither stopped voice requests again", cpu.read16(0xDFF01E) & mixer_bits, 0);

    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, INTF_SETCLR | 3);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, INTF_AUD0);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, 3);
    expect("the group stop leaves the cleared voice clear", cpu.read16(0xDFF01E) & mixer_bits, INTF_AUD1);
    clock_lo += 84;
    expect("the cleared voice requests at its word end", cpu.read16(0xDFF01E) & mixer_bits, pair);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, pair);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, INTF_SETCLR | 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, INTF_SETCLR | 2);
    bool separate = (cpu.read16(0xDFF01E) & mixer_bits) == INTF_AUD0;
    complete_audio(1);
    cpu.write16(CUSTOM_BASE + PAULA_AUD0 + 16 + 4, 8);
    expect("a later AUD1 start keeps ordinary repeats beside the restarted AUD0 vector",
           separate && !audio_events.empty() && audio_events.back()[8] == 0 &&
           playing({17, 17, 23, 23}), 1);
    audio_events.clear();
    write_loop(cpu, 0, 0x500, 4);
    write_loop(cpu, 1, 0x2400, 8);
    expect("the same length sends nothing for the vector or its neighbour",
           audio_events.empty() && audio_waiting[0].empty() && audio_waiting[1].empty(), 1);
    write_loop(cpu, 1, 0x600, 4);
    expect("only the repeat of the neighbour takes another length at the end of its pass",
           audio_events.size() == 2 && audio_events[0][1] == 2 && audio_events[0][8] == 0 &&
           audio_events[1][0] == ADCMD_FINISH && audio_events[1][1] == 2 &&
           audio_waiting[0].empty() && audio_waiting[1].size() == 1, 1);
    m68k_paula_detach(cpu.ctx, &holder.ioa_Request, nullptr);
    expect("closing the holder clears its pending AUD0 and preserves both peer channels",
           !(cpu.read16(0xDFF01E) & mixer_bits) && !(cpu.read16(0xDFF002) & 1) &&
           playing({0, 0, 23, 23}) && audio_waiting[1].empty(), 1);
    m68k_paula_free(cpu.ctx);
}

static void free_result(AROSMoira &cpu, IOAudio &request, unsigned index, UWORD mask, BYTE error)
{
    auto &slot = cpu.ctx->ioreqs[index];
    slot.m68k = 0x5000 + index * 0x100;
    slot.native = &request.ioa_Request;
    slot.kind = DEV_AUDIO;
    slot.pending = true;
    slot.paula_saved = false;
    slot.native->io_Command = ADCMD_FREE;
    slot.native->io_Unit = reinterpret_cast<struct Unit *>(static_cast<IPTR>(mask));
    slot.native->io_Error = error;
    m68k_ioreq_out(cpu.ctx, slot.native);
    expect("the free result reaches program memory through the device map",
           !slot.pending && !slot.draining && m68k_read32(cpu.ctx, slot.m68k + IO_UNIT) == mask, 1);
}

/* A stop takes the voice out of its group and leaves its request set. */
static void test_vector_stopped_free(AROSMoira &cpu)
{
    IOAudio holder{};
    start_mixer(cpu, holder, 3);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, 1);
    bool pending = cpu.read16(0xDFF01E) & INTF_AUD0;
    free_result(cpu, holder, 0, 1, 0);
    poll(cpu, mixer_code, 1024);
    expect("freeing a voice after its stop leaves nothing for its handler",
           pending && !cpu.ipl && (cpu.read16(0xDFF01E) & mixer_bits) == INTF_AUD1, 1);
    cpu.ctx->ioreqs[0] = {};
    m68k_paula_free(cpu.ctx);
}

static void test_vector_free(AROSMoira &cpu)
{
    IOAudio holder{}, copy{};
    start_mixer(cpu, holder, 7);
    audio_events.clear();
    auto &chip = cpu.ctx->chipset;
    auto &owner = cpu.ctx->ioreqs[0];
    owner.native = &holder.ioa_Request;
    owner.kind = DEV_AUDIO;
    owner.m68k = 0x5000;
    cpu.ctx->ioreqs[1].audio_owner = &owner;
    copy.ioa_Request.io_Device = &audio_device;
    copy.ioa_AllocKey = 23;
    free_result(cpu, copy, 1, 1, 0);
    copy.ioa_AllocKey = holder.ioa_AllocKey;
    free_result(cpu, copy, 1, 1, IOERR_ABORTED);
    expect("a foreign key and a rejected command leave the allocation intact",
           playing({17, 17, 17, 0}) && (chip.intreq & INTF_AUD0), 1);

    m68k_chipset_irq_start(cpu.ctx, 4);
    expect("level 4 has selected AUD0 before the free", chip.irq[4].pending, INTF_AUD0);
    complete_audio(0, IOERR_ABORTED);
    free_result(cpu, copy, 1, 1, ADIOERR_NOALLOCATION);
    expect("the free withdraws AUD0 from the active snapshot", chip.irq[4].pending, 0);
    M68KIrqCall call{};
    bool dispatched = m68k_chipset_irq_next(cpu.ctx, 4, 0, &call);
    expect("a copy frees the returned subset before polling or dispatch",
           chip.paula && chip.paula->mask == 6 && chip.paula->ch[1].vector_group == 6 &&
           !(chip.dmacon & 1) && !(chip.intreq & INTF_AUD0) && !queued_audio_replies && !dispatched, 1);
    complete_audio(1, IOERR_ABORTED);
    free_result(cpu, holder, 0, 2, 0);
    expect("a partial holder free preserves the remaining voice and its request",
           chip.paula && chip.paula->mask == 4 && chip.paula->ch[2].vector_group == 4 &&
           (chip.dmacon & 7) == 4 && (chip.intreq & mixer_bits) == INTF_AUD2 &&
           playing({0, 0, 17, 0}) && !queued_audio_replies, 1);
    complete_audio(2, IOERR_ABORTED);
    free_result(cpu, copy, 1, 4, 0);
    expect("the final free through a copy releases the holder",
           !chip.paula && !(chip.intreq & mixer_bits) && !(chip.dmacon & 7) &&
           !queued_audio_replies && !bad_audio_unlinks, 1);
    expect("no extra command flushes a unit already reset by the native free",
           audio_events.empty(), 1);
    cpu.ctx->ioreqs[1] = {};
    owner = {};
    m68k_paula_free(cpu.ctx);
}

static void expect_waiting_vector()
{
    auto *ctx = port_context;
    const auto *p = ctx->chipset.paula;
    const auto &slot = ctx->ioreqs[1];
    expect("the submitting copy waits marked and unsent",
           slot.draining && !slot.pending && !slot.queued && !slot.submitter, 1);
    expect("the control owner can still dispatch AUD0 before FREE",
           !ctx->gil.owner && p->port->mp_SigTask == &control_owner && p->waiters &&
           p->waiters->task == FindTask(NULL) && audio_events.empty() &&
           playing({17, 17, 0, 0}) && (ctx->chipset.intreq & INTF_AUD0), 1);
}

static void resume_control_owner()
{
    expect_waiting_vector();
    auto *submitter = FindTask(NULL);
    m68kemu_host_task = &control_owner;
    m68k_gil_obtain(port_context);
    paula_end_wait(port_context->chipset.paula);
    m68k_gil_release(port_context);
    expect("unbinding the control port wakes the submitting task", port_woken == submitter, 1);
}

static void test_vector_busy_free(AROSMoira &cpu)
{
    static Task stopped_submitter;
    IOAudio holder{}, copy{};
    MsgPort replies{};
    auto *ctx = cpu.ctx;
    auto &chip = ctx->chipset;
    auto &owner = ctx->ioreqs[0];
    auto &slot = ctx->ioreqs[1];
    start_mixer(cpu, holder, 3);
    owner.native = &holder.ioa_Request;
    owner.kind = DEV_AUDIO;
    owner.m68k = 0x5000;
    slot.audio_owner = &owner;
    slot.native = &copy.ioa_Request;
    slot.kind = DEV_AUDIO;
    slot.m68k = 0x5100;
    slot.native->io_Device = &audio_device;
    slot.native->io_Command = ADCMD_FREE;
    slot.native->io_Unit = reinterpret_cast<Unit *>(1);
    NEWLIST(&replies.mp_MsgList);
    slot.native->io_Message.mn_ReplyPort = &replies;

    /* Pause the owner with its port bound as in ADCMD_PERVOL. */
    m68kemu_host_task = &control_owner;
    m68k_gil_obtain(ctx);
    expect("AUD0 is deliverable before the control operation", m68k_chipset_poll_irq(ctx, FALSE, 0), 4);
    bind_port(ctx, [] {
        expect_waiting_vector();
        removed_audio_task = FindTask(NULL);
        port_wait = resume_control_owner;
    });
    expect("the control operation gives up the program lock", paula_drop_gil(ctx), 1);
    audio_events.clear();
    m68kemu_host_task = &stopped_submitter;
    m68k_gil_obtain(ctx);
    copy.ioa_AllocKey = 23;
    audio_free_hook = [](IORequest *io) {
        io->io_Error = ADIOERR_NOALLOCATION;
        io->io_Unit = nullptr;
    };
    audio_begin(ctx, &slot, IOF_QUICK);
    expect("a different allocation need not wait for this port",
           !removed_audio_task && audio_events.size() == 1 && audio_events.front()[0] == ADCMD_FREE &&
           slot.native->io_Error == ADIOERR_NOALLOCATION && !slot.pending && !slot.queued, 1);
    audio_events.clear();
    copy.ioa_AllocKey = holder.ioa_AllocKey;
    slot.native->io_Unit = reinterpret_cast<Unit *>(1);
    audio_free_hook = [](IORequest *io) {
        auto *c = port_context;
        expect("native free starts only after the control owner releases the port",
               c->gil.owner == FindTask(NULL) && !c->chipset.paula->port->mp_SigTask &&
               port_woken == FindTask(NULL) && c->ioreqs[1].pending && c->ioreqs[1].queued, 1);
        complete_audio(0, IOERR_ABORTED);
        reply_audio(io);
    };
    audio_begin(ctx, &slot, 0);
    expect("removal unlinks the waiter without freeing the channel or losing a result",
           removed_audio_task == FindTask(NULL) && !chip.paula->waiters &&
           slot.native->io_Error == IOERR_ABORTED && slot.native->io_Message.mn_Node.ln_Type == NT_FREEMSG &&
           !slot.draining && !slot.pending && !slot.queued && audio_events.empty() &&
           chip.paula->mask == 3 && (chip.intreq & INTF_AUD0) && !queued_audio_replies, 1);
    m68k_gil_release(ctx);
    removed_audio_task = nullptr;

    m68kemu_host_task = &test_task;
    m68k_gil_obtain(ctx);
    audio_begin(ctx, &slot, 0);
    audio_free_hook = nullptr;
    port_wait = nullptr;
    expect("the acknowledged free leaves only its own reply queued and AUD1 playing",
           audio_events.size() == 1 && audio_events.front()[0] == ADCMD_FREE &&
           !slot.draining && !slot.pending && slot.queued && queued_audio_replies == 1 &&
           replies.mp_MsgList.lh_Head == &slot.native->io_Message.mn_Node &&
           chip.paula && chip.paula->mask == 2 && !(chip.intreq & INTF_AUD0) &&
           !(chip.dmacon & 1) && playing({0, 17, 0, 0}), 1);
    m68k_gil_release(ctx);
    m68kemu_host_task = &control_owner;
    m68k_gil_obtain(ctx);
    expect("the resumed owner cannot dispatch the old vector before reply collection",
           m68k_chipset_poll_irq(ctx, FALSE, 0), 0);
    m68k_gil_release(ctx);
    m68kemu_host_task = &test_task;
    m68k_gil_obtain(ctx);
    WaitIO(slot.native);
    m68k_paula_free(ctx);
    m68k_gil_release(ctx);
    slot = {};
    owner = {};
}

static void test_vector_loss(AROSMoira &cpu)
{
    IOAudio holder{};
    start_mixer(cpu, holder);
    audio_events.clear();
    complete_audio(1, IOERR_ABORTED);
    audio_stolen = true;
    poll(cpu, mixer_code, 1024);
    audio_stolen = false;
    expect("CMD_READ confirms loss of the masked voice with its own key",
           !audio_events.empty() && audio_events[0][0] == CMD_READ &&
           audio_events[0][1] == 2 && audio_events[0][2] == 17 &&
           (cpu.read16(0xDFF01E) & mixer_bits) == (mixer_bits & ~INTF_AUD1) &&
           !(cpu.read16(0xDFF002) & 2) && playing({17, 0, 17, 17}), 1);
    complete_audio(0, ADIOERR_NOALLOCATION);
    poll(cpu, mixer_code, 1024);
    expect("a lost AUD0 key cancels delivery without clearing the surviving requests",
           !cpu.ipl && !(cpu.read16(0xDFF002) & 3) && playing({0, 0, 17, 17}) &&
           (cpu.read16(0xDFF01E) & mixer_bits) == (INTF_AUD2 | INTF_AUD3), 1);
    complete_audio(2, ADIOERR_CHANNELSTOLEN);
    complete_audio(3, ADIOERR_NOALLOCATION);
    poll(cpu, mixer_code, 1024);
    expect("losing the final key releases the holder and cancels all remaining requests",
           !cpu.ctx->chipset.paula && playing({}) && !(cpu.read16(0xDFF01E) & mixer_bits), 1);
    m68k_paula_free(cpu.ctx);
}

static void test_vector_replace(AROSMoira &cpu)
{
    IOAudio holder{}, replacement{};

    start_mixer(cpu, holder, 3);
    replacement.ioa_Request.io_Device = &audio_device;
    replacement.ioa_Request.io_Unit = reinterpret_cast<struct Unit *>(12);
    replacement.ioa_AllocKey = 23;
    m68k_paula_attach(cpu.ctx, &replacement.ioa_Request);
    expect("a second key starts without displacing the vector pair",
           playing({17, 17, 23, 23}) && (cpu.read16(0xDFF01E) & mixer_bits) ==
           (INTF_AUD0 | INTF_AUD1), 1);
    replacement.ioa_Request.io_Unit = reinterpret_cast<Unit *>(2);
    m68k_paula_attach(cpu.ctx, &replacement.ioa_Request);
    expect("only the replaced member leaves the group",
           playing({17, 0, 23, 23}) && (cpu.read16(0xDFF01E) & mixer_bits) == INTF_AUD0 &&
           (cpu.read16(0xDFF002) & DMA_AUDIO) == 13, 1);
    m68k_paula_detach(cpu.ctx, &replacement.ioa_Request, nullptr);
    expect("detaching a reused holder follows all its channels", playing({17, 0, 0, 0}), 1);
    m68k_paula_free(cpu.ctx);
}

static void test_vector_lock(AROSMoira &cpu)
{
    IOAudio holder{}, lock{};
    lock.ioa_Request.io_Device = &audio_device;
    lock.ioa_Request.io_Command = ADCMD_LOCK;
    lock.ioa_Request.io_Unit = reinterpret_cast<struct Unit *>(1);
    lock.ioa_AllocKey = 17;
    auto &owner = cpu.ctx->ioreqs[0];
    auto &slot = cpu.ctx->ioreqs[1];
    slot.audio_owner = &owner;
    slot.native = &lock.ioa_Request;
    slot.submitter = FindTask(nullptr);
    slot.queued = true;
    slot.native->io_Message.mn_Node.ln_Type = NT_MESSAGE;
    start_mixer(cpu, holder, 3);
    expect("a pending lock excludes the only enabled vector from the group",
           playing({17, 17, 0, 0}) && (cpu.read16(0xDFF01E) & mixer_bits) == INTF_AUD0 &&
           owner.paula_task[0] == slot.submitter && !owner.paula_task[1] &&
           m68k_chipset_wait_us(cpu.ctx, 0, 0) == 0, 1);
    complete_audio(0);
    expect("IPL 4 keeps the completed locked channel waiting for its pending vector",
           !m68k_chipset_wait_irq(cpu.ctx, 0, 4) && !audio_pending[0] &&
           !queued_audio_replies && (cpu.ctx->chipset.intreq & INTF_AUD0), 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, INTF_AUD0);
    poll(cpu, mixer_code, 1024);
    expect("the locked channel reloads independently of its unlocked peer",
           playing({17, 17, 0, 0}) && (cpu.read16(0xDFF01E) & mixer_bits) == INTF_AUD0, 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, 1);
    expect("stopping the locked channel keeps its pass request",
           playing({0, 17, 0, 0}) && (cpu.read16(0xDFF01E) & mixer_bits) == INTF_AUD0, 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, INTF_AUD0);
    clock_lo += 84;
    expect("an early clear lets the stopped locked channel request again",
           cpu.read16(0xDFF01E) & mixer_bits, INTF_AUD0);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, INTF_SETCLR | 1);
    expect("the locked pass restarts with AUD0 pending",
           playing({17, 17, 0, 0}) && (cpu.read16(0xDFF01E) & mixer_bits) == INTF_AUD0, 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, INTF_AUD0);
    clock_lo += 84;
    expect("the restart cancels the next locked word", cpu.read16(0xDFF01E) & mixer_bits, 0);
    slot = {};
    m68k_paula_free(cpu.ctx);
}

/* Poll the hardware latch, not D1. A bounded loop turns a missing voice
   into a failure even when its native completion comes during level 4. */
static void poll_open_voices(AROSMoira &cpu, UWORD wanted, bool staggered)
{
    poll(cpu, mixer_code, 1024);
    bool entered = cpu.ipl == 4 && start_irq(cpu, 4);
    const UWORD entry_mask = staggered ? INTF_AUD0 : wanted;
    expect("the first ready voice enters the level 4 handler",
           entered && cpu.a5 == mixer_code && cpu.d1 == entry_mask, 1);
    UWORD seen = cpu.read16(0xDFF01E) & mixer_bits;
    if (staggered)
        expect("only AUD0 has finished at entry", seen, INTF_AUD0);
    for (unsigned ch = 1; ch < ADHARD_CHANNELS && seen != wanted; ++ch)
    {
        if (staggered)
            complete_audio(ch);
        poll(cpu, mixer_code, 1024);
        seen = cpu.read16(0xDFF01E) & mixer_bits;
    }
    expect("INTREQR contains every voice the handler is waiting for", seen, wanted);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, wanted);
    if (staggered)
    {
        expect("all four units repeat independently on the original keys",
               audio_events.size() == 4 && playing({1, 2, 3, 4}), 1);
        for (const auto &event : audio_events)
            expect("each vector pass sends one cycle", event[0] == CMD_WRITE && event[8] == 1, 1);
        /* AUD2 arrived after entry. Its second completion must not take
           the new pointer with the old length while the handler runs. */
        cpu.write16(0xDFF0C2, 0x300);
        complete_audio(2);
        poll(cpu, mixer_code, 1024);
        expect("a late voice waits for the handler to finish its updates",
               playing({1, 2, 0, 4}) && !(cpu.read16(0xDFF01E) & mixer_bits), 1);
        cpu.write16(0xDFF0C4, 6);
    }
    expect("one acknowledgement finishes the selected vectors",
           entered && !return_irq(cpu, 4, 0), 1);
    cpu.sr = 0;
}

static void test_four_opens(AROSMoira &cpu)
{
    auto *ctx = cpu.ctx;
    constexpr ULONG name = 0x600, request = 0x5000;
    const unsigned opens = audio_opens, closes = audio_closes;
    std::memcpy(ctx->mem + name, AUDIONAME, sizeof(AUDIONAME));
    next_open_key = 1;
    install_chipset_irq(ctx);
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
    {
        ULONG addr = request + ch * IOA_SIZE;
        ULONG channel = 0x700 + ch;
        ctx->mem[channel] = 1U << ch;
        m68k_write32(ctx, addr + IOA_DATA, channel);
        m68k_write32(ctx, addr + IOA_LENGTH, 1);
        cpu.a0 = name;
        cpu.a1 = addr;
        cpu.d0 = cpu.d1 = 0;
        expect("open a single unit through the device bridge", m68k_OpenDevice(ctx, &cpu), 0);
        expect("the program receives the individual unit and key",
               m68k_read32(ctx, addr + IO_UNIT) == (1U << ch) &&
               m68k_read16(ctx, addr + IOA_ALLOCKEY) == ch + 1, 1);
        ULONG interrupt = 0x400 + 32 * ch;
        m68k_write32(ctx, interrupt + IRQ_IS_CODE, mixer_code);
        exec_irq(cpu, 162, INTB_AUD0 + ch, interrupt);
    }
    next_open_key = 0;

    /* With audio interrupts still masked, LEN should queue an indefinite
       repeat on each of the four original allocations. */
    start_voices(cpu);
    expect("all four units start before vector playback", playing({1, 2, 3, 4}), 1);
    audio_events.clear();
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
    {
        complete_audio(ch);
        cpu.write16(CUSTOM_BASE + PAULA_AUD0 + 16 * ch + 4, 4);
    }
    bool repeating = audio_events.size() == ADHARD_CHANNELS;
    for (const auto &event : audio_events)
        repeating = repeating && event[0] == CMD_WRITE && event[8] == 0;
    expect("each unit repeats on its own key", repeating && playing({1, 2, 3, 4}), 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, DMA_AUDIO);
    audio_events.clear();
    cpu.write16(CUSTOM_BASE + CUSTOM_INTENA, INTF_SETCLR | mixer_bits);
    start_voices(cpu);
    expect("all four opens start their own native write",
           audio_opens == opens + 4 && audio_events.size() == 4 && playing({1, 2, 3, 4}), 1);
    poll_open_voices(cpu, mixer_bits, false);

    audio_events.clear();
    complete_audio(0);
    poll_open_voices(cpu, mixer_bits, true);
    poll_open_voices(cpu, INTF_AUD2, false);
    expect("the late voice reloads the updated span after return",
           playing({1, 2, 3, 4}) && audio_events.size() == 5 &&
           audio_events.back()[4] == 0x300 && audio_events.back()[5] == 12, 1);

    /* A register stop must reach paula_reclaim, AbortIO and CMD_FLUSH. */
    audio_events.clear();
    unsigned aborted = audio_aborts;
    cpu.write16(0xDFF0D6, 443);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, 8);
    expect("only unit 8 is controlled, aborted and flushed",
           audio_aborts == aborted + 1 && audio_events.size() == 2 &&
           audio_events[0][0] == ADCMD_PERVOL && audio_events[0][1] == 8 &&
           audio_events[0][2] == 4 && audio_events[1][0] == CMD_FLUSH &&
           audio_events[1][1] == 8 && audio_events[1][2] == 4 &&
           playing({1, 2, 3, 0}) && !queued_audio_replies, 1);

    /* A program write uses its mapped request, unlike the DMA writes. */
    auto *slot = io_find(ctx, request + 3 * IOA_SIZE);
    expect("the fourth request remains mapped after DMA stops", slot != nullptr, 1);
    if (slot)
    {
        cpu.a1 = slot->m68k;
        m68k_write16(ctx, cpu.a1 + IO_COMMAND, CMD_WRITE);
        m68k_write32(ctx, cpu.a1 + IOA_DATA, 0x230);
        m68k_write32(ctx, cpu.a1 + IOA_LENGTH, 8);
        slot->native->io_Command = CMD_WRITE;
        io_in(ctx, slot);
        audio_begin(ctx, slot, 0);
        expect("the stopped unit accepts a program write", audio_pending[3] == slot->native, 1);
        m68k_AbortIO(ctx, &cpu);
        expect("Exec abort replies only to the fourth open",
               audio_aborts == aborted + 2 && slot->native->io_Error == IOERR_ABORTED &&
               queued_audio_replies == 1 && playing({1, 2, 3, 0}), 1);
        if (CheckIO(slot->native))
        {
            WaitIO(slot->native);
            expect("collection returns the fourth request",
                   m68k_ioreq_getmsg(ctx, &slot->native->io_Message), cpu.a1);
            expect("the program sees the abort", ctx->mem[cpu.a1 + IO_ERROR],
                   static_cast<UBYTE>(IOERR_ABORTED));
        }
    }
    audio_events.clear();
    for (unsigned ch = 0; ch < 3; ++ch)
        complete_audio(ch);
    poll_open_voices(cpu, INTF_AUD0 | INTF_AUD1 | INTF_AUD2, false);
    expect("the other units repeat after both aborts",
           audio_events.size() == 3 && playing({1, 2, 3, 0}), 1);

    if (auto *open = io_find(ctx, request + IOA_SIZE))
        audio_close(ctx, open, false);
    expect("closing a live holder drains only its unit",
           playing({1, 0, 3, 0}) && audio_closes == closes + 1, 1);
    complete_audio(2, IOERR_ABORTED);
    poll(cpu, mixer_code, 1024);
    expect("an abort with a valid key stops playback but keeps the allocation",
           playing({1, 0, 0, 0}) && !audio_events.empty() &&
           audio_events.back()[0] == CMD_READ && audio_events.back()[1] == 4 &&
           audio_events.back()[2] == 3 && !(cpu.read16(0xDFF002) & 4), 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, INTF_SETCLR | 4);
    expect("the aborted key restarts beside its peer", playing({1, 0, 3, 0}), 1);
    complete_audio(2, ADIOERR_NOALLOCATION);
    poll(cpu, mixer_code, 1024);
    expect("key loss cancels only the restarted unit",
           playing({1, 0, 0, 0}) && !(cpu.read16(0xDFF01E) & mixer_bits) &&
           ctx->chipset.paula && ctx->chipset.paula->mask == 9, 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_DMACON, DMA_AUDIO);
    for (unsigned ch = 0; ch < ADHARD_CHANNELS; ++ch)
        if (auto *open = io_find(ctx, request + ch * IOA_SIZE))
            audio_close(ctx, open, false);
    expect("closing every open leaves no holder or write",
           !ctx->chipset.paula && playing({}) && audio_closes == closes + 4, 1);
}

static void test_masked_sibling(AROSMoira &cpu)
{
    IOAudio first{}, pair{};
    auto *ctx = cpu.ctx;
    audio_result(ctx, 1, pair, ADCMD_ALLOCATE, 6, 23);
    m68k_write32(ctx, 0x440 + IRQ_IS_CODE, mixer_code);
    exec_irq(cpu, 162, INTB_AUD1, 0x440);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTENA, INTF_SETCLR | INTF_AUD1);
    start_mixer(cpu, first, 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, INTF_AUD0 | INTF_AUD1);
    complete_audio(0);
    poll(cpu, mixer_code, 1024);
    expect("only AUD0 enters while masked AUD2 remains latched",
           start_irq(cpu, 4) && cpu.d1 == INTF_AUD0 &&
           (cpu.read16(0xDFF01E) & mixer_bits) == (INTF_AUD0 | INTF_AUD2), 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, INTF_AUD0);
    audio_events.clear();
    complete_audio(1);
    complete_audio(2);
    poll(cpu, mixer_code, 1024);
    expect("the old masked sibling lets the pair publish AUD1 inside AUD0",
           (cpu.read16(0xDFF01E) & mixer_bits) == (INTF_AUD1 | INTF_AUD2) &&
           playing({17, 23, 23, 0}) && audio_events.size() == 2, 1);
    cpu.write16(CUSTOM_BASE + CUSTOM_INTREQ, mixer_bits);
    expect("AUD0 returns after polling the other allocation", return_irq(cpu, 4, 0), 0);
    cpu.sr = 0;
    m68k_paula_free(ctx);
}

static void test_wait_vblank_owner(AROSMoira &cpu)
{
    static M68KEmuContext *context;
    static Task peer;
    auto *ctx = context = cpu.ctx;
    IOAudio holder{};
    audio_result(ctx, 0, holder, ADCMD_ALLOCATE, 1, 17);
    install_chipset_irq(ctx);
    m68k_write32(ctx, 0x440 + IRQ_IS_CODE, mixer_code);
    exec_irq(cpu, 162, INTB_VERTB, 0x440);
    cpu.write16(0xDFF09A, INTF_SETCLR | INTF_VERTB);
    cpu.write16(0xDFF09C, INTF_SETCLR | INTF_VERTB);
    start_voices(cpu);
    complete_audio(0, IOERR_ABORTED);
    audio_read_hook = [] {
        expect("CMD_READ releases the program lock", !context->gil.owner, 1);
        auto *saved = m68kemu_host_task;
        m68kemu_host_task = &peer;
        m68k_gil_obtain(context);
        m68k_chipset_irq_start(context, 3);
        m68k_gil_release(context);
        m68kemu_host_task = saved;
    };
    m68k_gil_obtain(ctx);
    expect("the waiter cannot enter level 3 after its peer took it",
           m68k_chipset_wait_irq_next(ctx, 0, 0), 0);
    audio_read_hook = nullptr;
    expect("the active VBlank still belongs to the peer",
           ctx->chipset.irq[3].owner == &peer && ctx->chipset.irq[3].pending == INTF_VERTB, 1);
    m68k_chipset_irq_task_drop(ctx, &peer);
    m68k_gil_release(ctx);
    m68k_paula_free(ctx);
    context = nullptr;
}

static void test_audio_vector()
{
    test_program_allocations(test_masked_sibling);
    test_program_allocations(test_wait_vblank_owner);
    test_program_allocations(test_vector_master_off);
    for (auto scenario : {test_four_opens, test_vector_audio, test_vector_stop, test_vector_stopped_free, test_vector_free,
                          test_vector_busy_free, test_vector_loss, test_vector_replace, test_vector_lock})
        test_program_allocations(scenario);
}
