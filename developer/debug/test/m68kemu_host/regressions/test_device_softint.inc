/* Copyright (C) 2026, The AROS Development Team. All rights reserved. */

enum {
    TIMER_IO = 0x2000, TIMER_PORT = 0x3000, TIMER_IS = 0x3100, TIMER_CODE = 0x3200,
    TIMER_DATA = 0x3400, WINDOW_SIGNAL = 1U << 18
};

static unsigned ticks, waits;
static DevReqState *waiting_timer;
static BOOL callback_ok, leave_queued;
static struct M68KEmuContext *overlap;
static DevReqState *delay_state;
static unsigned feeds = 1;      /* completions that the handler submits again */

/* A private DOS wait and the packet of its handler */
static struct
{
    struct M68KEmuContext *ctx;
    struct MsgPort dest;
    struct DosPacket packet;
    struct Message carrier;
    unsigned sends, frees;
} dos_wait;

static APTR AllocDosObject(ULONG type, const void *tags)
{
    assert(type == DOS_STDPKT && !tags);
    dos_wait.packet.dp_Link = &dos_wait.carrier;
    dos_wait.carrier.mn_Node.ln_Name = (char *)&dos_wait.packet;
    return &dos_wait.packet;
}

static void FreeDosObject(ULONG type, APTR object)
{
    assert(type == DOS_STDPKT && object == &dos_wait.packet);
    dos_wait.frees++;
}

static void SendPkt(const struct DosPacket *dp, const struct MsgPort *port, struct MsgPort *reply)
{
    assert(dp == &dos_wait.packet && port == &dos_wait.dest);
    dos_wait.carrier.mn_ReplyPort = reply;
    dos_wait.sends++;
}

static void lost_program_lock(void) { abort(); }

/* The music request comes back until the handler has played enough. Then the
   file or console handler answers. */
static ULONG dos_wait_turn(ULONG mask)
{
    struct M68KTaskState *ts = m68k_ts(dos_wait.ctx);

    assert(mask == SIGF_M68KEMU && ts->file_packet_out && dos_wait.sends == 1 && waits < 16);
    callback_ok = callback_ok && g_gil_held && dos_wait.ctx->packet_held;
    waits++;
    if (!(wake_bits & mask))
    {
        if (ticks < feeds)
            complete_req(waiting_timer, 0);
        else
        {
            dos_wait.packet.dp_Res1 = 4;
            dos_wait.packet.dp_Res2 = 77;
            list_addtail(&dos_wait.carrier.mn_ReplyPort->mp_MsgList, &dos_wait.carrier.mn_Node);
            Signal(ts->task, SIGF_M68KEMU);
        }
    }
    return SetSignal(0, mask) & mask;
}

static void service_peer(void)
{
    struct M68KEmuContext *ctx = overlap;
    struct Task *first = g_cur_task;
    g_cur_task = ctx->tasks[1].task;
    m68k_gil_obtain(ctx);
    BOOL served = m68k_service_softints(ctx, ctx->tasks[1].cur_cpu);
    callback_ok = callback_ok && served &&
        m68k_chipset_irq_active_for(&ctx->chipset, first) &&
        !m68k_chipset_irq_active_for(&ctx->chipset, g_cur_task);
    m68k_gil_release(ctx);
    g_cur_task = first;
}

/* The program sleeps for its own signals. */
static ULONG program_wait(ULONG mask)
{
    if (dos_wait.ctx)
        return dos_wait_turn(mask);
    assert(!g_gil_held && (mask & SIGF_M68KEMU));
    if (delay_state)
    {
        /* The program's timer replies first. The delay ends once all is quiet. */
        if (++waits == 1)
            complete_req(waiting_timer, 0);
        else if (!(mask & wake_bits))
            complete_req(delay_state, 0);
        return SetSignal(0, mask) & mask;
    }
    if (!(mask & WINDOW_SIGNAL) && waits)
        abort();  /* WaitPort must see the queued message on the first wake. */
    if (++waits == 1)
    {
        assert(waiting_timer && waiting_timer->in_flight);
        complete_req(waiting_timer, 0);
        callback_ok = callback_ok && !ticks && wake_bits == SIGF_M68KEMU;
    }
    /* A window event eventually ends the wait, even with no timer wake. */
    if (!(mask & wake_bits) || waits > 4)
        wake_bits |= WINDOW_SIGNAL;
    return SetSignal(0, mask) & mask;
}

/* Model the program at the existing nested CPU boundary. */
static ULONG M68KEmu_Call68k(struct M68KEmuContext *ctx, const void *cpu, ULONG entry,
                             const ULONG regs[15])
{
    struct FakeCpu handler = { .a = { TIMER_PORT, TIMER_IO } };

    ticks++;
    callback_ok = callback_ok && g_gil_held && m68k_chipset_irq_active_for(&ctx->chipset, g_cur_task) &&
        cpu == m68k_ts(ctx)->cur_cpu && m68k_ts(ctx)->cause_depth == 1 &&
        entry == TIMER_CODE && regs[9] == TIMER_DATA && regs[13] == entry &&
        regs[14] == ctx->m68k_sysbase;
    if (overlap)
        callback_ok = callback_ok && m68k_chipset_irq_active_for(&ctx->chipset, ctx->emu_task);
    if (overlap && g_cur_task == ctx->emu_task)
    {
        g_gil_release_hook = service_peer;
        BYTE error = do_io(ctx, 0x4800);
        callback_ok = callback_ok && !error && m68k_chipset_irq_active_for(&ctx->chipset, g_cur_task);
    }
    if (leave_queued)
        return 0;
    callback_ok = callback_ok && thunk_exec_GetMsg(ctx, &handler) == TIMER_IO;
    const unsigned call = ticks;
    if (call <= feeds && callback_ok)
    {
        if (dos_wait.ctx)
            callback_ok = ctx->packet_held && g_gil_held;
        else if (waiting_timer)
        {
            m68k_write32(ctx, TIMER_IO + IO_ACTUAL, 1);
            m68k_write32(ctx, TIMER_IO + IO_LENGTH, 16);
        }
        due_begin = waiting_timer && !dos_wait.ctx;
        dev_BeginIO(ctx, &handler);
        due_begin = FALSE;
        callback_ok = callback_ok && ticks == call && !m68k_service_softints(ctx, &handler);
    }
    return 0;
}

static void soft_timer_wait(struct M68KEmuContext *ctx, const struct M68KIoMap *m)
{
    struct MsgPort *private_port = m->ownport;
    struct timerequest *req = (struct timerequest *)m->native;

    ticks = waits = wake_bits = 0;
    callback_ok = TRUE;
    send_io(ctx, TIMER_IO);
    waiting_timer = req_state(m->native);
    ULONG result = m68k_wait_sigs(ctx, WINDOW_SIGNAL);
    CHECK(result == WINDOW_SIGNAL && waits >= 3 && ticks == 2 && callback_ok &&
          is_freed(private_port) && !m->ownport && !m->queued && !m->pending &&
          !waiting_timer->on_reply_queue && req->tr_time.tv_secs == 1 &&
          req->tr_time.tv_micro == 16 && !m68k_service_softints(ctx, m68k_ts(ctx)->cur_cpu),
          "Wait serves the timer and its due BeginIO on separate rounds with Cause registers");
    waiting_timer = NULL;
}

static void soft_timer_collect(struct M68KEmuContext *ctx, const struct M68KIoMap *m)
{
    struct FakeCpu cpu = { .a = { 0, TIMER_IO } };
    DevReqState *state = req_state(m->native);
    struct MsgPort *port = shadow_lookup(ctx, TIMER_PORT);

    wake_bits = 0;
    send_io(ctx, TIMER_IO);
    m68k_AbortIO(ctx, &cpu);
    BOOL pending = state->on_reply_queue && wake_bits == SIGF_M68KEMU;
    BYTE error = wait_io(ctx, TIMER_IO);
    CHECK(pending && error == IOERR_ABORTED && !state->on_reply_queue &&
          !m68k_service_softints(ctx, &cpu) && ticks == 2 && !state->double_removes,
          "WaitIO collects the aborted soft reply before the pending wake is served");

    g_next_begin_quick = TRUE;
    ctx->mem[TIMER_IO + IO_FLAGS] = IOF_QUICK;
    wake_bits = 0;
    begin_io(ctx, TIMER_IO);
    CHECK(port && port == m->native->io_Message.mn_ReplyPort && !m->queued && !wake_bits &&
          !m68k_service_softints(ctx, &cpu) && ticks == 2,
          "quick BeginIO uses the program twin and leaves no new interrupt");

    ULONG ordinary = make_68k_port(ctx, 0x3800, 19);
    m68k_write32(ctx, TIMER_IO + IO_REPLYPORT, ordinary);
    BYTE result = do_io(ctx, TIMER_IO);
    BOOL changed = m->native->io_Message.mn_ReplyPort == shadow_lookup(ctx, ordinary);
    send_io(ctx, TIMER_IO);
    complete_req(state, 0);
    CHECK(!result && changed && wake_bits == (1UL << 19) && !m68k_service_softints(ctx, &cpu)
          && ticks == 2, "DoIO switches back to PA_SIGNAL and SendIO uses only its bit");
    wait_io(ctx, TIMER_IO);
}

static void soft_timer_retire(struct M68KEmuContext *ctx, const struct M68KIoMap *m)
{
    struct FakeCpu cpu = { .a = { 0, TIMER_IO } };
    DevReqState *state = req_state(m->native);

    m68k_write32(ctx, TIMER_IO + IO_REPLYPORT, TIMER_PORT);
    begin_io(ctx, TIMER_IO);
    struct MsgPort *old = m->native->io_Message.mn_ReplyPort;
    complete_req(state, 0);
    m68k_port_twins_freed(ctx, TIMER_PORT, TIMER_PORT + 34);
    CHECK(old->mp_Flags == PA_IGNORE && !old->mp_SigTask &&
          !m68k_service_softints(ctx, &cpu) && ticks == 2 && old->mp_SigBit == SIGB_M68KEMU,
          "retiring a soft port suppresses its pending interrupt");
    wait_io(ctx, TIMER_IO);
    begin_io(ctx, TIMER_IO);
    complete_req(state, 0);
    struct MsgPort *fresh = shadow_lookup(ctx, TIMER_PORT);
    close_dev(ctx, TIMER_IO);
    CHECK(fresh && fresh != old && !is_freed(fresh) && state->closes == 1 &&
          !state->on_reply_queue && !m68k_service_softints(ctx, &cpu) && ticks == 2,
          "close consumes the reply on the replacement twin without freeing that twin");
    m68k_port_twins_cleanup(ctx);
}

static void soft_wait_port(struct M68KEmuContext *ctx, const struct M68KIoMap *m)
{
    struct FakeCpu cpu = { .a = { TIMER_PORT, TIMER_IO } };
    DevReqState *state = req_state(m->native);
    struct MsgPort *old = shadow_lookup(ctx, TIMER_PORT);
    UWORD shadows = ctx->num_shadows;
    ULONG replacement = make_68k_port(ctx, 0x3900, 0);

    ctx->mem[replacement + 14] = PA_SOFTINT;
    m68k_write32(ctx, TIMER_IO + IO_REPLYPORT, replacement);
    ctx->num_shadows = M68KEMU_MAX_SHADOWS;
    send_io(ctx, TIMER_IO);
    ctx->num_shadows = shadows;
    CHECK(state->in_flight && m->native->io_Message.mn_ReplyPort == old &&
          m->soft_port == TIMER_PORT && !m->soft_called,
          "a failed replacement rearms the previous live soft twin");
    m68k_write32(ctx, TIMER_IO + IO_REPLYPORT, TIMER_PORT);
    waiting_timer = state;
    waits = wake_bits = ticks = 0;
    leave_queued = TRUE;
    IPTR first = thunk_exec_WaitPort(ctx, &cpu);
    waiting_timer = NULL;
    BOOL queued = state->on_reply_queue;
    BOOL repeated = m68k_service_softints(ctx, &cpu);
    IPTR collected = thunk_exec_GetMsg(ctx, &cpu);
    CHECK(first == TIMER_IO && waits == 1 && ticks == 1 && callback_ok &&
          queued && !repeated && collected == TIMER_IO && !state->on_reply_queue,
          "WaitPort sees the uncollected reply after a private wake without another signal");
}

static void soft_overlap(struct M68KEmuContext *ctx, struct FakeCpu *cpu)
{
    const ULONG other_io = 0x4000, other_port = 0x4200;
    struct FakeCpu peer = { .a = { other_port, other_io } };
    struct Task *first = g_cur_task;

    ticks = 0;
    callback_ok = leave_queued = TRUE;
    if (open_dev(ctx, 0x4800, 0, "console.device"))
        abort();
    send_io(ctx, TIMER_IO);
    complete_req(req_state(io_find(ctx, TIMER_IO)->native), 0);
    g_cur_task = ctx->tasks[1].task;
    ctx->tasks[1].cur_cpu = &peer;
    ctx->tasks[1].running = TRUE;
    make_68k_port(ctx, other_port, 0);
    ctx->mem[other_port + 14] = PA_SOFTINT;
    m68k_write32(ctx, other_port + 16, TIMER_IS);
    if (open_dev(ctx, other_io, other_port, "console.device"))
        abort();
    send_io(ctx, other_io);
    complete_req(req_state(io_find(ctx, other_io)->native), 0);
    g_cur_task = first;
    overlap = ctx;
    BOOL served = m68k_service_softints(ctx, cpu);
    overlap = NULL;
    CHECK(served && callback_ok && ticks == 2 &&
          !m68k_chipset_irq_active_for(&ctx->chipset, first),
          "both tasks keep interrupt ownership across a DoIO lock drop until their own return");
    wait_io(ctx, TIMER_IO);
    g_cur_task = ctx->tasks[1].task;
    struct MsgPort *twin = shadow_lookup(ctx, other_port);
    CHECK(thunk_exec_GetMsg(ctx, &peer) == other_io && twin->mp_SigTask == g_cur_task,
          "the peer collected its last reply on a live twin");
    ctx->mem[other_port + 14] = PA_IGNORE;
    m68k_devices_task_end(ctx, g_cur_task, NULL);
    CHECK(!twin->mp_SigTask && twin->mp_Flags == PA_IGNORE,
          "task exit disarms the idle native twin even after the program changes its flags");
    close_dev(ctx, other_io);
    ctx->tasks[1].cur_cpu = NULL;
    g_cur_task = first;
    close_dev(ctx, 0x4800);
    leave_queued = FALSE;
}

static void soft_console(struct M68KEmuContext *ctx, struct FakeCpu *cpu)
{
    if (open_dev(ctx, TIMER_IO, 0, "console.device"))
        abort();
    m68k_write32(ctx, TIMER_IO + IO_REPLYPORT, TIMER_PORT);
    struct M68KIoMap *m = io_find(ctx, TIMER_IO);
    DevReqState *state = req_state(m->native);
    send_io(ctx, TIMER_IO);
    ctx->disable++;
    complete_req(state, 0);
    BOOL deferred = !m68k_service_softints(ctx, cpu) && ticks == 2;
    ctx->disable--;
    CHECK(deferred && m68k_CheckIO(ctx, cpu) == TIMER_IO &&
          m68k_service_softints(ctx, cpu) && ticks == 3 && callback_ok &&
          !state->on_reply_queue, "a console reply survives Disable and CheckIO until Enable");
    send_io(ctx, TIMER_IO);
    complete_req(state, 0);
    leave_queued = TRUE;
    BOOL served = m68k_service_softints(ctx, cpu);
    BOOL again = m68k_service_softints(ctx, cpu);
    CHECK(served && !again && ticks == 4 && callback_ok && state->on_reply_queue,
          "one callback even if the handler leaves the reply for WaitIO");
    leave_queued = FALSE;
    wait_io(ctx, TIMER_IO);

    /* A peer's GetMsg() takes the reply that a wait has yet to collect. */
    struct FakeCpu peer = { .a = { TIMER_PORT } };
    send_io(ctx, TIMER_IO);
    complete_req(state, 0);
    m->waiting = TRUE;
    m->departed = g_cur_task;
    CHECK(thunk_exec_GetMsg(ctx, &peer) == TIMER_IO && m->departed == g_cur_task &&
          m->native->io_Message.mn_Node.ln_Type == NT_FREEMSG,
          "GetMsg leaves the hold on a soft request to its waiter");
    m->waiting = FALSE;
    m->departed = NULL;
    soft_wait_port(ctx, m);
    soft_overlap(ctx, cpu);
    send_io(ctx, TIMER_IO);
    complete_req(state, 0);
    struct MsgPort *port = m->native->io_Message.mn_ReplyPort;
    m68k_ts_drop(ctx);
    CHECK(!port->mp_SigTask && port->mp_Flags == PA_IGNORE && !state->on_reply_queue &&
          !m68k_service_softints(ctx, cpu) && ticks == 2,
          "task exit drains its soft reply and disarms the twin");
    m68k_devices_cleanup(ctx);
}

/* Three replies share the port. Each handler leaves its reply queued. */
static void soft_order(struct M68KEmuContext *ctx, struct FakeCpu *cpu)
{
    struct M68KIoMap *m[3];

    ticks = 0;
    callback_ok = leave_queued = TRUE;
    ctx->tasks[0].soft_next = 0;
    for (unsigned i = 0; i < 3; i++)
    {
        const ULONG addr = 0x5000 + i * 0x100;
        if (open_dev(ctx, addr, TIMER_PORT, "console.device"))
            abort();
        m[i] = io_find(ctx, addr);
        send_io(ctx, addr);
    }
    for (unsigned i = 0; i < 3; i++)
        complete_req(req_state(m[i]->native), 0);
    for (unsigned turn = 0; turn < 3; turn++)
    {
        BOOL ordered = m68k_service_softints(ctx, cpu) && callback_ok && ticks == turn + 1;
        for (unsigned i = 0; i < 3; i++)
            ordered = ordered && m[i]->soft_called == (i <= turn);
        CHECK(ordered, "replies behind a queued one run in the order of their slots");
    }
    CHECK(!m68k_service_softints(ctx, cpu), "each of the queued replies ran one interrupt");
    leave_queued = FALSE;
    for (unsigned i = 0; i < 3; i++)
        wait_io(ctx, m[i]->m68k);
    for (unsigned i = 0; i < 3; i++)
        close_dev(ctx, 0x5000 + i * 0x100);
}

/* The handler of one port leaves its first reply queued. The other port gets
   a new reply after every interrupt. */
static void soft_two_ports(struct M68KEmuContext *ctx, struct FakeCpu *cpu)
{
    const ULONG busy_port = make_68k_port(ctx, 0x5C00, 0);
    struct M68KIoMap *m[3];

    ctx->mem[busy_port + 14] = PA_SOFTINT;
    m68k_write32(ctx, busy_port + 16, TIMER_IS);
    ticks = 0;
    callback_ok = leave_queued = TRUE;
    ctx->tasks[0].soft_next = 0;
    for (unsigned i = 0; i < 3; i++)
    {
        const ULONG addr = 0x5000 + i * 0x100;
        if (open_dev(ctx, addr, i == 2 ? busy_port : TIMER_PORT, "console.device"))
            abort();
        m[i] = io_find(ctx, addr);
        send_io(ctx, addr);
    }
    complete_req(req_state(m[0]->native), 0);
    complete_req(req_state(m[1]->native), 0);
    BOOL first = m68k_service_softints(ctx, cpu) && m[0]->soft_called && !m[1]->soft_called;
    unsigned busy = 0;
    while (busy < 8 && !m[1]->soft_called)
    {
        complete_req(req_state(m[2]->native), 0);
        if (!m68k_service_softints(ctx, cpu))
            break;
        if (m[2]->soft_called)
        {
            busy++;
            wait_io(ctx, m[2]->m68k);
            send_io(ctx, m[2]->m68k);
        }
    }
    CHECK(first && busy < 2 && m[1]->soft_called,
          "a busy port does not hold up a reply behind a notified one");
    leave_queued = FALSE;
    if (req_state(m[2]->native)->in_flight)
        complete_req(req_state(m[2]->native), 0);
    for (unsigned i = 0; i < 3; i++)
    {
        wait_io(ctx, m[i]->m68k);
        close_dev(ctx, m[i]->m68k);
    }
}

static void soft_audio_copy(struct M68KEmuContext *ctx, struct FakeCpu *cpu)
{
    const ULONG original = 0x2400;

    g_next_open_null_unit = TRUE;
    if (open_dev(ctx, original, 0, "audio.device"))
        abort();
    memcpy(ctx->mem + TIMER_IO, ctx->mem + original, IOA_SIZE);
    m68k_write32(ctx, TIMER_IO + IO_REPLYPORT, TIMER_PORT);
    m68k_write16(ctx, TIMER_IO + IO_COMMAND, CMD_WRITE);
    ticks = wake_bits = 0;
    callback_ok = TRUE;
    send_io(ctx, TIMER_IO);
    struct M68KIoMap *copy = io_find(ctx, TIMER_IO);
    CHECK(copy && copy->audio_owner == io_find(ctx, original) && copy->soft_port == TIMER_PORT &&
          copy->pending && copy->queued && copy->submitter == g_cur_task,
          "a copied audio request uses its own soft port");
    if (copy)
    {
        DevReqState *state = req_state(copy->native);

        complete_req(state, 0);
        CHECK(wake_bits == SIGF_M68KEMU && m68k_service_softints(ctx, cpu) &&
              ticks == 1 && callback_ok && state->in_flight && !state->on_reply_queue &&
              copy->queued && copy->pending && !copy->soft_called,
              "GetMsg returns the copy and BeginIO resubmits the same native request");
        if (state->in_flight)
            complete_req(state, 0);
        CHECK(m68k_service_softints(ctx, cpu) && ticks == 2 && callback_ok &&
              !copy->queued && !copy->pending && !state->on_reply_queue &&
              copy->native->io_Message.mn_Node.ln_Type == NT_FREEMSG,
              "the second audio completion gets its own interrupt and collection");
    }
    close_dev(ctx, original);
}

/* Music goes on while the task waits for a DOS handler. The wait and the
   handler keep the program lock. */
static void soft_dos_wait(struct M68KEmuContext *ctx, struct FakeCpu *cpu)
{
    const unsigned earlier = ticks;
    const ULONG original = 0x2400;
    struct M68KTaskState *ts = m68k_ts(ctx);
    struct timerequest timer = {0};
    struct M68KPacketResult result;

    g_next_open_null_unit = TRUE;
    if (open_dev(ctx, original, 0, "audio.device"))
        abort();
    memcpy(ctx->mem + TIMER_IO, ctx->mem + original, IOA_SIZE);
    m68k_write32(ctx, TIMER_IO + IO_REPLYPORT, TIMER_PORT);
    m68k_write16(ctx, TIMER_IO + IO_COMMAND, CMD_WRITE);
    ticks = waits = wake_bits = 0;
    callback_ok = TRUE;
    send_io(ctx, TIMER_IO);
    CHECK(m68k_soft_reply_expected(ctx), "a write on a soft port has its interrupt to run");
    waiting_timer = req_state(io_find(ctx, TIMER_IO)->native);
    ts->delay_req = &timer;
    feeds = 3;
    dos_wait.ctx = ctx;
    dos_wait.dest.mp_Node.ln_Type = NT_MSGPORT;
    ctx->gil.depth = 1;
    g_gil_release_hook = lost_program_lock;
    enum M68KPacketStatus status = m68k_file_packet(ctx, &dos_wait.dest, ACTION_READ, 1, 2, 4, &result);
    g_gil_release_hook = NULL;
    CHECK(status == M68K_PKT_REPLIED && result.res1 == 4 && result.res2 == 77 &&
          !result.protocol_error && dos_wait.sends == 1 && dos_wait.frees == 1,
          "the private DOS wait returns the answer of its handler");
    CHECK(ticks == 3 && callback_ok && waiting_timer->in_flight && waits < 16,
          "audio replies are served and written again during the private DOS wait");
    CHECK(ctx->gil.depth == 1 && g_gil_held && !ctx->packet_held && !ts->file_packet_out,
          "the program lock stays with the waiting task");
    ctx->gil.depth = 0;
    memset(&dos_wait, 0, sizeof(dos_wait));
    feeds = 1;
    complete_req(waiting_timer, 0);
    CHECK(m68k_service_softints(ctx, cpu) && ticks == 4 && callback_ok,
          "the outer loop serves the reply that comes after the wait");
    waiting_timer = NULL;
    ticks = earlier;
    ts->delay_req = NULL;
    FreeMem(ts->file_reply, sizeof(*ts->file_reply));
    ts->file_reply = NULL;
    close_dev(ctx, original);
}

/* The last soft submitter ends, then the program makes the port ordinary. */
static void soft_audio_exit(struct M68KEmuContext *ctx)
{
    const ULONG original = 0x5400;
    struct Task *first = g_cur_task;
    ULONG port = make_68k_port(ctx, 0x5600, 0);

    ctx->mem[port + 14] = PA_SOFTINT;
    m68k_write32(ctx, port + 16, TIMER_IS);
    g_next_open_null_unit = TRUE;
    if (open_dev(ctx, original, port, "audio.device"))
        abort();
    struct M68KIoMap *m = io_find(ctx, original);
    struct MsgPort *twin = shadow_lookup(ctx, port);
    m68k_write16(ctx, original + IO_COMMAND, CMD_WRITE);
    g_cur_task = ctx->tasks[1].task;
    send_io(ctx, original);
    complete_req(req_state(m->native), 0);
    wait_io(ctx, original);
    m68k_devices_task_end(ctx, g_cur_task, NULL);
    g_cur_task = first;
    CHECK(!m->soft_port && !twin->mp_SigTask, "the exit disarms the port of an audio original");
    ctx->mem[port + 14] = PA_SIGNAL;
    ctx->mem[port + 15] = 19;
    wake_bits = 0;
    send_io(ctx, original);
    complete_req(req_state(m->native), 0);
    CHECK(twin->mp_SigTask == first && wake_bits == (1UL << 19) && !wait_io(ctx, original),
          "an audio original signals the program's bit once the port is ordinary again");
    close_dev(ctx, original);
}

/* Neither a refused command nor a copied request reaches SendIO() on the
   request that the open bound to its port. */
static void soft_other_requests(struct M68KEmuContext *ctx, struct FakeCpu *cpu)
{
    const ULONG copied = 0x4c00;
    struct FakeCpu handler = { .a = { TIMER_PORT, TIMER_IO } };

    ticks = 0;
    callback_ok = leave_queued = TRUE;
    if (open_dev(ctx, TIMER_IO, TIMER_PORT, "keyboard.device"))
        abort();
    struct M68KIoMap *m = io_find(ctx, TIMER_IO);
    int sends = g_nreqs;
    m68k_write16(ctx, TIMER_IO + IO_COMMAND, KBD_ADDRESETHANDLER);
    send_io(ctx, TIMER_IO);
    CHECK(m->refused && m->soft_port == TIMER_PORT && m->submitter == g_cur_task &&
          m68k_service_softints(ctx, cpu) && ticks == 1 && callback_ok &&
          !m68k_service_softints(ctx, cpu),
          "a refused command runs the interrupt of its own submission once");
    CHECK(thunk_exec_GetMsg(ctx, &handler) == TIMER_IO &&
          (BYTE)ctx->mem[TIMER_IO + IO_ERROR] == IOERR_NOCMD && g_nreqs == sends,
          "the handler's queue holds the refused request");

    /* The fixture gives every device one base. A copy is told apart by it. */
    m->open_device = 0x480;
    m68k_write32(ctx, TIMER_IO + IO_DEVICE, m->open_device);

    memcpy(ctx->mem + copied, ctx->mem + TIMER_IO, 48);
    m68k_write16(ctx, copied + IO_COMMAND, CMD_READ);
    m68k_write32(ctx, copied + IO_REPLYPORT, TIMER_PORT);
    send_io(ctx, copied);
    struct M68KIoMap *copy = io_find(ctx, copied);
    CHECK(copy && copy->copy_owner == m && copy->soft_port == TIMER_PORT &&
          copy->queued && copy->submitter == g_cur_task,
          "a copied request follows the soft port it names");
    if (copy)
    {
        complete_req(req_state(copy->native), 0);
        CHECK(m68k_service_softints(ctx, cpu) && ticks == 2 && callback_ok &&
              thunk_exec_GetMsg(ctx, &handler) == copied && !m68k_service_softints(ctx, cpu),
              "the copy has its own interrupt and collection");
        send_io(ctx, copied);
        complete_req(req_state(copy->native), 0);
        struct MsgPort *port = shadow_lookup(ctx, TIMER_PORT);
        m68k_port_twins_freed(ctx, TIMER_PORT, TIMER_PORT + 34);
        CHECK(!port->mp_SigTask && !m68k_service_softints(ctx, cpu) && ticks == 2,
              "a port deleted before the poll runs no interrupt for the copy");
        wait_io(ctx, copied);
    }
    leave_queued = FALSE;
    close_dev(ctx, TIMER_IO);
    m68k_port_twins_cleanup(ctx);
}

/* A program can also sleep in Delay() or WaitTOF() while its timer runs. */
static void soft_delay(struct M68KEmuContext *ctx, struct FakeCpu *cpu, BOOL tof)
{
    struct M68KTaskState *ts = m68k_ts(ctx);
    struct MsgPort port = { .mp_Flags = PA_SIGNAL, .mp_SigBit = SIGB_M68KEMU,
                            .mp_SigTask = g_cur_task };
    struct timerequest delay = { .tr_node.io_Device = &g_dev_timer };

    NEWLIST(&port.mp_MsgList);
    delay.tr_node.io_Message.mn_ReplyPort = &port;
    memset(ctx->mem + TIMER_IO, 0, 48);
    cpu->a[0] = 0x1000;
    cpu->a[1] = TIMER_IO;
    memcpy(ctx->mem + cpu->a[0], "timer.device", sizeof("timer.device"));
    if (m68k_OpenDevice(ctx, cpu))
        abort();
    m68k_write16(ctx, TIMER_IO + IO_COMMAND, TR_ADDREQUEST);
    m68k_write32(ctx, TIMER_IO + IO_REPLYPORT, TIMER_PORT);
    ticks = waits = wake_bits = native_tofs = 0;
    g_delay_calls = 0;
    callback_ok = TRUE;
    leave_queued = FALSE;
    send_io(ctx, TIMER_IO);
    waiting_timer = req_state(io_find(ctx, TIMER_IO)->native);
    ts->cia_req = ts->delay_req = &delay;
    /* Registers the request with the device double. */
    SendIO(&delay.tr_node);
    delay_state = req_state(&delay.tr_node);
    delay_state->in_flight = FALSE;
    delay.tr_node.io_Message.mn_Node.ln_Type = 0;

    if (tof)
    {
        no_bridge_timer = TRUE;
        thunk_gfx_WaitTOF_m(ctx, cpu);
        no_bridge_timer = FALSE;
        CHECK(native_tofs == 1 && !g_delay_calls && !waits && !ticks,
              "WaitTOF stays native when the timer of the bridge cannot be opened");
        native_tofs = 0;
        thunk_gfx_WaitTOF_m(ctx, cpu);
    }
    else
        m68k_delay_ticks(ctx, 5);
    CHECK(ticks == 2 && callback_ok && !g_delay_calls && !native_tofs,
          tof ? "WaitTOF runs the interrupts of replies that arrive meanwhile"
              : "Delay runs the interrupts of replies that arrive meanwhile");
    if (waiting_timer->in_flight)
        complete_req(waiting_timer, 0);
    while (m68k_service_softints(ctx, cpu))
        ;

    /* The interrupt of a reply that stays on the port has already run. */
    leave_queued = TRUE;
    send_io(ctx, TIMER_IO);
    complete_req(waiting_timer, 0);
    BOOL left = m68k_service_softints(ctx, cpu) && waiting_timer->on_reply_queue;
    waits = native_tofs = 0;
    g_delay_calls = 0;
    if (tof)
        thunk_gfx_WaitTOF_m(ctx, cpu);
    else
        m68k_delay_ticks(ctx, 5);
    CHECK(left && !waits && (tof ? native_tofs : (unsigned)g_delay_calls) == 1,
          tof ? "WaitTOF stays native once the interrupt has run"
              : "Delay stays native once the interrupt has run");
    leave_queued = FALSE;
    wait_io(ctx, TIMER_IO);
    waiting_timer = delay_state = NULL;
    ts->cia_req = ts->delay_req = NULL;
    close_dev(ctx, TIMER_IO);
    m68k_port_twins_cleanup(ctx);
}

static void test_device_softint(void)
{
    struct M68KEmuContext ctx;
    struct Process owner, peer;
    struct FakeCpu cpu = { .a = { 0x1000, TIMER_IO }, .d = { UNIT_WAITECLOCK } };

    setup_ctx(&ctx, &owner, &peer);
    g_cur_task = ctx.emu_task = &owner.pr_Task;
    g_gil_held = ctx.running = record_signals = TRUE;
    ctx.m68k_sysbase = 0x4000;
    ctx.tasks[0].cur_cpu = &cpu;
    memcpy(ctx.mem + cpu.a[0], "timer.device", sizeof("timer.device"));
    if (m68k_OpenDevice(&ctx, &cpu))
        abort();
    struct M68KIoMap *m = io_find(&ctx, TIMER_IO);
    make_68k_port(&ctx, TIMER_PORT, 0);
    ctx.mem[TIMER_PORT + 14] = PA_SOFTINT;
    m68k_write32(&ctx, TIMER_PORT + 16, TIMER_IS);
    m68k_write32(&ctx, TIMER_IS + 14, TIMER_DATA);
    m68k_write32(&ctx, TIMER_IS + 18, TIMER_CODE);
    m68k_write16(&ctx, TIMER_IO + IO_COMMAND, TR_ADDREQUEST);
    m68k_write32(&ctx, TIMER_IO + IO_REPLYPORT, TIMER_PORT);
    soft_timer_wait(&ctx, m);
    soft_timer_collect(&ctx, m);
    soft_timer_retire(&ctx, m);
    soft_delay(&ctx, &cpu, FALSE);
    soft_delay(&ctx, &cpu, TRUE);
    soft_other_requests(&ctx, &cpu);
    soft_order(&ctx, &cpu);
    soft_two_ports(&ctx, &cpu);
    soft_audio_copy(&ctx, &cpu);
    soft_dos_wait(&ctx, &cpu);
    soft_audio_exit(&ctx);
    soft_console(&ctx, &cpu);
    g_cur_task = NULL;
    record_signals = FALSE;
    free_remaining_allocs();
}
