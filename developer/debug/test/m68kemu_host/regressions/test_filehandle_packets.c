/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.
    Author: Michele Dipace (@kaffeine1)

    Recording DOS and Exec for the 68k FileHandle packet path.
*/
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t UBYTE;
typedef uint16_t UWORD;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uintptr_t IPTR;
typedef intptr_t SIPTR;
typedef uintptr_t BPTR;
typedef int BOOL;
typedef void *APTR;
typedef char *STRPTR;
typedef const char *CONST_STRPTR;

#include "constants.inc"
#include "file-record.inc"
#include "heap-pin.inc"

enum {
    FALSE = 0, TRUE = 1,
    NT_MESSAGE = 5, NT_REPLYMSG = 7,
    PA_SOFTINT = 1, PA_IGNORE = 2, PF_ACTION = 3,
    NOTIFY_CLASS = 1, NOTIFY_CODE = 2
};

#define BNULL ((BPTR)0)
#define MKBADDR(ptr) ((BPTR)(ptr))
#define BADDR(bptr) ((void *)(bptr))
#define THUNK_D(n) (((struct Registers *)cpu)->d[n])
#define THUNK_A(n) (((struct Registers *)cpu)->a[n])
#define THUNK_PTR(n) m68k_to_host_or_shadow(ctx, THUNK_A(n))
#define THUNK_DPTR(n) m68k_to_host_or_shadow(ctx, THUNK_D(n))
#define bug(...) do { } while (0)

struct Registers { ULONG a[8], d[8]; };
struct Task { SIPTR ioerr; ULONG pending; struct { UBYTE ln_Type; char *ln_Name; } tc_Node; };
struct TagItem { ULONG ti_Tag; IPTR ti_Data; };
struct MsgPort;
struct Message {
    struct { char *ln_Name; } mn_Node;
    struct MsgPort *mn_ReplyPort;
    UWORD mn_Length;
};
struct List { struct Message *lh_Head, *following; BOOL initialized; };
struct MsgPort {
    struct { UBYTE ln_Type; } mp_Node;
    struct Task *mp_SigTask;
    UBYTE mp_Flags, mp_SigBit;
    struct List mp_MsgList;
};
#include "packet-types.inc"
struct Process {
    struct Task pr_Task;
    struct MsgPort pr_MsgPort;
    APTR pr_PktWait;
    BPTR pr_CIS, pr_COS;
};
struct IntuiMessage { struct Message ExecMessage; };
struct NotifyMessage { struct Message msg; ULONG nm_Class, nm_Code; };
struct WBStartup { struct Message msg; };
struct WBArg { LONG stub; };
struct M68KStructLayout { UWORD shadow_type; ULONG m68k_size; };
struct FileHandle { struct MsgPort *fh_Type; SIPTR fh_Arg1; };

#include "irq-levels.inc"
struct M68KChipset {
    struct M68KSoftOwner *soft_owners;
    UBYTE irq_active;
    struct { struct Task *owner; } irq[M68KEMU_IRQ_LEVELS + 1];
};

struct M68KEmuContext {
    BOOL packet_timer_said;
    struct Task *emu_task;
    struct { struct Task *owner; ULONG depth; } gil;
    BOOL running;
    struct M68KChipset chipset;
    struct M68KChipsetWaiter *chipset_waiters;
    UBYTE *mem;
    ULONG mem_size, stack_bottom, stack_top;
    ULONG pc_ring[512];
    ULONG pc_ring_pos;
    LONG disable;
    BOOL trace_calls, low_guard, packet_held, fh_refused_said, lock_read_refused_said, faulted;
    BPTR *handles;
    ULONG num_handles;
    UBYTE handle_lock[M68KEMU_MAX_HANDLES];
    ULONG handle_releases[M68KEMU_MAX_HANDLES];
    UWORD handle_owned[M68KEMU_MAX_HANDLES];
    UBYTE handle_lent[M68KEMU_MAX_HANDLES];
    struct M68KFileHandle *files;
    struct M68KFileHandle *files_closed;
    ULONG file_token;
    UWORD num_shadows;
    struct { ULONG m68k_addr; void *native_ptr; UWORD type; } shadow_map[8];
    struct MsgPort *owned_ports[1];
    UWORD num_owned_ports;
    struct Message *wb_startup;
    ULONG m68k_proc;
    char program_name[32];
};

static unsigned checks, failures, opens, closes, reads, writes, seeks, resizes;
static unsigned releases, obtains, freed;
static unsigned timer_logs, protocol_logs, bad_port_logs;
static unsigned foreign_port_logs;
static unsigned sendpkt_logs, signals, live_allocations, native_sends, pins;
static unsigned process_port_sendpkt_logs;
static LONG position, file_size;
static unsigned gil_nested;         /* holds beyond the first */
static BOOL gil = TRUE, interactive = TRUE, fail_close, fail_heap, probe_close, console_ended;
static BPTR active_native, last_file;
static UBYTE contents[48];
static struct Process main_proc, peer_proc;
#define caller main_proc.pr_Task
#define peer peer_proc.pr_Task
#define main_proc_port main_proc.pr_MsgPort
#define peer_proc_port peer_proc.pr_MsgPort
static struct Task handler;
static struct Task *running = &caller;
static const BPTR legacy_out = UINT64_C(0x103009010);
/* The native files and the handler ports in their fh_Type */
static struct MsgPort console_port, second_port, old_console, boot_fs;
/* The handler's Process is outside the program. */
static struct MsgPort handler_proc_port = { .mp_SigTask = &handler };
/* ports that signal no task: none to signal, a soft interrupt, ignored */
static struct MsgPort untasked_port;
static struct MsgPort softint_port = { .mp_SigTask = &handler, .mp_Flags = PA_SOFTINT };
static struct MsgPort ignore_port = { .mp_SigTask = &handler, .mp_Flags = PA_IGNORE };
/* the native twin of a port in program memory that served a device */
static struct MsgPort twin_port = { .mp_SigTask = &caller };
static struct FileHandle opened_fh = { &console_port, -27 }, second_fh = { &second_port, 0 };
#define opened ((BPTR)&opened_fh)
#define second ((BPTR)&second_fh)
static const BPTR legacy = UINT64_C(0x103008010);

#define CHECK(expr) do {                                                          \
    checks++;                                                                     \
    if (!(expr)) {                                                                \
        fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                         \
        failures++;                                                               \
    }                                                                             \
} while (0)

static void m68k_low_write_trap(struct M68KEmuContext *ctx, ULONG addr, const char *who)
{
    abort();
}
static void m68k_log(struct M68KEmuContext *ctx, const char *fmt, ...)
{
    (void)ctx;
    if (strstr(fmt, "outside the program"))
        foreign_port_logs++;
    if (strstr(fmt, ": no timer"))
        timer_logs++;
    if (strstr(fmt, ": unexpected message"))
        protocol_logs++;
    if (strstr(fmt, "BAD handler port"))
    {
        bad_port_logs++;
        running->ioerr = 104;
    }
    if (strstr(fmt, "SendPkt"))
        sendpkt_logs++;
    if (strstr(fmt, "pr_MsgPort is not served as a SendPkt port"))
        process_port_sendpkt_logs++;
}
#include "accessors.inc"

static void *AllocVec(size_t size, ULONG flags)
{
    void *p = flags & MEMF_CLEAR ? calloc(1, size) : malloc(size);

    if (p)
        live_allocations++;
    return p;
}
static void FreeVec(void *p)
{
    if (p)
        live_allocations--;
    free(p);
}

static ULONG heap_next = 0x1000, reusable_addr, reusable_size;
static ULONG M68KEmu_HeapAlloc(struct M68KEmuContext *ctx, ULONG size, ULONG flags)
{
    ULONG addr = heap_next;
    if (fail_heap)
        return 0;
    if (size == reusable_size)
    {
        addr = reusable_addr;
        reusable_size = 0;
    }
    else
        heap_next += (size + 7) & ~7u;
    assert(m68k_in_mem(ctx, addr, size));
    if (flags & MEMF_CLEAR)
        memset(ctx->mem + addr, 0, size);
    return addr;
}
static void M68KEmu_HeapFree(struct M68KEmuContext *ctx, ULONG addr, ULONG size)
{
    assert(m68k_in_mem(ctx, addr, size));
    memset(ctx->mem + addr, 0xcd, size);
    reusable_addr = addr;
    reusable_size = size;
    freed++;
}

static void *shadow_lookup(struct M68KEmuContext *ctx, ULONG addr)
{
    for (UWORD i = 0; i < ctx->num_shadows; i++)
        if (ctx->shadow_map[i].m68k_addr == addr)
            return ctx->shadow_map[i].native_ptr;
    return NULL;
}
static const struct M68KStructLayout *shadow_find_layout(const char *name)
{
    static const struct M68KStructLayout port = {193, 34};
    return !strcmp(name, "MsgPort") ? &port : NULL;
}

static SIPTR IoErr(void) { return running->ioerr; }
static SIPTR SetIoErr(SIPTR err)
{
    SIPTR old = IoErr();
    running->ioerr = err;
    return old;
}

static BPTR Open(const char *name, LONG access)
{
    if (!strcmp(name, "second") && access == 1006 && gil)
        return second;
    assert(!strcmp(name, "file") && access == 1006 && gil);
    assert(active_native == BNULL);
    console_ended = FALSE;
    opens++;
    active_native = opened;
    return opened;
}
static BOOL Close(BPTR file)
{
    assert(gil);
    closes++;
    last_file = file;
    if (file == opened)
    {
        assert(active_native == file);
        active_native = BNULL;
        console_ended = TRUE;   /* the handler behind it ends with the file */
    }
    SetIoErr(fail_close ? ERROR_SEEK_ERROR : 0);
    return !fail_close;
}
static LONG IsInteractive(BPTR file)
{
    return interactive && (file == opened || file == main_proc.pr_CIS || file == main_proc.pr_COS)
        ? DOSTRUE : DOSFALSE;
}
static BPTR Input(void) { return main_proc.pr_CIS ? main_proc.pr_CIS : legacy; }
static BPTR Output(void) { return main_proc.pr_COS ? main_proc.pr_COS : legacy_out; }

static struct M68KEmuContext *current_ctx;
static ULONG current_handle;
static IPTR thunk_dos_Close(struct M68KEmuContext *ctx, void *cpu);
#ifdef TEST_SENDPKT
static BOOL probe_sendpkt;
static void sendpkt_in_flight(void);
#endif

enum { IOERR_SEED = 321 };
static struct WaitControl {
    BPTR file;
    LONG timeout, result, error;    /* Read() has its length in timeout */
    unsigned calls;
} *control;

static struct M68KHeapPin *pinned;

static LONG WaitForChar(BPTR file, LONG timeout)
{
    assert(control);
    control->calls++;
    CHECK(file == control->file && timeout == control->timeout);
    if (control->error != IOERR_SEED)
        SetIoErr(control->error);
    return control->result;
}

static LONG Read(BPTR file, void *buffer, LONG len)
{
    LONG available = file_size > position ? file_size - position : 0;
    last_file = file;
    reads++;
    CHECK(!pinned);
    if (control)
        return WaitForChar(file, len);
    assert(file && (file == active_native || file == legacy));
    if (probe_close)
    {
        struct Registers cpu = { .d = {0, current_handle} };
        assert(!gil);
        unsigned before = closes;

        running = &peer;
        gil = TRUE;
        CHECK(thunk_dos_Close(current_ctx, &cpu) == DOSFALSE);
        CHECK(IoErr() == ERROR_OBJECT_IN_USE);
        CHECK(closes == before && active_native == file);
        gil = FALSE;
        running = &caller;
        CHECK(IoErr() == 0);
    }
#ifdef TEST_SENDPKT
    if (probe_sendpkt)
        sendpkt_in_flight();
#endif
    if (len > available)
        len = available;
    memcpy(buffer, contents + position, len);
    position += len;
    SetIoErr(0);
    return len;
}
static struct Task *break_task;     /* the console sends CTRL-C to its last writer */
static LONG Write(BPTR file, const void *buffer, LONG len)
{
    last_file = file;
    break_task = running;
    writes++;
    assert(file == active_native || file == legacy);
    assert(len >= 0 && position + len <= (LONG)sizeof(contents));
    memcpy(contents + position, buffer, len);
    position += len;
    if (position > file_size)
        file_size = position;
    SetIoErr(0);
    return len;
}
static LONG Seek(BPTR file, LONG offset, LONG mode)
{
    LONG old = position;
    LONG next = mode == -1 ? offset : position + offset;
    last_file = file;
    seeks++;
    assert(file == active_native || file == legacy);
    if (next < 0 || next > file_size)
    {
        SetIoErr(ERROR_SEEK_ERROR);
        return -1;
    }
    SetIoErr(0);
    position = next;
    return old;
}
static LONG SetFileSize(BPTR file, LONG size, LONG mode)
{
    last_file = file;
    resizes++;
    assert(file == active_native && mode == -1 && size >= 0);
    file_size = size;
    SetIoErr(0);
    return size;
}

static void m68k_gil_release(struct M68KEmuContext *ctx)
{
    assert(gil);
    releases++;
    if (gil_nested)
        gil_nested--;
    else
        gil = FALSE;
}
static void m68k_gil_obtain(struct M68KEmuContext *ctx)
{
    obtains++;
    if (gil)
        gil_nested++;
    gil = TRUE;
}
static void m68k_wait_sigs(struct M68KEmuContext *ctx, ULONG mask)
{
    fprintf(stderr, "reply queue empty (signal mask %u)\n", mask);
    exit(2);
}
static void m68k_wait_native_port(struct M68KEmuContext *ctx, const struct MsgPort *port)
{
    m68k_wait_sigs(ctx, 1U << port->mp_SigBit);
}
static unsigned window_updates;
static void m68k_window_flags_in(struct M68KEmuContext *ctx) { window_updates++; }
static ULONG m68k_ioreq_of(struct M68KEmuContext *ctx, struct Message *msg) { return 0; }
static ULONG m68k_ioreq_getmsg(struct M68KEmuContext *ctx, struct Message *msg) { return 0; }
static ULONG m68k_wbstartup_in(struct M68KEmuContext *ctx, struct Message *msg) { return 0; }
static ULONG imsg_to_m68k(struct M68KEmuContext *ctx, struct IntuiMessage *msg) { return 0; }
static ULONG notifymsg_to_m68k(struct M68KEmuContext *ctx, struct NotifyMessage *msg) { return 0; }
static BOOL deliver_wbstartup(struct M68KEmuContext *ctx, struct MsgPort *port, ULONG msg)
{
    return FALSE;
}
static struct Task *FindTask(void *name) { return running; }
/* dos.library returns and clears every signal in the mask */
static ULONG CheckSignal(ULONG mask)
{
    ULONG old = running->pending & mask;

    running->pending &= ~mask;
    return old;
}
static BOOL IsListEmpty(struct List *list) { return !list->lh_Head; }
static void Signal(struct Task *task, ULONG mask)
{
    assert(task == &caller && mask);
    if (mask == SIGF_M68KEMU)
        task->pending |= mask;
    signals++;
}

enum PacketCase {
    IMMEDIATE, PERIODS, DELAYED, FOREIGN, FOREIGN_WAKE, OLD_REPLY, STALE_WAKE,
    REMOVED, FAULT, NO_TIMER, NO_PACKET, NO_PORT, BAD_MEMORY, BAD_TYPE, NULL_DEST, STOPPED,
    TYPED_IN_SERVER, SOFT_REPLIES
};
/* What a second task of the program does in DOS once it has the lock */
enum PeerCall {
    PEER_IDLE, PEER_WRITES_AND_ENDS, PEER_CLOSES, PEER_WAITS, PEER_READS, PEER_READS_SAME
};
struct PacketScript {
    enum PacketCase scenario;
    struct M68KEmuContext *ctx;
    struct DosPacket packet;
    struct Message carrier, foreign;
    struct MsgPort *reply;
    unsigned allocations, ports, sends, collected, frees;
    unsigned waits, sleeps, periods, irqs, timers, soft_calls;
    BOOL soft_due;
    BOOL removed, armed, marked_at_reply;
    BPTR native;
    ULONG handle;
    LONG timeout;
    SIPTR result, error;
    enum PeerCall peer_call;
    BOOL peer_done, peer_ended;

    LONG action;                /* what the handler must see */
    SIPTR args[3];
    const char *data;           /* bytes a read returns */
    BOOL pin;
    const BOOL *packet_out;
};
static struct PacketScript *script;
static void handle_packet(struct DosPacket *dp, struct MsgPort *port, struct MsgPort *reply);

static void PutMsg(struct MsgPort *port, struct Message *msg)
{
    if (script && port == script->reply)
    {
        assert(!port->mp_MsgList.following);
        if (port->mp_MsgList.lh_Head)
            port->mp_MsgList.following = msg;
        else
            port->mp_MsgList.lh_Head = msg;
        port->mp_SigTask->pending |= 1UL << port->mp_SigBit;
        return;
    }
    assert(gil && !port->mp_MsgList.lh_Head);
    port->mp_MsgList.lh_Head = msg;
}
static void m68k_port_twin_pin(struct M68KEmuContext *ctx, struct MsgPort *port)
{
    assert(port);
    pins++;
}
static void SendPkt(struct DosPacket *dp, struct MsgPort *port, struct MsgPort *reply)
{
    native_sends++;
    dp->dp_Port = reply;
    dp->dp_Link->mn_ReplyPort = reply;
    PutMsg(port, dp->dp_Link);
    if (script)
        handle_packet(dp, port, reply);
}
static struct Message *WaitPort(struct MsgPort *port)
{
    assert(port->mp_MsgList.lh_Head);
    return port->mp_MsgList.lh_Head;
}
static struct Message *GetMsg(struct MsgPort *port)
{
    struct Message *msg = port->mp_MsgList.lh_Head;
    if (script && port != &handler_proc_port)
    {
        assert(port == script->reply);
        if (msg == &script->carrier)
        {
            script->marked_at_reply = *script->packet_out;
            script->collected++;
        }
    }
    port->mp_MsgList.lh_Head = port->mp_MsgList.following;
    port->mp_MsgList.following = NULL;
    return msg;
}

/* Only DOS tags are sent through this fixture. These other tag IDs are
   exempt from address inference in the common converter. */
enum {
    WA_IDCMP = 100, WA_Flags, SA_DisplayID, SA_Overscan, BIDTAG_SourceID,
    BIDTAG_MonitorID, BIDTAG_DIPFMustHave, BIDTAG_DIPFMustNotHave,
    ASLSM_InitialDisplayID, ASLSM_PropertyFlags, ASLSM_PropertyMask
};
static IPTR M68KEmu_GuestValue(struct M68KEmuContext *ctx, ULONG v, IPTR native)
{
    return native;
}

static struct TagItem *FindTagItem(ULONG wanted, struct TagItem *tags)
{
    while (tags)
    {
        if (tags->ti_Tag == TAG_DONE)
            return NULL;
        if (tags->ti_Tag == wanted)
            return tags;
        if (tags->ti_Tag == TAG_MORE)
            tags = (struct TagItem *)tags->ti_Data;
        else
            tags++;
    }
    return NULL;
}

static IPTR tag_value(ULONG wanted, struct TagItem *tags)
{
    struct TagItem *item = FindTagItem(wanted, tags);

    return item ? item->ti_Data : 0;
}

static BPTR shell_output;
static IPTR shell_input, shell_script, shell_scalar, shell_console;
static const ULONG scalar_tag = TAG_USER + 900;
static LONG SystemTagList(CONST_STRPTR cmd, struct TagItem *tags)
{
    assert(!strcmp(cmd, "file"));
    shell_output = tag_value(SYS_Output, tags);
    shell_input = tag_value(SYS_Input, tags);
    shell_script = tag_value(SYS_ScriptInput, tags);
    shell_scalar = tag_value(scalar_tag, tags);
    shell_console = tag_value(NP_ConsoleTask, tags);
    *(LONG *)FindTagItem(SYS_CliNumPtr, tags)->ti_Data = 21;
    return 17;
}

/* No process of the program uses a lock here: a slot ends with the
   program's last hold (m68k_lock_in_use() is in m68kemu_tasks.c) */
static BOOL m68k_lock_in_use(struct M68KEmuContext *ctx, BPTR b, BOOL taken)
{
    (void)ctx;
    (void)b;
    (void)taken;
    return FALSE;
}

/* Two processes of the program, each with its own task state */
struct IORequest { UWORD io_Command; };
struct timerequest {
    struct IORequest tr_node;
    struct { ULONG tv_secs, tv_micro; } tr_time;
};
struct M68KTaskState {
    struct Task *task;
    BOOL running, process, exec_task;
    UWORD nest_depth, cause_depth;
    ULONG handler_port[2];
    struct MsgPort *handler_native[2];
    void *cur_cpu;
    struct timerequest *cia_req, *delay_req;
    struct MsgPort *file_reply, *cia_port;
    BOOL file_packet_out;
};
static struct M68KTaskState main_state = { .task = &caller, .running = TRUE, .process = TRUE };
static struct M68KTaskState other_state = { .task = &peer, .running = TRUE, .process = TRUE };
static struct M68KTaskState *current_state = &main_state;
static struct M68KTaskState *m68k_ts(struct M68KEmuContext *ctx) { return current_state; }
/* Peer joins the program only while running its own scripted call. */
static struct M68KTaskState *m68k_ts_find(struct M68KEmuContext *ctx, struct Task *task)
{
    (void)ctx;
    if (task == &peer && current_state == &other_state)
        return &other_state;
    return task == &caller || !task ? &main_state : NULL;
}
static BOOL m68k_port_remembered(const struct M68KEmuContext *ctx, ULONG port)
{
    return main_state.handler_port[0] == port || main_state.handler_port[1] == port ||
           other_state.handler_port[0] == port || other_state.handler_port[1] == port;
}

/* Native DOS calls that take a MsgPort: the port they were given. pr_ConsoleTask
   and pr_FileSystemTask of the native process. */
static struct MsgPort *native_console = &old_console, *native_fs = &boot_fs, *last_port;
static unsigned program_shadows, ended_reads;
static struct MsgPort *SetConsoleTask(struct MsgPort *port)
{
    struct MsgPort *old = native_console;

    native_console = port;
    return old;
}
static struct MsgPort *GetConsoleTask(void) { return native_console; }
static struct MsgPort *SetFileSysTask(struct MsgPort *port)
{
    struct MsgPort *old = native_fs;

    native_fs = port;
    return old;
}
static struct MsgPort *GetFileSysTask(void) { return native_fs; }
static IPTR last_arg1;
static BOOL ErrorReport(LONG code, LONG type, IPTR arg1, struct MsgPort *device)
{
    last_arg1 = arg1;
    last_port = device;
    return FALSE;
}
/* Only lock handles the bridge marked are read as locks here. */
static BOOL m68k_filelock_valid(BPTR lock) { return FALSE; }
static LONG ReadLink(struct MsgPort *port, BPTR lock, CONST_STRPTR path, CONST_STRPTR buffer, ULONG size)
{
    last_port = port;
    return DOSFALSE;
}
static void AbortPkt(struct MsgPort *port, APTR packet) { last_port = port; }

/* A 68k copy of a native port; one over program memory is counted. */
static ULONG shadow_create_by_name(struct M68KEmuContext *ctx, const char *name, void *native)
{
    UWORD i;

    assert(!strcmp(name, "MsgPort"));
    if ((uintptr_t)native >= (uintptr_t)ctx->mem && (uintptr_t)native < (uintptr_t)ctx->mem + ctx->mem_size)
        program_shadows++;
    if (native == &console_port && console_ended)
        ended_reads++;   /* a copy reads the port of a handler that has ended */
    for (i = 0; i < ctx->num_shadows; i++)
        if (ctx->shadow_map[i].native_ptr == native)
            return ctx->shadow_map[i].m68k_addr;
    assert(i < 8);
    ctx->shadow_map[i].m68k_addr = 0x3800 + i * 0x40;
    ctx->shadow_map[i].native_ptr = native;
    ctx->shadow_map[i].type = 193;
    ctx->num_shadows++;
    return ctx->shadow_map[i].m68k_addr;
}

#include "handles.inc"
static BOOL m68k_task_removed(struct M68KEmuContext *ctx)
{
    (void)ctx;
    return script && script->removed;
}

#include "ports.inc"
#include "tags.inc"
struct DosList;
static ULONG idcmp_head(struct M68KEmuContext *ctx, struct MsgPort *port, BOOL take)
{ (void)ctx; (void)port; (void)take; return 0; }
static void idcmp_collected(struct M68KEmuContext *ctx, ULONG mi) { (void)ctx; (void)mi; }

#include "packet-api.inc"
/* The queued blits run once per collected packet, after the hold. */
static unsigned blitter_resumes;
static void m68k_blitter_resume(struct M68KEmuContext *ctx, const void *cpu)
{
    CHECK(gil && !gil_nested && !ctx->packet_held && cpu);
    blitter_resumes++;
}
/* Another task is in native audio I/O or an engine call */
static BOOL peer_busy;
static BOOL m68k_chipset_peer_out(const struct M68KEmuContext *ctx) { return peer_busy; }
static BOOL m68k_heap_pin(struct M68KEmuContext *ctx, struct M68KHeapPin *pin, ULONG addr, ULONG size);
static void m68k_heap_unpin(struct M68KEmuContext *ctx, struct M68KHeapPin *pin);
static ULONG M68KEmu_GetVBR(const void *cpu);
static UWORD M68KEmu_GetSR(const void *cpu);
/* An interrupt handler of the program is armed */
static BOOL source_armed;
static UWORD caller_sr;
static BOOL m68k_chipset_wait_source(struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    CHECK(!vbr && ipl == caller_sr >> 8);
    return source_armed;
}
/* A device reply that runs an interrupt of the caller is still to come */
static BOOL soft_expected;
static BOOL m68k_soft_reply_expected(const struct M68KEmuContext *ctx) { return soft_expected; }
#include "thunks.inc"

/* Offsets of the 68k wire layout used by the caller. */
enum {
#ifdef TEST_SENDPKT
    RAM = M68KEMU_HEAP_BASE,
#else
    RAM = 0,
#endif
    NAME = RAM + 0x500, BUFFER = RAM + 0x600, MSG = RAM + 0x700, PKT = MSG + 20,
    REPLY = RAM + 0x800, NATIVE_REPLY = RAM + 0x900, TAGS = RAM + 0xa00,
    CLI_NUM = RAM + 0xb00, HANDLER_PORT = RAM + 0x3300, MAIN_PROC = RAM + 0x3400,
    PEER_PROC = RAM + 0x3500, TWIN_REPLY = RAM + 0x3600, MEM_SIZE = RAM + 0x4000
};

/* One live heap block. test-heap-alignment has the real pins. */
enum { BLOCK = BUFFER, BLOCK_SIZE = 64, STACK = RAM + 0xc00, STACK_SIZE = 0x100 };
static BOOL m68k_heap_pin(struct M68KEmuContext *ctx, struct M68KHeapPin *pin, ULONG addr, ULONG size)
{
    assert(gil && !pinned);
    if (addr < BLOCK || size > BLOCK_SIZE || addr - BLOCK > BLOCK_SIZE - size)
        return FALSE;
    pin->allocation = BLOCK;
    pinned = pin;
    return TRUE;
}
static void m68k_heap_unpin(struct M68KEmuContext *ctx, struct M68KHeapPin *pin)
{
    assert(gil && pinned == pin);
    CHECK(!script || script->collected == script->sends);
    pinned = NULL;
}

static ULONG open_file(struct M68KEmuContext *ctx)
{
    struct Registers cpu = { .d = {0, NAME, 1006} };
    return thunk_dos_Open(ctx, &cpu);
}

static void check_direct_wait(struct M68KEmuContext *ctx, ULONG handle, BPTR file,
                              LONG timeout, LONG result, LONG error)
{
    struct Registers cpu = { .d = {0, handle, (ULONG)timeout} };
    struct WaitControl native = {file, timeout, result, error, 0};
    unsigned before = native_sends;

    control = &native;
    SetIoErr(IOERR_SEED);
    CHECK((ULONG)thunk_dos_WaitForChar_m(ctx, &cpu) == (ULONG)result);
    CHECK(native.calls == 1 && IoErr() == error);
    CHECK(native_sends == before);
    control = NULL;
}

static void test_direct_wait(struct M68KEmuContext *ctx, ULONG handle)
{
    struct Registers cpu = {0};
    struct FileHandle nil = {0};
    ULONG empty = m68k_bptr_out(ctx, MKBADDR(&nil));
    ULONG input = thunk_dos_Input(ctx, &cpu);

    check_direct_wait(ctx, 0, BNULL, 17, DOSFALSE, IOERR_SEED);
    check_direct_wait(ctx, empty, MKBADDR(&nil), 17, TRUE, IOERR_SEED);
    m68k_bptr_drop(ctx, empty);
    check_direct_wait(ctx, input, legacy, 0, DOSTRUE, 73);
    m68k_bptr_drop(ctx, input);
    check_direct_wait(ctx, handle, opened, 25000, DOSFALSE, 87);
    check_direct_wait(ctx, handle, opened, 1, DOSFALSE, 0);
    check_direct_wait(ctx, handle, opened, INT32_MIN, 7, 88);
}

static void make_packet(struct M68KEmuContext *ctx, ULONG reply, LONG action,
                        ULONG token, ULONG arg2, LONG arg3)
{
    memset(ctx->mem + MSG, 0, 68);
    m68k_write32(ctx, MSG + 10, PKT);
    m68k_write32(ctx, PKT, MSG);
    m68k_write32(ctx, PKT + 4, reply);
    m68k_write32(ctx, PKT + 8, action);
    m68k_write32(ctx, PKT + 12, 0x55555555);
    m68k_write32(ctx, PKT + 16, 0x55555555);
    m68k_write32(ctx, PKT + 20, token);
    m68k_write32(ctx, PKT + 24, arg2);
    m68k_write32(ctx, PKT + 28, arg3);
}
static void send_packet(struct M68KEmuContext *ctx, ULONG port, ULONG msg)
{
    struct Registers cpu = { .a = {port, msg} };
    thunk_exec_PutMsg_m(ctx, &cpu);
}
static void expect_reply(struct M68KEmuContext *ctx, ULONG from, ULONG reply, LONG res1, LONG res2)
{
    struct Registers cpu = { .a = {reply} };
    BOOL queued = reply == REPLY ? m68k_read32(ctx, reply + 20) == MSG :
                  ((struct MsgPort *)shadow_lookup(ctx, reply))->mp_MsgList.lh_Head != NULL;

    CHECK((LONG)m68k_read32(ctx, PKT + 12) == res1);
    CHECK((LONG)m68k_read32(ctx, PKT + 16) == res2);
    CHECK(m68k_read32(ctx, PKT + 4) == from);
    CHECK(ctx->mem[MSG + 8] == NT_REPLYMSG);
    CHECK(queued);
    if (queued)
    {
        CHECK(thunk_exec_WaitPort(ctx, &cpu) == (reply == REPLY ? MSG : reply));
        CHECK(thunk_exec_GetMsg(ctx, &cpu) == MSG);
        CHECK(thunk_exec_GetMsg(ctx, &cpu) == 0);
    }
    CHECK(IoErr() == 321);
}
static void packet(struct M68KEmuContext *ctx, ULONG port, ULONG reply, ULONG token,
                   LONG action, ULONG arg2, LONG arg3, LONG res1, LONG res2, BOOL native)
{
    unsigned before = releases, before_obtains = obtains;
    make_packet(ctx, reply, action, token, arg2, arg3);
    SetIoErr(321);
    send_packet(ctx, port, MSG);
    expect_reply(ctx, port, reply, res1, res2);
    CHECK(gil && releases == before + native && obtains == before_obtains + native);
}

/* A handler's pr_MsgPort, reached through the separate copy that
   GetDeviceProc() makes for dvp_Port, and the pr_MsgPort of another
   process signal tasks outside the program. A packet that names one as
   its reply port is refused: no I/O, nothing in the packet, no carrier on
   the native port. A port that signals no task is accepted, as before.
   The main process's own pr_MsgPort takes the reply, and the program
   collects it with WaitPort() and GetMsg() before it calls DOS again;
   also before its first lookup of its Process, when that port is still a
   list in program memory. */
static void test_process_ports(struct M68KEmuContext *ctx, ULONG port, ULONG token)
{
    const ULONG foreign[] = {HANDLER_PORT, PEER_PROC + M68K_PR_MSGPORT};
    const ULONG own = MAIN_PROC + M68K_PR_MSGPORT;
    struct MsgPort *const quiet[] = {&untasked_port, &softint_port, &ignore_port};
    struct Registers cpu = { .a = {own} };
    UWORD shadows = ctx->num_shadows;
    unsigned before_reads;

    assert(shadows + 3 <= 8);
    ctx->shadow_map[shadows].m68k_addr = HANDLER_PORT;
    ctx->shadow_map[shadows].native_ptr = &handler_proc_port;
    ctx->shadow_map[shadows].type = 193;
    ctx->shadow_map[shadows + 1].m68k_addr = PEER_PROC + M68K_PR_MSGPORT;
    ctx->shadow_map[shadows + 1].native_ptr =
        (unsigned char *)&peer_proc + offsetof(struct Process, pr_MsgPort);
    ctx->shadow_map[shadows + 1].type = 193;
    ctx->shadow_map[shadows + 2].m68k_addr = own;
    ctx->shadow_map[shadows + 2].native_ptr =
        (unsigned char *)&main_proc + offsetof(struct Process, pr_MsgPort);
    ctx->shadow_map[shadows + 2].type = 193;
    ctx->num_shadows = shadows + 3;
    for (unsigned i = 0; i < sizeof(foreign) / sizeof(*foreign); i++)
    {
        unsigned before_io = releases, before_logs = foreign_port_logs;

        before_reads = reads;
        make_packet(ctx, foreign[i], ACTION_READ, token, BUFFER, 1);
        send_packet(ctx, port, MSG);
        CHECK(releases == before_io && reads == before_reads);
        CHECK(foreign_port_logs == before_logs + 1);
        CHECK(m68k_read32(ctx, PKT + 12) == 0x55555555 && m68k_read32(ctx, PKT + 4) == foreign[i]);
        CHECK(ctx->mem[MSG + 8] != NT_REPLYMSG);
    }
    CHECK(!handler_proc_port.mp_MsgList.lh_Head && !peer_proc_port.mp_MsgList.lh_Head);

    before_reads = reads;
    make_packet(ctx, own, ACTION_READ, token, BUFFER, 1);
    send_packet(ctx, port, MSG);
    CHECK(reads == before_reads + 1 && ctx->mem[MSG + 8] == NT_REPLYMSG);
    CHECK(main_proc_port.mp_MsgList.lh_Head != NULL);
    if (main_proc_port.mp_MsgList.lh_Head)
        CHECK(thunk_exec_WaitPort(ctx, &cpu) != 0);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == MSG);
    CHECK(!main_proc_port.mp_MsgList.lh_Head);

    /* a port that signals no task takes the reply, as before */
    for (unsigned i = 0; i < sizeof(quiet) / sizeof(*quiet); i++)
    {
        struct Registers quiet_cpu = { .a = {HANDLER_PORT} };

        ctx->shadow_map[shadows].native_ptr = quiet[i];
        before_reads = reads;
        make_packet(ctx, HANDLER_PORT, ACTION_READ, token, BUFFER, 1);
        send_packet(ctx, port, MSG);
        CHECK(reads == before_reads + 1 && quiet[i]->mp_MsgList.lh_Head != NULL);
        CHECK(thunk_exec_GetMsg(ctx, &quiet_cpu) == MSG);
        CHECK(!quiet[i]->mp_MsgList.lh_Head);
    }
    ctx->num_shadows = shadows;

    ctx->mem[own + 8] = NT_MSGPORT;
    m68k_write32(ctx, own + 20, own + 24);
    m68k_write32(ctx, own + 24, 0);
    m68k_write32(ctx, own + 28, own + 20);
    ctx->mem[own + 14] = PA_IGNORE;
    before_reads = reads;
    make_packet(ctx, own, ACTION_READ, token, BUFFER, 1);
    send_packet(ctx, port, MSG);
    CHECK(reads == before_reads + 1 && m68k_read32(ctx, own + 20) == MSG);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == MSG);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == 0);
}

static void test_open_and_packets(struct M68KEmuContext *ctx)
{
    struct Registers cpu = {0};
    struct MsgPort native_port = { .mp_SigTask = &caller };
    ULONG handle = open_file(ctx), addr = handle << 2;
    ULONG port, token, reused, replacement, before, io_calls;

    CHECK(opens == 1 && handle != 0);
    CHECK(handle <= (MEM_SIZE - 44) / 4);
    if (!m68k_in_mem(ctx, addr, 44) || handle > (MEM_SIZE - 44) / 4)
    {
        /* Master returns an opaque value. Do not dereference it. */
        cpu.d[1] = handle;
        thunk_dos_Close(ctx, &cpu);
        return;
    }
    port = m68k_read32(ctx, addr + 8);
    token = m68k_read32(ctx, addr + 36);
    CHECK(m68k_in_mem(ctx, port, 34));
    CHECK(token != 0);
    if (!m68k_in_mem(ctx, port, 34))
        return;
    CHECK(ctx->mem[port + 8] == NT_MSGPORT && ctx->mem[port + 14] == PA_IGNORE);
    CHECK(m68k_read32(ctx, port + 20) == port + 24);
    CHECK((LONG)m68k_read32(ctx, addr + 4) == DOSTRUE);

    cpu.d[1] = handle;
    CHECK(thunk_dos_IsInteractive(ctx, &cpu) == (IPTR)DOSTRUE);
    cpu.d[2] = BUFFER;
    cpu.d[3] = 3;
    memcpy(ctx->mem + BUFFER, "abc", 3);
    CHECK(thunk_dos_Write(ctx, &cpu) == 3 && last_file == opened);
    cpu.d[2] = 0;
    cpu.d[3] = (ULONG)-1;
    CHECK(thunk_dos_Seek(ctx, &cpu) == 3 && last_file == opened);
    cpu.d[2] = BUFFER;
    cpu.d[3] = 3;
    CHECK(thunk_dos_Read(ctx, &cpu) == 3 && last_file == opened);
    test_direct_wait(ctx, handle);

    m68k_write32(ctx, REPLY + 20, REPLY + 24);
    m68k_write32(ctx, REPLY + 28, REPLY + 20);
    ctx->mem[REPLY + 14] = PA_IGNORE;
    ctx->shadow_map[0].m68k_addr = NATIVE_REPLY;
    ctx->shadow_map[0].native_ptr = &native_port;
    ctx->shadow_map[0].type = 193;
    ctx->shadow_map[1].m68k_addr = TWIN_REPLY;
    ctx->shadow_map[1].native_ptr = &twin_port;
    ctx->shadow_map[1].type = SHADOW_PORT_TWIN;
    ctx->num_shadows = 2;

    memcpy(ctx->mem + BUFFER, "AROS", 4);
    packet(ctx, port, REPLY, token, ACTION_WRITE, BUFFER, 4, 4, 0, TRUE);
    packet(ctx, port, NATIVE_REPLY, token, ACTION_SEEK, 0, -1, 7, 0, TRUE);
    packet(ctx, port, TWIN_REPLY, token, ACTION_SEEK, 0, -1, 0, 0, TRUE);
    memset(ctx->mem + BUFFER, 0, 7);
    current_ctx = ctx;
    current_handle = handle;
    probe_close = TRUE;
    packet(ctx, port, REPLY, token, ACTION_READ, BUFFER, 7, 7, 0, TRUE);
    probe_close = FALSE;
    CHECK(!memcmp(ctx->mem + BUFFER, "abcAROS", 7));
    packet(ctx, port, REPLY, token, ACTION_SET_FILE_SIZE, 5, -1, 5, 0, TRUE);
    CHECK(file_size == 5 && resizes == 1);
    cpu.d[2] = 5;
    cpu.d[3] = (ULONG)-1;
    CHECK(thunk_dos_SetFileSize(ctx, &cpu) == 5 && resizes == 2 && last_file == opened);
    packet(ctx, port, REPLY, token, ACTION_SEEK, (ULONG)-1, -1, -1, ERROR_SEEK_ERROR, TRUE);

    io_calls = reads + writes + seeks + resizes;
    packet(ctx, port, REPLY, token, ACTION_END, 0, 0, 0, ERROR_ACTION_NOT_KNOWN, FALSE);
    packet(ctx, port, REPLY, token, ACTION_READ, 0, 0, 0, 0, FALSE);
    packet(ctx, port, REPLY, token, ACTION_READ, MEM_SIZE - 2, 4, -1, ERROR_BAD_NUMBER, FALSE);
    packet(ctx, port, REPLY, token, ACTION_WRITE, UINT32_MAX, 2, -1, ERROR_BAD_NUMBER, FALSE);
    packet(ctx, port, REPLY, token, ACTION_READ, BUFFER, -1, -1, ERROR_BAD_NUMBER, FALSE);
    ctx->low_guard = TRUE;
    packet(ctx, port, REPLY, token, ACTION_READ, 0x100, 2, -1, ERROR_BAD_NUMBER, FALSE);
    ctx->low_guard = FALSE;

    before = releases;
    make_packet(ctx, REPLY, ACTION_READ, token, BUFFER, 1);
    send_packet(ctx, port, MEM_SIZE - 4);
    m68k_write32(ctx, MSG + 10, MEM_SIZE - 10);
    send_packet(ctx, port, MSG);
    make_packet(ctx, REPLY, ACTION_READ, token, BUFFER, 1);
    m68k_write32(ctx, PKT, MSG + 2);
    send_packet(ctx, port, MSG);
    make_packet(ctx, MEM_SIZE - 8, ACTION_READ, token, BUFFER, 1);
    send_packet(ctx, port, MSG);
    make_packet(ctx, REPLY + 2, ACTION_READ, token, BUFFER, 1);
    send_packet(ctx, port, MSG);
    make_packet(ctx, port, ACTION_READ, token, BUFFER, 1);
    send_packet(ctx, port, MSG);
    CHECK(releases == before && reads + writes + seeks + resizes == io_calls);
    CHECK(m68k_read32(ctx, REPLY + 20) == REPLY + 24);
    CHECK(m68k_read32(ctx, PKT + 12) == 0x55555555 && IoErr() == 321);
    test_process_ports(ctx, port, token);

    before = closes;
    cpu.d[1] = handle | 0xc0000000U;
    CHECK(thunk_dos_Close(ctx, &cpu) == DOSFALSE && IoErr() == ERROR_INVALID_LOCK);
    CHECK(closes == before);
    cpu.d[1] = handle;
    before = freed;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE && last_file == opened);
    CHECK(freed == before + 1 && !active_native);
    CHECK(thunk_dos_Close(ctx, &cpu) == DOSFALSE && IoErr() == ERROR_INVALID_LOCK);
    reused = M68KEmu_HeapAlloc(ctx, 44, MEMF_CLEAR);
    CHECK(reused == addr);
    /* Looking up a reused block takes the ordinary guest BPTR path.
       Close and the packet handler still require a live FileHandle. */
    m68k_write32(ctx, reused + 8, port);
    m68k_write32(ctx, reused + 36, token);
    CHECK(m68k_bptr_in(ctx, handle) == MKBADDR(ctx->mem + reused));
    CHECK(thunk_dos_Close(ctx, &cpu) == DOSFALSE && IoErr() == ERROR_INVALID_LOCK);
    packet(ctx, port, REPLY, token, ACTION_READ, BUFFER, 1, -1, ERROR_INVALID_LOCK, FALSE);
    M68KEmu_HeapFree(ctx, reused, 44);

    interactive = FALSE;
    replacement = open_file(ctx);
    CHECK(replacement == handle);
    CHECK(m68k_read32(ctx, (replacement << 2) + 4) == DOSFALSE);
    packet(ctx, port, REPLY, token, ACTION_WRITE, BUFFER, 1, -1, ERROR_INVALID_LOCK, FALSE);
    fail_close = TRUE;
    before = freed;
    cpu.d[1] = replacement;
    CHECK(thunk_dos_Close(ctx, &cpu) == DOSFALSE && IoErr() == ERROR_SEEK_ERROR);
    CHECK(freed == before + 1 && !active_native);
    fail_close = FALSE;
    fail_heap = TRUE;
    CHECK(!open_file(ctx) && IoErr() == ERROR_NO_FREE_STORE && !active_native);
    fail_heap = FALSE;
    ctx->num_shadows = 0;
}

static void put_tag(struct M68KEmuContext *ctx, ULONG addr, ULONG tag, ULONG value)
{
    m68k_write32(ctx, addr, tag);
    m68k_write32(ctx, addr + 4, value);
}

/* fh_Type of an Open() handle is a port in program memory. Native code that
   takes a MsgPort gets the port in fh_Type of the native file instead:
   NULL once the handle is closed, until a later Open() takes the port. */
static void test_handler_ports(struct M68KEmuContext *ctx)
{
    struct Registers cpu = { .d = {0, NAME} };
    ULONG file = open_file(ctx), other, reused, port, port2, token, old;
    unsigned io_calls;

    CHECK(file != 0 && file < M68KEMU_HANDLE_BASE);
    if (!file || file >= M68KEMU_HANDLE_BASE)
        return;
    port = m68k_read32(ctx, (file << 2) + M68K_FH_TYPE);
    token = m68k_read32(ctx, (file << 2) + M68K_FH_ARG1);
    ctx->num_shadows = 0;
    program_shadows = ended_reads = 0;

    /* SetConsoleTask(fh_Type); GetConsoleTask() gives fh_Type back, as on
       native, and so does the old value; the restoring call */
    cpu.d[1] = port;
    old = thunk_dos_SetConsoleTask(ctx, &cpu);
    CHECK(native_console == &console_port);
    CHECK(old && shadow_lookup(ctx, old) == &old_console);
    CHECK(thunk_dos_GetConsoleTask(ctx, &cpu) == port);
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == port && native_console == &console_port);
    cpu.d[1] = old;
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == port && native_console == &old_console);
    CHECK(thunk_dos_GetConsoleTask(ctx, &cpu) == old);

    /* SetFileSysTask(), ErrorReport(), ReadLink() and AbortPkt() */
    cpu.d[1] = port;
    old = thunk_dos_SetFileSysTask(ctx, &cpu);
    CHECK(native_fs == &console_port && old && shadow_lookup(ctx, old) == &boot_fs);
    CHECK(thunk_dos_GetFileSysTask(ctx, &cpu) == port);
    cpu.d[1] = old;
    CHECK(thunk_dos_SetFileSysTask(ctx, &cpu) == port && native_fs == &boot_fs);
    cpu.d[1] = 218;
    cpu.d[2] = 0;
    cpu.d[3] = 0;
    cpu.d[4] = port;
    last_port = NULL;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_port == &console_port);
    cpu.d[1] = port;
    cpu.d[2] = 0;
    cpu.d[3] = NAME;
    cpu.d[4] = BUFFER;
    cpu.d[5] = 16;
    last_port = NULL;
    thunk_dos_ReadLink(ctx, &cpu);
    CHECK(last_port == &console_port);
    cpu.d[2] = 0;
    last_port = NULL;
    thunk_dos_AbortPkt(ctx, &cpu);
    CHECK(last_port == &console_port);

    /* NP_ConsoleTask of SystemTagList() becomes the shell's pr_ConsoleTask */
    put_tag(ctx, TAGS, NP_ConsoleTask, port);
    put_tag(ctx, TAGS + 8, TAG_DONE, 0);
    cpu.d[1] = NAME;
    cpu.d[2] = TAGS;
    CHECK(thunk_dos_SystemTagList(ctx, &cpu) == 17);
    CHECK(shell_console == (IPTR)&console_port);

    /* Each FileHandle has its own port, and a packet goes by the port */
    memcpy(ctx->mem + NAME + 8, "second", 7);
    cpu.d[1] = NAME + 8;
    cpu.d[2] = 1006;
    other = thunk_dos_Open(ctx, &cpu);
    CHECK(other != 0 && other < M68KEMU_HANDLE_BASE);
    port2 = other && other < M68KEMU_HANDLE_BASE ? m68k_read32(ctx, (other << 2) + M68K_FH_TYPE) : 0;
    CHECK(port2 && port2 != port);
    cpu.d[1] = port2;
    old = thunk_dos_SetConsoleTask(ctx, &cpu);
    CHECK(native_console == &second_port);
    cpu.d[1] = old;
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == port2 && native_console == &old_console);
    memset(ctx->mem + REPLY, 0, 34);
    m68k_write32(ctx, REPLY + 20, REPLY + 24);
    m68k_write32(ctx, REPLY + 28, REPLY + 20);
    ctx->mem[REPLY + 14] = PA_IGNORE;
    position = 0;
    io_calls = reads + writes + seeks + resizes;
    packet(ctx, port2, REPLY, token, ACTION_READ, BUFFER, 1, -1, ERROR_INVALID_LOCK, FALSE);
    CHECK(reads + writes + seeks + resizes == io_calls);
    cpu.d[1] = other;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE && last_file == second);

    /* SetConsoleTask(fh_Type), Close(), then the restoring call: neither it
       nor GetConsoleTask() reads the port of the handler that ended */
    cpu.d[1] = port;
    old = thunk_dos_SetConsoleTask(ctx, &cpu);
    cpu.d[1] = file;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE && last_file == opened && console_ended);
    CHECK(thunk_dos_GetConsoleTask(ctx, &cpu) == port);
    cpu.d[1] = old;
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == port && native_console == &old_console);
    CHECK(ended_reads == 0);

    /* The port of a closed handle reaches native code as NULL... */
    cpu.d[1] = port;
    old = thunk_dos_SetConsoleTask(ctx, &cpu);
    CHECK(native_console == NULL && old && shadow_lookup(ctx, old) == &old_console);
    CHECK(thunk_dos_GetConsoleTask(ctx, &cpu) == 0);
    cpu.d[1] = old;
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == 0 && native_console == &old_console);
    put_tag(ctx, TAGS, NP_ConsoleTask, port);
    cpu.d[1] = NAME;
    cpu.d[2] = TAGS;
    CHECK(thunk_dos_SystemTagList(ctx, &cpu) == 17 && shell_console == 0);
    packet(ctx, port, REPLY, token, ACTION_READ, BUFFER, 1, -1, ERROR_INVALID_LOCK, FALSE);

    /* ...until a later Open() takes the port: from then on it is that
       file's port. A packet with the old fh_Arg1 still gets no I/O. */
    cpu.d[1] = NAME + 8;
    cpu.d[2] = 1006;
    reused = thunk_dos_Open(ctx, &cpu);
    CHECK(reused != 0 && reused < M68KEMU_HANDLE_BASE);
    CHECK(reused && reused < M68KEMU_HANDLE_BASE &&
          m68k_read32(ctx, (reused << 2) + M68K_FH_TYPE) == port);
    cpu.d[1] = port;
    old = thunk_dos_SetConsoleTask(ctx, &cpu);
    CHECK(native_console == &second_port);
    cpu.d[1] = old;
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == port && native_console == &old_console);
    io_calls = reads + writes + seeks + resizes;
    packet(ctx, port, REPLY, token, ACTION_READ, BUFFER, 1, -1, ERROR_INVALID_LOCK, FALSE);
    CHECK(reads + writes + seeks + resizes == io_calls);
    cpu.d[1] = reused;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE && last_file == second);
    CHECK(program_shadows == 0 && ended_reads == 0);
    ctx->num_shadows = 0;
}

/* A program gives back the port it has as pr_ConsoleTask or
   pr_FileSystemTask after the file that gave it was closed: native keeps
   that file's handler, also when another file has been opened since. */
static void test_handler_kept(struct M68KEmuContext *ctx)
{
    struct Registers cpu = { .d = {0, NAME} };
    ULONG file = open_file(ctx), other, port, old, got;

    if (!file || file >= M68KEMU_HANDLE_BASE)
        return;
    memcpy(ctx->mem + NAME + 8, "second", 7);
    port = m68k_read32(ctx, (file << 2) + M68K_FH_TYPE);
    ctx->num_shadows = 0;
    ended_reads = 0;

    /* SetConsoleTask() on A, Close(A), Open(B): B gets another port, and
       the port given back keeps A's handler */
    cpu.d[1] = port;
    old = thunk_dos_SetConsoleTask(ctx, &cpu);
    cpu.d[1] = file;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE && console_ended);
    cpu.d[1] = NAME + 8;
    cpu.d[2] = 1006;
    other = thunk_dos_Open(ctx, &cpu);
    CHECK(other && other < M68KEMU_HANDLE_BASE && m68k_read32(ctx, (other << 2) + M68K_FH_TYPE) != port);
    got = thunk_dos_GetConsoleTask(ctx, &cpu);
    CHECK(got == port);
    cpu.d[1] = got;
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == port && native_console == &console_port);
    cpu.d[1] = old;
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == port && native_console == &old_console);
    cpu.d[1] = other;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE);

    /* SetFileSysTask() on A, Close(A) with B still open, then
       SetFileSysTask(GetFileSysTask()) keeps A's handler */
    file = open_file(ctx);
    port = file && file < M68KEMU_HANDLE_BASE ? m68k_read32(ctx, (file << 2) + M68K_FH_TYPE) : 0;
    cpu.d[1] = NAME + 8;
    cpu.d[2] = 1006;
    other = thunk_dos_Open(ctx, &cpu);
    cpu.d[1] = port;
    old = thunk_dos_SetFileSysTask(ctx, &cpu);
    CHECK(port && native_fs == &console_port);
    cpu.d[1] = file;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE);
    got = thunk_dos_GetFileSysTask(ctx, &cpu);
    cpu.d[1] = got;
    CHECK(got == port && thunk_dos_SetFileSysTask(ctx, &cpu) == port && native_fs == &console_port);
    cpu.d[1] = old;
    CHECK(thunk_dos_SetFileSysTask(ctx, &cpu) == port && native_fs == &boot_fs);
    cpu.d[1] = other;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE);
    CHECK(ended_reads == 0);
    ctx->num_shadows = 0;
}

/* pr_ConsoleTask belongs to each process: what one process of the program
   set and gets back does not change what another one gets. */
static void test_handler_processes(struct M68KEmuContext *ctx)
{
    struct Registers cpu = { .d = {0, NAME} };
    ULONG file = open_file(ctx), port, old, copy;
    struct MsgPort *main_console;

    if (!file || file >= M68KEMU_HANDLE_BASE)
        return;
    port = m68k_read32(ctx, (file << 2) + M68K_FH_TYPE);
    ctx->num_shadows = 0;
    ended_reads = 0;
    cpu.d[1] = port;
    old = thunk_dos_SetConsoleTask(ctx, &cpu);
    CHECK(native_console == &console_port);

    /* another process: its own pr_ConsoleTask, and it sets another port */
    main_console = native_console;
    native_console = &old_console;
    current_state = &other_state;
    copy = thunk_dos_GetConsoleTask(ctx, &cpu);
    CHECK(copy && copy != port && shadow_lookup(ctx, copy) == &old_console);
    cpu.d[1] = copy;
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == copy && native_console == &old_console);

    /* the first process still gets fh_Type back, also after Close() */
    native_console = main_console;
    current_state = &main_state;
    cpu.d[1] = file;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE && console_ended);
    CHECK(thunk_dos_GetConsoleTask(ctx, &cpu) == port);
    cpu.d[1] = old;
    CHECK(thunk_dos_SetConsoleTask(ctx, &cpu) == port && native_console == &old_console);
    CHECK(ended_reads == 0);
    /* Forget the handler pairs while both Processes remain live. */
    memset(main_state.handler_port, 0, sizeof(main_state.handler_port));
    memset(main_state.handler_native, 0, sizeof(main_state.handler_native));
    memset(other_state.handler_port, 0, sizeof(other_state.handler_port));
    memset(other_state.handler_native, 0, sizeof(other_state.handler_native));
    ctx->num_shadows = 0;
}

/* ErrorReport() arg1: native reads fh_Type of a REPORT_STREAM file handle
   and fl_Task of a REPORT_LOCK lock; other types go as they are. */
static int volume_node;   /* stands for a native DosList */
static void test_error_report_args(struct M68KEmuContext *ctx)
{
    static const BPTR native_lock = UINT64_C(0x103007010);
    struct Registers cpu = { .d = {0, 218, REPORT_STREAM} };
    ULONG file = open_file(ctx), lock;

    cpu.d[3] = file;
    last_arg1 = 1;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_arg1 == (IPTR)opened);
    cpu.d[1] = file;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE);
    cpu.d[1] = 218;
    cpu.d[3] = file;
    last_arg1 = 1;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_arg1 == 0);

    lock = m68k_bptr_out(ctx, native_lock);
    ctx->handle_lock[(lock - M68KEMU_HANDLE_BASE) / 4] = M68KEMU_LOCK_OWNED;
    cpu.d[2] = REPORT_LOCK;
    cpu.d[3] = lock;
    last_arg1 = 1;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_arg1 == (IPTR)native_lock);
    cpu.d[3] = BUFFER;
    last_arg1 = 1;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_arg1 == 0);
    ctx->handle_lock[(lock - M68KEMU_HANDLE_BASE) / 4] = 0;
    m68k_bptr_drop(ctx, lock);

    /* REPORT_VOLUME: a volume node copy the program was given stands for
       the native one; any other value is not a DosList */
    ctx->num_shadows = 1;
    ctx->shadow_map[0].m68k_addr = BUFFER + 0x40;
    ctx->shadow_map[0].native_ptr = &volume_node;
    ctx->shadow_map[0].type = 12;   /* SHADOW_DOSLIST */
    cpu.d[2] = REPORT_VOLUME;
    cpu.d[3] = BUFFER + 0x40;
    last_arg1 = 1;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_arg1 == (IPTR)&volume_node);
    cpu.d[3] = BUFFER;
    last_arg1 = 1;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_arg1 == 0);
    ctx->num_shadows = 0;

    /* REPORT_INSERT: the name in program memory, 0 outside it */
    cpu.d[2] = REPORT_INSERT;
    cpu.d[3] = NAME;
    last_arg1 = 1;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_arg1 == (IPTR)(ctx->mem + NAME));
    cpu.d[3] = MEM_SIZE + 0x100;
    last_arg1 = 1;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_arg1 == 0);

    /* REPORT_TASK is not read by native: it goes as it is */
    cpu.d[2] = REPORT_TASK;
    cpu.d[3] = BUFFER;
    thunk_dos_ErrorReport(ctx, &cpu);
    CHECK(last_arg1 == BUFFER);
}

static void test_legacy_and_locks(struct M68KEmuContext *ctx)
{
    struct Registers cpu = { .d = {0,0,BUFFER,1} };
    ULONG handle = thunk_dos_Input(ctx, &cpu);
    unsigned before = closes;

    CHECK(handle >= M68KEMU_HANDLE_BASE);
    CHECK(m68k_bptr_in(ctx, thunk_dos_Output(ctx, &cpu)) == legacy_out);
    cpu.d[1] = handle;
    position = 0;
    CHECK(thunk_dos_Write(ctx, &cpu) == 1 && last_file == legacy);
    cpu.d[2] = 0;
    cpu.d[3] = (ULONG)-1;
    CHECK(thunk_dos_Seek(ctx, &cpu) == 1 && last_file == legacy);
    CHECK(thunk_dos_IsInteractive(ctx, &cpu) == DOSFALSE);
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE && closes == before + 1 && last_file == legacy);
    CHECK(m68k_bptr_in(ctx, handle) == BNULL);
    handle = m68k_bptr_out(ctx, legacy);
    ctx->handle_lock[(handle - M68KEMU_HANDLE_BASE) / 4] = M68KEMU_LOCK_OWNED;
    cpu.d[1] = handle;
    CHECK(thunk_dos_Close(ctx, &cpu) == DOSFALSE && closes == before + 1);
    CHECK(m68k_bptr_in(ctx, handle) == legacy);
}

static void test_child_output(struct M68KEmuContext *ctx)
{
    struct Registers cpu = { .d = {0, NAME, TAGS} };
    ULONG parent_input = thunk_dos_Input(ctx, &cpu);
    ULONG parent_output = thunk_dos_Output(ctx, &cpu);
    ULONG file = open_file(ctx);

    put_tag(ctx, TAGS, SYS_CliNumPtr, CLI_NUM);
    put_tag(ctx, TAGS + 8, TAG_MORE, TAGS + 24);
    put_tag(ctx, TAGS + 24, SYS_Output, file);
    put_tag(ctx, TAGS + 32, SYS_Input, SYS_DupStream);
    put_tag(ctx, TAGS + 40, SYS_ScriptInput, SYS_DupStream);
    put_tag(ctx, TAGS + 48, scalar_tag, file);
    put_tag(ctx, TAGS + 56, TAG_DONE, 0);
    CHECK(thunk_dos_SystemTagList(ctx, &cpu) == 17);
    CHECK(shell_output == opened);
    CHECK(shell_input == SYS_DupStream && shell_script == SYS_DupStream);
    if (file < M68KEMU_HANDLE_BASE)
        CHECK(shell_scalar == file);
    CHECK(m68k_read32(ctx, CLI_NUM) == 21);
    CHECK(thunk_dos_Input(ctx, &cpu) == parent_input);
    CHECK(thunk_dos_Output(ctx, &cpu) == parent_output);
    CHECK(m68k_bptr_in(ctx, parent_input) == legacy);
    CHECK(m68k_bptr_in(ctx, parent_output) == legacy_out);
    cpu.d[1] = file;
    CHECK(thunk_dos_Close(ctx, &cpu) != DOSFALSE);
}

#ifdef TEST_SENDPKT

/* TARGET and REPLY are ports in program memory. NATIVE_REPLY, USER_REPLY
   and OWNED_TARGET are copies of native ports: a CreateMsgPort() port the
   calling task waits on, an Intuition UserPort, and a CreateMsgPort() port
   of one of the program's own tasks. NATIVE_REPLY and USER_REPLY were not
   made by the program as far as the bridge knows, so they cannot take a
   packet. TWIN_REPLY and TWIN_TARGET are ports in program memory with a
   native twin, as after device I/O. */
enum {
    TARGET = RAM + 0xc00, QUEUED = RAM + 0xd00, SIGNAL_TASK = RAM + 0xe00,
    OWNED_TARGET = RAM + 0xf00, USER_REPLY = RAM + 0x3000,
    MSG2 = RAM + 0x3100, PKT2 = MSG2 + 20, REPLY2 = RAM + 0x3200,
    TWIN_TARGET = RAM + 0x3700
};
static struct MsgPort created_port = { .mp_SigTask = &caller };
static struct MsgPort user_port = { .mp_SigTask = &caller };
static struct MsgPort owned_port = { .mp_SigTask = &caller };
static struct MsgPort twin_target_port = { .mp_SigTask = &caller };
static struct Message native_msg;
static struct DosPacket native_pkt = { .dp_Link = &native_msg };
static ULONG current_port, current_token;

static void init_program_port(struct M68KEmuContext *ctx, ULONG addr)
{
    ctx->mem[addr + LN_TYPE] = NT_MSGPORT;
    ctx->mem[addr + MP_FLAGS] = PA_SIGNAL;
    ctx->mem[addr + MP_SIGBIT] = 3;
    m68k_write32(ctx, addr + MP_SIGTASK, SIGNAL_TASK);
    m68k_write32(ctx, addr + MP_LIST, addr + MP_LIST + 4);
    m68k_write32(ctx, addr + MP_LIST + 4, 0);
    m68k_write32(ctx, addr + MP_LIST + 8, addr + MP_LIST);
}

static void send_dos_packet(struct M68KEmuContext *ctx, ULONG packet, ULONG port, ULONG reply)
{
    struct Registers cpu = { .d = {0, packet, port, reply} };

    thunk_dos_SendPkt(ctx, &cpu);
}

/* The reply is queued before SendPkt() returns; io says whether native
   I/O ran, with the program's lock let go around it. */
static void file_sendpkt(struct M68KEmuContext *ctx, ULONG port, ULONG reply, ULONG token,
                         LONG action, ULONG arg2, LONG arg3, LONG res1, LONG res2, BOOL io)
{
    unsigned before_io = releases, before_obtains = obtains;
    unsigned before_signals = signals, before_logs = sendpkt_logs;

    make_packet(ctx, 0, action, token, arg2, arg3);
    SetIoErr(321);
    send_dos_packet(ctx, PKT, port, reply);
    expect_reply(ctx, port, reply, res1, res2);
    CHECK(m68k_read32(ctx, MSG + MN_REPLY) == reply);
    CHECK(gil && releases == before_io + io && obtains == before_obtains + io);
    CHECK(signals == before_signals + (reply == REPLY) && sendpkt_logs == before_logs);
}

/* Called from Read() while the caller's packet is in progress, with the
   lock let go: another task of the program sends a packet for the same
   FileHandle. It is answered at once, without native I/O. */
static void sendpkt_in_flight(void)
{
    struct M68KEmuContext *ctx = current_ctx;
    struct Registers cpu = { .a = {REPLY2} };
    unsigned before_reads = reads;

    assert(!gil);
    running = &peer;
    gil = TRUE;
    memset(ctx->mem + MSG2, 0, 68);
    m68k_write32(ctx, MSG2 + 10, PKT2);
    m68k_write32(ctx, PKT2 + M68K_DP_LINK, MSG2);
    m68k_write32(ctx, PKT2 + M68K_DP_TYPE, ACTION_READ);
    m68k_write32(ctx, PKT2 + M68K_DP_RES1, 0x55555555);
    m68k_write32(ctx, PKT2 + M68K_DP_RES2, 0x55555555);
    m68k_write32(ctx, PKT2 + M68K_DP_ARG1, current_token);
    m68k_write32(ctx, PKT2 + M68K_DP_ARG2, BUFFER + 8);
    m68k_write32(ctx, PKT2 + M68K_DP_ARG3, 1);
    send_dos_packet(ctx, PKT2, current_port, REPLY2);
    CHECK(reads == before_reads && gil);
    CHECK((LONG)m68k_read32(ctx, PKT2 + M68K_DP_RES1) == -1);
    CHECK(m68k_read32(ctx, PKT2 + M68K_DP_RES2) == ERROR_OBJECT_IN_USE);
    CHECK(m68k_read32(ctx, PKT2 + M68K_DP_PORT) == current_port);
    CHECK(m68k_read32(ctx, MSG2 + MN_REPLY) == REPLY2);
    CHECK(ctx->mem[MSG2 + LN_TYPE] == NT_REPLYMSG);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == MSG2);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == 0);
    gil = FALSE;
    running = &caller;
}

/* A refusal leaves the whole program region and all native dispatch
   counters alone. The fixture fails at once if a port write hits the low
   guard. */
static void refused_sendpkt(struct M68KEmuContext *ctx, ULONG packet, ULONG target, ULONG reply)
{
    UBYTE before[MEM_SIZE];
    unsigned before_io = releases, before_logs = sendpkt_logs, before_signals = signals;
    unsigned before_native = native_sends, before_pins = pins, before_allocs = live_allocations;

    memcpy(before, ctx->mem, sizeof(before));
    send_dos_packet(ctx, packet, target, reply);
    CHECK(!memcmp(before, ctx->mem, sizeof(before)));
    CHECK(sendpkt_logs == before_logs + 1);
    CHECK(releases == before_io && signals == before_signals);
    CHECK(native_sends == before_native && pins == before_pins && live_allocations == before_allocs);
}

static void test_sendpkt_refusals(struct M68KEmuContext *ctx, ULONG file_port, ULONG token)
{
    /* odd, outside program memory, crossing its end, in the low area */
    const ULONG bad_packets[] = {PKT + 1, MEM_SIZE, MEM_SIZE - 4, 0xf0, 0x80};
    const ULONG bad_links[] = {0, MSG + 1, MEM_SIZE, MEM_SIZE - 4, PKT + 4, 0xf0};
    /* also the message, and a copy of a Task rather than of a MsgPort */
    const ULONG bad_ports[] = {0, TARGET + 1, MEM_SIZE, MEM_SIZE - 4, 0xf0, MSG, SIGNAL_TASK};
    const ULONG overlap_port = TARGET + M68K_SIZEOF_MSGPORT - 2;
    const ULONG overlap_preds[] = {REPLY, PKT + M68K_DP_RES1, MSG + 4};
    unsigned process_logs;

    make_packet(ctx, 0, ACTION_READ, token, BUFFER, 1);
    for (unsigned i = 0; i < sizeof(bad_packets) / sizeof(*bad_packets); i++)
        refused_sendpkt(ctx, bad_packets[i], file_port, REPLY);
    for (unsigned i = 0; i < sizeof(bad_links) / sizeof(*bad_links); i++)
    {
        m68k_write32(ctx, PKT + M68K_DP_LINK, bad_links[i]);
        refused_sendpkt(ctx, PKT, file_port, REPLY);
    }
    m68k_write32(ctx, PKT + M68K_DP_LINK, MSG);
    m68k_write32(ctx, MSG + 10, PKT + 2);
    refused_sendpkt(ctx, PKT, file_port, REPLY);
    m68k_write32(ctx, MSG + 10, PKT);
    for (unsigned i = 0; i < sizeof(bad_ports) / sizeof(*bad_ports); i++)
    {
        refused_sendpkt(ctx, PKT, bad_ports[i], REPLY);
        refused_sendpkt(ctx, PKT, file_port, bad_ports[i]);
    }
    /* a FileHandle port does not take replies */
    refused_sendpkt(ctx, PKT, file_port, file_port);
    /* native ports the program did not make, as copies and as a handle */
    refused_sendpkt(ctx, PKT, NATIVE_REPLY, REPLY);
    refused_sendpkt(ctx, PKT, USER_REPLY, REPLY);
    refused_sendpkt(ctx, PKT, m68k_bptr_out(ctx, (BPTR)&boot_fs), REPLY);
    refused_sendpkt(ctx, PKT, TARGET, SIGNAL_TASK);
    /* a process's pr_MsgPort, as reply port and as destination, with a
       log line of its own */
    process_logs = process_port_sendpkt_logs;
    refused_sendpkt(ctx, PKT, file_port, MAIN_PROC + M68K_PR_MSGPORT);
    refused_sendpkt(ctx, PKT, TARGET, MAIN_PROC + M68K_PR_MSGPORT);
    refused_sendpkt(ctx, PKT, MAIN_PROC + M68K_PR_MSGPORT, REPLY);
    CHECK(process_port_sendpkt_logs == process_logs + 3);
    /* a port that wakes a task outside the program */
    refused_sendpkt(ctx, PKT, TARGET, HANDLER_PORT);

    /* a port over the packet, and two ports partly over each other */
    init_program_port(ctx, PKT + 8);
    refused_sendpkt(ctx, PKT, PKT + 8, REPLY);
    refused_sendpkt(ctx, PKT, file_port, PKT + 8);
    make_packet(ctx, 0, ACTION_READ, token, BUFFER, 1);
    init_program_port(ctx, overlap_port);
    refused_sendpkt(ctx, PKT, TARGET, overlap_port);

    /* the destination's tail predecessor: not in memory, inside the reply
       port, the packet or the message, or not linked back to the list */
    m68k_write32(ctx, TARGET + MP_LIST + 8, 0);
    refused_sendpkt(ctx, PKT, TARGET, REPLY);
    for (unsigned i = 0; i < sizeof(overlap_preds) / sizeof(*overlap_preds); i++)
    {
        ULONG pred = overlap_preds[i];

        m68k_write32(ctx, TARGET + MP_LIST + 8, pred);
        m68k_write32(ctx, pred, TARGET + MP_LIST + 4);
        refused_sendpkt(ctx, PKT, TARGET, REPLY);
    }
    m68k_write32(ctx, TARGET + MP_LIST + 8, QUEUED);
    m68k_write32(ctx, QUEUED, 0);
    refused_sendpkt(ctx, PKT, TARGET, REPLY);
    init_program_port(ctx, TARGET);
    /* the reply port's tail predecessor inside the packet */
    m68k_write32(ctx, REPLY + MP_LIST + 8, PKT + M68K_DP_RES1);
    m68k_write32(ctx, PKT + M68K_DP_RES1, REPLY + MP_LIST + 4);
    refused_sendpkt(ctx, PKT, file_port, REPLY);
    init_program_port(ctx, REPLY);

    /* A well-formed packet or port still cannot use the library-base area. */
    memcpy(ctx->mem + 0x500, ctx->mem + PKT, M68K_SIZEOF_DOSPACKET);
    m68k_write32(ctx, MSG + 10, 0x500);
    refused_sendpkt(ctx, 0x500, file_port, REPLY);
    m68k_write32(ctx, MSG + 10, PKT);
    memcpy(ctx->mem + 0x600, ctx->mem + MSG, M68K_SIZEOF_MESSAGE);
    m68k_write32(ctx, PKT + M68K_DP_LINK, 0x600);
    refused_sendpkt(ctx, PKT, file_port, REPLY);
    m68k_write32(ctx, PKT + M68K_DP_LINK, MSG);
    init_program_port(ctx, 0x800);
    refused_sendpkt(ctx, PKT, 0x800, REPLY);
    refused_sendpkt(ctx, PKT, file_port, 0x800);
}

/* A packet to a port in program memory is queued there as PutMsg()
   queues it, behind a message already waiting. */
static void test_sendpkt_program_port(struct M68KEmuContext *ctx, ULONG reply)
{
    struct Registers cpu = { .a = {TARGET} };

    m68k_deliver(ctx, TARGET, QUEUED, NT_MESSAGE);
    unsigned before = signals;
    make_packet(ctx, 0, ACTION_READ, 0, BUFFER, 1);
    send_dos_packet(ctx, PKT, TARGET, reply);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == QUEUED);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == MSG);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == 0);
    CHECK(ctx->mem[MSG + LN_TYPE] == NT_MESSAGE && signals == before + 1);
    CHECK(m68k_read32(ctx, MSG + 10) == PKT);
    CHECK(m68k_read32(ctx, MSG + MN_REPLY) == reply);
    CHECK(m68k_read32(ctx, PKT + M68K_DP_PORT) == reply);
    CHECK(m68k_read32(ctx, PKT + M68K_DP_RES1) == 0x55555555);
    CHECK(m68k_read32(ctx, PKT + M68K_DP_RES2) == 0x55555555);
}

/* A packet to a native port that is the program's own travels in a
   carrier, and GetMsg() on the port hands back the program's own message.
   The receiving side then answers through the stored reply port with
   PutMsg(), as a handler of the program would. */
static void test_sendpkt_owned_port(struct M68KEmuContext *ctx, ULONG target,
                                    const struct MsgPort *native, ULONG reply)
{
    struct Registers cpu = { .a = {target} };
    struct Registers reply_cpu = { .a = {reply} };
    unsigned before = live_allocations;

    make_packet(ctx, 0, ACTION_READ, 0, BUFFER, 1);
    send_dos_packet(ctx, PKT, target, reply);
    CHECK(native->mp_MsgList.lh_Head && live_allocations == before + 1);
    if (native->mp_MsgList.lh_Head)
        CHECK(thunk_exec_WaitPort(ctx, &cpu) != 0);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == MSG);
    CHECK(thunk_exec_GetMsg(ctx, &cpu) == 0 && live_allocations == before);
    CHECK(ctx->mem[MSG + LN_TYPE] == NT_MESSAGE);
    CHECK(m68k_read32(ctx, PKT + M68K_DP_PORT) == reply);
    CHECK(m68k_read32(ctx, MSG + MN_REPLY) == reply);

    m68k_write32(ctx, PKT + M68K_DP_RES1, 1);
    m68k_write32(ctx, PKT + M68K_DP_RES2, 0);
    send_packet(ctx, m68k_read32(ctx, PKT + M68K_DP_PORT), MSG);
    CHECK(live_allocations == before + 1);
    CHECK(thunk_exec_GetMsg(ctx, &reply_cpu) == MSG);
    CHECK(thunk_exec_GetMsg(ctx, &reply_cpu) == 0 && live_allocations == before);
    CHECK(m68k_read32(ctx, PKT + M68K_DP_RES1) == 1);
}

/* A native packet with native ports goes to native SendPkt(); one with a
   port in program memory is refused. */
static void test_sendpkt_native(struct M68KEmuContext *ctx)
{
    ULONG packet = m68k_bptr_out(ctx, (BPTR)&native_pkt);
    ULONG target = m68k_bptr_out(ctx, (BPTR)&boot_fs);
    ULONG reply = m68k_bptr_out(ctx, (BPTR)&old_console);

    refused_sendpkt(ctx, packet, target, REPLY);
    refused_sendpkt(ctx, packet, TARGET, reply);
    send_dos_packet(ctx, packet, target, reply);
    CHECK(native_sends == 1 && pins == 2 && native_pkt.dp_Port == &old_console);
    CHECK(native_msg.mn_ReplyPort == &old_console);
    CHECK(GetMsg(&boot_fs) == &native_msg);
    m68k_bptr_drop(ctx, packet);
    m68k_bptr_drop(ctx, target);
    m68k_bptr_drop(ctx, reply);
}

static void run_packet(struct M68KEmuContext *ctx, enum PacketCase scenario,
                       enum M68KPacketStatus expected, unsigned waits, unsigned sleeps);
static void drop_reply(struct M68KTaskState *ts);

static void test_sendpkt_program_packet(struct M68KEmuContext *ctx)
{
    ULONG handle = open_file(ctx), addr = handle << 2;
    ULONG port = m68k_read32(ctx, addr + M68K_FH_TYPE);
    ULONG token = m68k_read32(ctx, addr + M68K_FH_ARG1);

    CHECK(port && token);
    ctx->low_guard = TRUE;
    ctx->shadow_map[0].m68k_addr = SIGNAL_TASK;
    ctx->shadow_map[0].native_ptr =
        (unsigned char *)&main_proc + offsetof(struct Process, pr_Task);
    ctx->shadow_map[1].m68k_addr = NATIVE_REPLY;
    ctx->shadow_map[1].native_ptr = &created_port;
    ctx->shadow_map[1].type = 193;
    ctx->shadow_map[2].m68k_addr = USER_REPLY;
    ctx->shadow_map[2].native_ptr = &user_port;
    ctx->shadow_map[2].type = 4;
    ctx->shadow_map[3].m68k_addr = OWNED_TARGET;
    ctx->shadow_map[3].native_ptr = &owned_port;
    ctx->shadow_map[3].type = 193;
    ctx->shadow_map[4].m68k_addr = TWIN_REPLY;
    ctx->shadow_map[4].native_ptr = &twin_port;
    ctx->shadow_map[4].type = SHADOW_PORT_TWIN;
    ctx->shadow_map[5].m68k_addr = TWIN_TARGET;
    ctx->shadow_map[5].native_ptr = &twin_target_port;
    ctx->shadow_map[5].type = SHADOW_PORT_TWIN;
    ctx->shadow_map[6].m68k_addr = MAIN_PROC + M68K_PR_MSGPORT;
    ctx->shadow_map[6].native_ptr =
        (unsigned char *)&main_proc + offsetof(struct Process, pr_MsgPort);
    ctx->shadow_map[6].type = 193;
    ctx->shadow_map[7].m68k_addr = HANDLER_PORT;
    ctx->shadow_map[7].native_ptr = &handler_proc_port;
    ctx->shadow_map[7].type = 193;
    ctx->num_shadows = 8;
    ctx->m68k_proc = MAIN_PROC;
    ctx->owned_ports[0] = &owned_port;
    ctx->num_owned_ports = 1;
    init_program_port(ctx, REPLY);
    init_program_port(ctx, TARGET);

    /* the reply reaches a port in program memory and the copies of native
       ports alike */
    memcpy(ctx->mem + BUFFER, "AROS", 4);
    file_sendpkt(ctx, port, REPLY, token, ACTION_WRITE, BUFFER, 4, 4, 0, TRUE);
    file_sendpkt(ctx, port, NATIVE_REPLY, token, ACTION_SEEK, 0, -1, 4, 0, TRUE);
    memset(ctx->mem + BUFFER, 0, 4);
    file_sendpkt(ctx, port, REPLY, token, ACTION_READ, BUFFER, 4, 4, 0, TRUE);
    CHECK(!memcmp(ctx->mem + BUFFER, "AROS", 4));
    file_sendpkt(ctx, port, USER_REPLY, token, ACTION_SEEK, (ULONG)-1, -1, -1, ERROR_SEEK_ERROR, TRUE);
    CHECK(writes == 1 && seeks == 2 && reads == 1);
    file_sendpkt(ctx, port, TWIN_REPLY, token, ACTION_SEEK, 0, 0, 4, 0, TRUE);
    /* a packet that does not name this handle is answered without I/O */
    file_sendpkt(ctx, port, REPLY, token + 1, ACTION_READ, BUFFER, 1, -1, ERROR_INVALID_LOCK, FALSE);
    CHECK(reads == 1);

    /* a second packet while the first one's I/O is in progress */
    current_ctx = ctx;
    current_port = port;
    current_token = token;
    init_program_port(ctx, REPLY2);
    ctx->mem[REPLY2 + MP_FLAGS] = PA_IGNORE;
    probe_sendpkt = TRUE;
    file_sendpkt(ctx, port, REPLY, token, ACTION_READ, BUFFER, 4, 0, 0, TRUE);
    probe_sendpkt = FALSE;
    current_ctx = NULL;
    CHECK(reads == 2);

    test_sendpkt_program_port(ctx, REPLY);
    test_sendpkt_program_port(ctx, NATIVE_REPLY);
    test_sendpkt_program_port(ctx, TWIN_REPLY);
    test_sendpkt_owned_port(ctx, OWNED_TARGET, &owned_port, NATIVE_REPLY);
    test_sendpkt_owned_port(ctx, TWIN_TARGET, &twin_target_port, TWIN_REPLY);
    test_sendpkt_refusals(ctx, port, token);
    test_sendpkt_native(ctx);

    /* A server sends file packets while the private reply is pending. */
    unsigned old_seeks = seeks;
    run_packet(ctx, PERIODS, M68K_PKT_REPLIED, 3, 3);
    CHECK(seeks == old_seeks);
    file_sendpkt(ctx, port, REPLY, token, ACTION_SEEK, 0, 0, position, 0, TRUE);
    CHECK(seeks == old_seeks + 1);
    drop_reply(&main_state);

    ctx->num_owned_ports = 0;
    ctx->num_shadows = 3;
    ctx->m68k_proc = 0;

    /* a packet for a handle closed meanwhile */
    make_packet(ctx, 0, ACTION_READ, token, BUFFER, 1);
    struct Registers close_regs = { .d = {0, handle} };
    CHECK(thunk_dos_Close(ctx, &close_regs) != DOSFALSE && !active_native);
    unsigned before = reads;
    SetIoErr(321);
    send_dos_packet(ctx, PKT, port, REPLY);
    expect_reply(ctx, port, REPLY, -1, ERROR_INVALID_LOCK);
    CHECK(reads == before && !ctx->files && ctx->files_closed);
    struct Registers reply_regs = { .a = {REPLY} };
    CHECK(thunk_exec_GetMsg(ctx, &reply_regs) == 0);
    CHECK(!boot_fs.mp_MsgList.lh_Head && !old_console.mp_MsgList.lh_Head);
    CHECK(!created_port.mp_MsgList.lh_Head && !user_port.mp_MsgList.lh_Head);
    CHECK(!owned_port.mp_MsgList.lh_Head && !twin_port.mp_MsgList.lh_Head);
    CHECK(!twin_target_port.mp_MsgList.lh_Head && !main_proc_port.mp_MsgList.lh_Head);
    CHECK(!handler_proc_port.mp_MsgList.lh_Head);
    CHECK(live_allocations == 2);  /* closed FileHandle record and handle table */
#include "sendpkt_cleanup.inc"
    CHECK(!ctx->files_closed && live_allocations == 0);
}

#endif

/* DOS packets belong to individual calls. Ports survive until task exit. */
static unsigned ports_live, ports_freed;
static ULONG TypeOfMem(APTR address)
{
    assert(address == &handler_proc_port);
    if (script->native)
    {
        SetIoErr(101);
    }
    return (script->scenario == BAD_MEMORY) ? 0 : MEMF_PUBLIC;
}

static APTR AllocDosObject(ULONG type, const struct TagItem *tags)
{
    assert(gil && type == DOS_STDPKT && !tags && !script->allocations);
    script->allocations++;
    if (script->scenario == NO_PACKET)
        return NULL;
    /* Make every omitted argument or result store visible at SendPkt. */
    if (script->native)
    {
        struct DosPacket *dp = &script->packet;
        dp->dp_Arg1 = dp->dp_Arg2 = dp->dp_Arg3 = -2;
        dp->dp_Arg4 = dp->dp_Arg5 = dp->dp_Arg6 = dp->dp_Arg7 = -2;
        dp->dp_Res1 = dp->dp_Res2 = -2;
    }
    script->packet.dp_Link = &script->carrier;
    script->carrier.mn_Node.ln_Name = (char *)&script->packet;
    return &script->packet;
}

static void FreeDosObject(ULONG type, APTR packet)
{
    assert(gil && type == DOS_STDPKT && packet == &script->packet && !script->frees);
    CHECK(script->collected == script->sends);
    if (script->native)
    {
        SetIoErr(102);
    }
    script->frees++;
    script->packet.dp_Res1 = script->packet.dp_Res2 = 0;
}

static APTR AllocMem(ULONG size, ULONG flags)
{
    assert(gil && size == sizeof(struct MsgPort) && flags == (MEMF_PUBLIC | MEMF_CLEAR));
    CHECK(!current_state->file_reply);
    script->ports++;
    if (script->scenario == NO_PORT)
        return NULL;
    ports_live++;
    return calloc(1, size);
}

static void NEWLIST(struct List *list)
{
    list->initialized = TRUE;
}

static void FreeMem(APTR port, ULONG size)
{
    struct MsgPort *p = port;

    assert(gil && ports_live && size == sizeof(*p));
    CHECK(p->mp_SigTask == running && !p->mp_MsgList.lh_Head && !p->mp_MsgList.following);
    CHECK((p == main_state.file_reply && !main_state.file_packet_out) ||
          (p == other_state.file_reply && !other_state.file_packet_out));
    ports_live--;
    ports_freed++;
    free(p);
}

static void packet_reply(void)
{
    struct DosPacket *dp = &script->packet;
    struct MsgPort *port = dp->dp_Port;

    assert(script->sends == 1 && !script->frees);
    CHECK((pinned != NULL) == script->pin);
    if (script->data && script->result > 0)
        memcpy((void *)dp->dp_Arg2, script->data, script->result);
    dp->dp_Res1 = script->native ? script->result : ((running == &caller) ? -7 : 13);
    dp->dp_Res2 = script->native ? script->error : (SIPTR)running;
    if (script->scenario != IMMEDIATE)
        dp->dp_Port = &handler_proc_port;
    PutMsg(port, dp->dp_Link);
}

static void handle_packet(struct DosPacket *dp, struct MsgPort *port, struct MsgPort *reply)
{
    assert(gil && dp == &script->packet && port == &handler_proc_port && !script->sends);
    CHECK(current_state->file_packet_out);
    script->reply = reply;
    assert(reply == current_state->file_reply && reply->mp_SigTask == running);
    CHECK(!other_state.file_reply || other_state.file_reply != main_state.file_reply);
    CHECK(reply->mp_Node.ln_Type == NT_MSGPORT && reply->mp_Flags == PA_SIGNAL);
    CHECK(reply->mp_SigBit == SIGB_M68KEMU && reply->mp_MsgList.initialized);
    CHECK(GetMsg(port) == &script->carrier && script->carrier.mn_ReplyPort == reply);
    CHECK(dp->dp_Port == reply);
    CHECK(dp->dp_Type == script->action);
    CHECK(dp->dp_Arg1 == script->args[0] && dp->dp_Arg2 == script->args[1] &&
          dp->dp_Arg3 == script->args[2]);
    CHECK(!dp->dp_Arg4 && !dp->dp_Arg5 && !dp->dp_Arg6 && !dp->dp_Arg7);
    CHECK(!dp->dp_Res1 && !dp->dp_Res2 && script->timers == 1);
    if (interactive && dp->dp_Type == ACTION_READ)
        break_task = dp->dp_Port->mp_SigTask;
    script->sends++;
    if (script->scenario == FOREIGN)
    {
        script->foreign.mn_Node.ln_Name = (char *)dp;
        PutMsg(reply, &script->foreign);
    }
    if (script->scenario == IMMEDIATE || script->scenario == FOREIGN)
        packet_reply();
}

static BOOL cia_wait_req(const struct M68KTaskState *ts)
{
    assert(ts == current_state);
    script->timers++;
    return ts->cia_req != NULL;
}

static ULONG M68KEmu_GetVBR(const void *cpu)
{
    assert(cpu == current_state->cur_cpu && (!script || script->native || cpu == running));
    return 0;
}
static UWORD M68KEmu_GetSR(const void *cpu)
{
    assert(cpu == current_state->cur_cpu && (!script || script->native || cpu == running));
    return caller_sr;
}
static ULONG m68k_chipset_wait_us(const struct M68KEmuContext *ctx, ULONG vbr, unsigned ipl)
{
    assert(ctx == script->ctx && !vbr && !ipl && gil);
    if (script->scenario == REMOVED || script->scenario == FAULT ||
        script->scenario == FOREIGN_WAKE)
        return 17000;
    if (script->scenario == TYPED_IN_SERVER)
        return 17000;
    return (script->scenario == PERIODS && script->periods < 2) ? 17000 : UINT32_MAX;
}

static void SendIO(struct IORequest *io)
{
    assert(gil && io == &current_state->cia_req->tr_node && !script->armed);
    CHECK(io->io_Command == TR_ADDREQUEST && !current_state->cia_req->tr_time.tv_secs);
    CHECK(current_state->cia_req->tr_time.tv_micro == 17000);
    script->armed = TRUE;
}

static void timer_reap(const struct IORequest *io, BOOL cancel)
{
    assert(cancel && io == &current_state->cia_req->tr_node && script->armed);
    CHECK(gil);
    script->armed = FALSE;
}

static void M68KEmu_ServiceWaitIRQs(const struct M68KEmuContext *ctx, const void *cpu)
{
    assert(gil && ctx == script->ctx && cpu == current_state->cur_cpu && !script->armed);
    if (!script->native)
        CHECK(cpu == running);
    CHECK(!ctx->faulted && !script->removed && !script->collected && !script->frees);
    /* The wake is serviced before the collector sees the foreign message. */
    if (script->scenario == FOREIGN_WAKE)
        CHECK(script->reply->mp_MsgList.lh_Head == &script->foreign);
    else
        CHECK(script->periods == script->irqs + 1 && !script->reply->mp_MsgList.lh_Head);
    CHECK(script->sends == 1 && *script->packet_out);
#ifdef TEST_SENDPKT
    if (active_native && !script->irqs)
    {
        const LONG actions[] = {ACTION_READ, ACTION_WRITE, ACTION_SEEK, ACTION_SET_FILE_SIZE};
        unsigned before = reads + writes + seeks + resizes;

        /* Native DOS would collect from the Process port, where a device
           reply of the program can be queued. */
        for (unsigned i = 0; i < sizeof(actions) / sizeof(*actions); i++)
        {
            file_sendpkt(script->ctx, current_port, REPLY, current_token,
                         actions[i], BUFFER, 4, -1, ERROR_OBJECT_IN_USE, FALSE);
            packet(script->ctx, current_port, REPLY, current_token,
                   actions[i], BUFFER, 4, -1, ERROR_OBJECT_IN_USE, FALSE);
        }
        CHECK(reads + writes + seeks + resizes == before);
        test_sendpkt_program_port(script->ctx, REPLY);
        CHECK(*script->packet_out && !script->collected && !script->reply->mp_MsgList.lh_Head);
    }
#endif
    script->irqs++;
    if (script->action == ACTION_READ)
        CHECK((pinned != NULL) == script->pin);
    /* The user ends the line while the interrupt handler runs. */
    if (script->scenario == TYPED_IN_SERVER)
        packet_reply();
}

static void m68k_gil_release_wait(struct M68KEmuContext *ctx)
{
    assert(ctx->chipset_waiters && !ctx->faulted && !script->removed);
    script->sleeps++;
    m68k_gil_release(ctx);
}

static ULONG SetSignal(ULONG value, ULONG mask)
{
    ULONG old = running->pending;

    assert(!value && mask == SIGF_M68KEMU);
    running->pending &= ~mask;
    return old;
}

static void peer_turn(struct PacketScript *s);
static void peer_after(struct PacketScript *s);
static ULONG Wait(ULONG mask)
{
    struct PacketScript *s = script;

    assert(mask == SIGF_M68KEMU && !s->frees &&
           s->waits < (s->scenario == SOFT_REPLIES ? 8 : 4));
    /* No other task may enter the program, as during a native call. */
    CHECK(gil && s->ctx->packet_held && current_state->file_packet_out);
    peer_turn(s);
    s->waits++;
    if ((s->scenario == REMOVED || s->scenario == FAULT) && s->waits == 1)
    {
        CHECK(s->armed);
        s->removed = s->scenario == REMOVED;
        s->ctx->faulted = s->scenario == FAULT;
        running->pending |= SIGF_M68KEMU;
    }
    else if (s->scenario == FOREIGN_WAKE && s->waits == 1)
    {
        CHECK(s->armed && s->ctx->chipset_waiters);
        PutMsg(s->reply, &s->foreign);
    }
    else if (s->armed)
    {
        if (s->scenario == PERIODS && !s->periods)
        {
            CHECK(!(running->pending & SIGBREAKF_CTRL_C));
            if (interactive && s->action == ACTION_READ)
                break_task->pending |= SIGBREAKF_CTRL_C;
            else
                running->pending |= SIGBREAKF_CTRL_C;
        }
        CHECK(s->periods == s->irqs);
        s->periods++;
        running->pending |= SIGF_M68KEMU;
    }
    else if (s->scenario == SOFT_REPLIES && !(running->pending & mask) && s->soft_calls < 3)
    {
        CHECK(!s->soft_due);
        s->soft_due = TRUE;
        running->pending |= SIGF_M68KEMU;
    }
    else if (!(running->pending & mask))
    {
        packet_reply();
        /* The reply is there, but the waiter has not run yet. */
        peer_turn(s);
        CHECK(!s->peer_ended || break_task != &peer);
    }
    assert(running->pending & mask);
    running->pending &= ~mask;
    return mask;
}

static void CloseDevice(const struct IORequest *io) { abort(); }
static void DeleteIORequest(const struct IORequest *io) { abort(); }
/* The interrupt of a finished device request, which it submits again */
static BOOL m68k_service_softints(const struct M68KEmuContext *ctx, const void *cpu)
{
    CHECK(gil && ctx->packet_held && current_state->file_packet_out);
    CHECK(cpu == current_state->cur_cpu && !script->armed);
    if (!script->soft_due)
        return FALSE;
    CHECK((pinned != NULL) == script->pin && !script->reply->mp_MsgList.lh_Head);
    script->soft_due = FALSE;
    script->soft_calls++;
    return TRUE;
}
#include "packet-wait.inc"

/* The packet tests use a borrowed timer double, released by each script. */
static void drop_reply(struct M68KTaskState *ts)
{
    unsigned before = ports_freed;
    struct Task *saved = running;
    assert(!ts->cia_req && ts->file_reply);
    running = ts->task;
    ULONG pending = running->pending & ~SIGF_M68KEMU;
    m68k_ts_timers_free(ts);
    CHECK(running->pending == pending);
    m68k_ts_timers_free(ts);
    CHECK(!ts->file_reply && ports_freed == before + 1);
    running = saved;
}

static void run_packet(struct M68KEmuContext *ctx, enum PacketCase scenario,
                       enum M68KPacketStatus expected, unsigned waits, unsigned sleeps)
{
    struct PacketScript s = { .scenario = scenario, .ctx = ctx, .removed = scenario == STOPPED,
        .action = ACTION_WAIT_CHAR, .args = {-23, 45, (SIPTR)INT64_MIN} };
    struct timerequest timer = {0};
    struct M68KPacketResult result;
    struct MsgPort *dest = (scenario == NULL_DEST) ? NULL : &handler_proc_port;
    struct M68KChipsetWaiter *outer = ctx->chipset_waiters;
    ULONG pending = SIGF_DOS | SIGBREAKF_CTRL_C | (1UL << 21);
    BOOL sent = expected == M68K_PKT_REPLIED;
    struct MsgPort *old_port = current_state->file_reply;

    script = &s;
    struct DosPacket previous = {0};
    if (scenario == OLD_REPLY)
    {
        /* A different carrier, with its own valid packet links, was
           queued while the port was idle. Only this call can complete. */
        previous.dp_Link = &s.foreign;
        previous.dp_Res1 = 999;
        s.foreign.mn_Node.ln_Name = (char *)&previous;
        assert(old_port && !old_port->mp_MsgList.lh_Head);
        old_port->mp_MsgList.lh_Head = &s.foreign;
    }
    s.packet_out = &current_state->file_packet_out;
    handler_proc_port.mp_Node.ln_Type = (scenario == BAD_TYPE) ? NT_MESSAGE : NT_MSGPORT;
    running->pending = pending | ((scenario == STALE_WAKE) ? SIGF_M68KEMU : 0);
    if (scenario == PERIODS)
        running->pending &= ~SIGBREAKF_CTRL_C;
    running->ioerr = IOERR_SEED;
    current_state->cur_cpu = running;
    current_state->cia_req = (scenario == NO_TIMER) ? NULL : &timer;
    blitter_resumes = 0;
    CHECK(m68k_file_packet(ctx, dest, s.action, s.args[0], s.args[1], s.args[2], &result) == expected);
    CHECK(blitter_resumes == (unsigned)sent);
    CHECK(gil && !gil_nested && !ctx->packet_held);
    CHECK(ctx->chipset_waiters == outer && !s.armed && IoErr() == IOERR_SEED);
    CHECK((running->pending & ~SIGF_M68KEMU) == pending);
    CHECK(s.allocations == (unsigned)(sent || scenario == NO_PACKET || scenario == NO_PORT));
    CHECK(s.ports == (unsigned)(!old_port && (sent || scenario == NO_PORT)));
    CHECK(!old_port || current_state->file_reply == old_port);
    CHECK(s.sends == (unsigned)sent && s.collected == s.sends);
    CHECK(s.frees == s.sends + (scenario == NO_PORT));
    CHECK(s.waits == waits && s.sleeps == sleeps);
    CHECK(ctx->faulted == (scenario == FAULT));
    CHECK(s.removed == (scenario == REMOVED || scenario == STOPPED));
    CHECK(s.periods == ((scenario == PERIODS) ? 2u : 0u));
    CHECK(s.irqs == s.periods + (scenario == FOREIGN_WAKE));
    BOOL foreign = scenario == FOREIGN || scenario == FOREIGN_WAKE || scenario == OLD_REPLY;
    CHECK(result.protocol_error == (foreign ? &s.foreign : NULL));
    CHECK(result.no_timer == (scenario == NO_TIMER));
    if (sent)
    {
        CHECK(s.marked_at_reply && !current_state->file_packet_out);
        CHECK(result.res1 == ((running == &caller) ? -7 : 13));
        CHECK(result.res2 == (SIPTR)running);
    }
    current_state->cia_req = NULL;
    current_state->cur_cpu = NULL;
    ctx->faulted = FALSE;
    script = NULL;
}

/* A second task sends through a port of its own once the first wait ended. */
static void peer_packet(struct M68KEmuContext *ctx)
{
    running = &peer;
    current_state = &other_state;
    run_packet(ctx, IMMEDIATE, M68K_PKT_REPLIED, 0, 0);
    current_state = &main_state;
    running = &caller;
}

/* A program that polls every signal must not see or clear the bridge's own */
static void test_check_signal(struct M68KEmuContext *ctx)
{
    const ULONG own = SIGBREAKF_CTRL_C | (1UL << 21);
    struct Registers cpu = { .d = {0, ~0U} };

    running->pending = SIGF_M68KEMU | own;
    CHECK(thunk_dos_CheckSignal_m(ctx, &cpu) == own && running->pending == SIGF_M68KEMU);
    running->pending |= own;
    cpu.d[1] = SIGF_M68KEMU | SIGBREAKF_CTRL_C;
    CHECK(thunk_dos_CheckSignal_m(ctx, &cpu) == SIGBREAKF_CTRL_C);
    CHECK(running->pending == (SIGF_M68KEMU | (1UL << 21)));
    running->pending = 0;
}

static void test_private_packets(struct M68KEmuContext *ctx)
{
    struct WBStartup startup = {0};
    struct Message next = {0};
    struct List *fifo = &main_proc_port.mp_MsgList;

    assert(!fifo->lh_Head);
    fifo->lh_Head = &startup.msg;
    fifo->following = &next;
    run_packet(ctx, IMMEDIATE, M68K_PKT_REPLIED, 0, 0);
    run_packet(ctx, PERIODS, M68K_PKT_REPLIED, 3, 3);
    run_packet(ctx, DELAYED, M68K_PKT_REPLIED, 1, 1);
    peer_packet(ctx);
    run_packet(ctx, FOREIGN, M68K_PKT_REPLIED, 0, 0);
    run_packet(ctx, FOREIGN_WAKE, M68K_PKT_REPLIED, 2, 1);
    run_packet(ctx, STALE_WAKE, M68K_PKT_REPLIED, 2, 2);
    run_packet(ctx, REMOVED, M68K_PKT_REPLIED, 2, 1);
    run_packet(ctx, FAULT, M68K_PKT_REPLIED, 2, 1);
    run_packet(ctx, OLD_REPLY, M68K_PKT_REPLIED, 1, 0);
    run_packet(ctx, NO_TIMER, M68K_PKT_REPLIED, 1, 0);
    run_packet(ctx, NO_PACKET, M68K_PKT_NO_PACKET, 0, 0);
    drop_reply(&main_state);
    run_packet(ctx, NO_PORT, M68K_PKT_NO_PORT, 0, 0);
    CHECK(!main_state.file_reply);
    run_packet(ctx, IMMEDIATE, M68K_PKT_REPLIED, 0, 0);
    run_packet(ctx, BAD_MEMORY, M68K_PKT_BAD_DEST, 0, 0);
    run_packet(ctx, BAD_TYPE, M68K_PKT_BAD_DEST, 0, 0);
    run_packet(ctx, NULL_DEST, M68K_PKT_BAD_DEST, 0, 0);
    run_packet(ctx, STOPPED, M68K_PKT_STOPPED, 0, 0);
    drop_reply(&main_state);
    drop_reply(&other_state);
    CHECK(!ports_live);
    CHECK(fifo->lh_Head == &startup.msg && fifo->following == &next);
    fifo->lh_Head = fifo->following = NULL;
}

/* Use the installed manual entry with real packet preparation and collection.
   The native doubles change IoErr during preparation and cleanup. */
static void run_char(struct M68KEmuContext *ctx, ULONG handle, BPTR native,
                     enum PacketCase scenario, enum PeerCall peer_call,
                     LONG timeout, SIPTR result, SIPTR error)
{
    struct Registers cpu = { .d = {0, handle, (ULONG)timeout, 0xdeadbeef} };
    struct PacketScript s = { .ctx = ctx, .scenario = scenario, .native = native,
        .handle = handle, .timeout = timeout, .result = result, .error = error,
        .packet_out = &current_state->file_packet_out, .removed = scenario == STOPPED,
        .peer_call = peer_call,
        .action = ACTION_WAIT_CHAR, .args = {timeout, 0, 0},
    };
    struct M68KChipsetWaiter *waiters = ctx->chipset_waiters;
    struct timerequest timer = {0};
    ULONG pending = SIGF_DOS | SIGBREAKF_CTRL_C | (1UL << 21);
    BOOL sent = scenario != BAD_MEMORY && scenario != BAD_TYPE && scenario != NO_PACKET &&
                scenario != STOPPED;
    SIPTR seed = (SIPTR)UINT64_C(0x1234567800000141);
    LONG old_position = position;
    unsigned old_reads = reads;
    unsigned old_timer_logs = timer_logs, old_protocol_logs = protocol_logs;
    unsigned old_bad_ports = bad_port_logs, old_closes = closes;
    BOOL warned = ctx->packet_timer_said;
    UBYTE saved[sizeof(contents)];

    memcpy(saved, contents, sizeof(saved));
    script = &s;
    handler_proc_port.mp_Node.ln_Type = scenario == BAD_TYPE ? NT_MESSAGE : NT_MSGPORT;
    current_state->cur_cpu = &cpu;
    current_state->cia_req = scenario == NO_TIMER ? NULL : &timer;
    running->pending = scenario == PERIODS ? pending & ~SIGBREAKF_CTRL_C : pending;
    SetIoErr(seed);
    CHECK(thunk_dos_WaitForChar_m(ctx, &cpu) == (IPTR)(LONG)result);
    CHECK(IoErr() == (sent ? error : seed));
    CHECK(cpu.d[1] == handle && cpu.d[2] == (ULONG)timeout && cpu.d[3] == 0xdeadbeef);
    CHECK(position == old_position && reads == old_reads && !memcmp(saved, contents, sizeof(saved)));
    CHECK(gil && ctx->chipset_waiters == waiters);
    CHECK(!current_state->file_packet_out);
    CHECK(bad_port_logs == old_bad_ports + (scenario == BAD_TYPE || scenario == BAD_MEMORY));
    CHECK(closes == old_closes && !s.peer_done);
    CHECK((running->pending & ~SIGF_M68KEMU) == pending);
    CHECK(s.sends == (unsigned)sent && s.collected == s.sends && s.frees == s.sends);
    CHECK(s.allocations == (unsigned)(sent || scenario == NO_PACKET));
    CHECK(!sent || current_state->file_reply == s.reply);
    CHECK(s.marked_at_reply == sent);
    CHECK(timer_logs == old_timer_logs + (scenario == NO_TIMER && !warned));
    CHECK(protocol_logs == old_protocol_logs + (scenario == FOREIGN));
    if (scenario == PERIODS)
        CHECK(s.irqs == 2 && s.sleeps == 3 && s.waits == 3);
    if (scenario == DELAYED)
        CHECK(s.waits == 1 && s.sleeps == 1);
    if (scenario == NO_TIMER)
        CHECK(s.waits == 1 && !s.sleeps && !s.irqs);
    if (scenario == FAULT || scenario == REMOVED)
        CHECK(s.waits == 2 && s.sleeps == 1 && !s.irqs);
    CHECK(ctx->faulted == (scenario == FAULT));
    ctx->faulted = FALSE;
    current_state->cia_req = NULL;
    current_state->cur_cpu = NULL;
    script = NULL;
    peer_after(&s);
}

/* The caller goes on until it gives the lock away. */
static void peer_after(struct PacketScript *s)
{
    if (s->peer_call == PEER_IDLE)
        return;
    m68k_gil_release(s->ctx);
    peer_turn(s);
    CHECK(s->peer_done);
    m68k_gil_obtain(s->ctx);
}

static void run_read(struct M68KEmuContext *ctx, ULONG handle, BPTR native, ULONG addr, LONG length,
                     enum PacketCase scenario, enum PeerCall peer_call,
                     const char *data, SIPTR result, SIPTR error);

/* The second task has been asking for the lock since the call began. */
static void peer_turn(struct PacketScript *s)
{
    struct M68KEmuContext *ctx = s->ctx;
    struct PacketScript *waiting = script;
    struct Registers cpu = { .d = {0, s->handle, NAME, 1} };

    if (gil || s->peer_call == PEER_IDLE || s->peer_done)
        return;
    s->peer_done = TRUE;
    running = &peer;
    current_state = &other_state;
    m68k_gil_obtain(ctx);
    ctx->gil.owner = running;
    switch (s->peer_call)
    {
    case PEER_WRITES_AND_ENDS:
        position = 0;
        CHECK(thunk_dos_Write(ctx, &cpu) == 1 && last_file == s->native);
        s->peer_ended = TRUE;
        break;
    case PEER_CLOSES:
        CHECK(thunk_dos_Close(ctx, &cpu) && last_file == s->native);
        break;
    case PEER_WAITS:
        run_char(ctx, s->handle, s->native, IMMEDIATE, PEER_IDLE, 1000, DOSTRUE, 0);
        drop_reply(&other_state);
        break;
    case PEER_READS_SAME:
        CHECK(!pinned);
        run_read(ctx, s->handle, s->native, STACK + 8, 4, IMMEDIATE, PEER_IDLE, "q\n", 2, 0);
        drop_reply(&other_state);
        break;
    default:
        /* Blocks in DOS with the lock: a waiter could not collect its reply. */
        CHECK(!waiting);
        m68k_bptr_drop(ctx, m68k_bptr_out(ctx, legacy));    /* was a lock before */
        cpu.d[1] = m68k_bptr_out(ctx, legacy);
        position = 0;
        BOOL armed = source_armed;
        source_armed = FALSE;
        CHECK(thunk_dos_Read(ctx, &cpu) == 1 && last_file == legacy);
        source_armed = armed;
        break;
    }
    script = waiting;
    m68k_gil_release(ctx);
    current_state = &main_state;
    ctx->gil.owner = running = &caller;
}

static void native_char(struct M68KEmuContext *ctx, struct Registers *cpu, BPTR native, LONG value)
{
    struct WaitControl dos = {native, INT32_MIN, value, IOERR_SEED, 0};
    unsigned before = native_sends;

    control = &dos;
    cpu->d[2] = (ULONG)INT32_MIN;
    SetIoErr(IOERR_SEED);
    CHECK((LONG)thunk_dos_WaitForChar_m(ctx, cpu) == value && IoErr() == IOERR_SEED);
    CHECK(dos.calls == 1 && before == native_sends);
    control = NULL;
}

static void test_wait_char(struct M68KEmuContext *ctx)
{
    struct Registers cpu = {0};
    struct WBStartup startup = {0};
    struct Message next = {0};
    struct FileHandle borrowed = { &handler_proc_port, 31 };
    struct FileHandle nil = {0};
    ULONG file = open_file(ctx), alias = m68k_bptr_out(ctx, opened);
    ULONG port = m68k_read32(ctx, (file << 2) + M68K_FH_TYPE);
    ULONG input, output;

    CHECK(file && alias >= M68KEMU_HANDLE_BASE);
    CHECK(main_state.task == &caller && main_state.running && main_state.process);
    CHECK(other_state.task == &peer && other_state.running && other_state.process);
    ctx->emu_task = &caller;
    ctx->running = TRUE;
    ctx->gil.owner = &caller;
    ctx->gil.depth = 1;
    caller.tc_Node.ln_Type = peer.tc_Node.ln_Type = NT_PROCESS;
    caller.tc_Node.ln_Name = "reader";
    main_proc_port.mp_Node.ln_Type = peer_proc_port.mp_Node.ln_Type = NT_MSGPORT;
    main_proc_port.mp_SigBit = peer_proc_port.mp_SigBit = SIGB_DOS;
    main_proc_port.mp_MsgList.lh_Head = &startup.msg;
    main_proc_port.mp_MsgList.following = &next;
    opened_fh.fh_Type = &handler_proc_port;
    memcpy(contents, "untouched", 9);
    position = 0;
    file_size = 9;
    handler_proc_port.mp_Node.ln_Type = NT_MSGPORT;
    /* A noninteractive stream always takes the blocking path. */
    main_state.cur_cpu = &cpu;
    cpu.d[1] = file;
    interactive = FALSE;
    native_char(ctx, &cpu, opened, 3);
    source_armed = TRUE;
    native_char(ctx, &cpu, opened, 3);
    source_armed = FALSE;
    CHECK(!main_state.file_reply);
    interactive = TRUE;
    struct PacketScript no_port = { .ctx = ctx, .scenario = NO_PORT, .native = opened };
    script = &no_port;
    native_char(ctx, &cpu, opened, 3);
    CHECK(no_port.ports == 1 && no_port.allocations == 1 && no_port.frees == 1 &&
          !no_port.sends && !main_state.file_reply);
    script = NULL;
    run_char(ctx, file, opened, IMMEDIATE, PEER_IDLE, 0, (SIPTR)UINT64_C(0x100000007),
             (SIPTR)UINT64_C(0x100000058));
    struct MsgPort *reused = main_state.file_reply;
    run_char(ctx, file, opened, IMMEDIATE, PEER_IDLE, 0, DOSFALSE, 0);
    CHECK(reused && main_state.file_reply == reused);
    run_char(ctx, alias, opened, IMMEDIATE, PEER_IDLE, INT32_MIN, DOSTRUE, 0);
    run_char(ctx, file, opened, PERIODS, PEER_IDLE, 25000, DOSFALSE, 0);
    /* PIPE: reports interactive but has no ACTION_WAIT_CHAR case.
       Compare its reply with the same handle on the native fallback
       (no bound CPU after run_char). Neither path may retry. */
    CHECK(IsInteractive(opened));
    run_char(ctx, file, opened, IMMEDIATE, PEER_IDLE, 1, DOSFALSE, ERROR_ACTION_NOT_KNOWN);
    check_direct_wait(ctx, file, opened, 1, DOSFALSE, ERROR_ACTION_NOT_KNOWN);
    run_char(ctx, file, opened, NO_TIMER, PEER_IDLE, 11, -7, 91);
    run_char(ctx, file, opened, NO_TIMER, PEER_IDLE, 11, -7, 91);
    run_char(ctx, file, opened, FOREIGN, PEER_IDLE, 11, 6, 94);
    run_char(ctx, file, opened, FAULT, PEER_IDLE, 12, 0, 92);
    run_char(ctx, file, opened, REMOVED, PEER_IDLE, 13, 0, 93);
    run_char(ctx, file, opened, STOPPED, PEER_IDLE, 14, 0, 0);
    run_char(ctx, file, opened, BAD_TYPE, PEER_IDLE, 15, 0, 0);
    run_char(ctx, file, opened, BAD_MEMORY, PEER_IDLE, 16, 0, 0);
    run_char(ctx, file, opened, NO_PACKET, PEER_IDLE, 17, 0, 0);

    main_state.cur_cpu = &cpu;
    cpu.d[1] = file;
    main_proc.pr_PktWait = &next;
    native_char(ctx, &cpu, opened, 3);
    CHECK(main_proc.pr_PktWait == &next);
    main_proc.pr_PktWait = NULL;
    main_proc_port.mp_SigTask = &peer;
    native_char(ctx, &cpu, opened, 3);
    main_proc_port.mp_SigTask = &caller;
    main_proc_port.mp_Flags = PA_IGNORE;
    native_char(ctx, &cpu, opened, 3);
    main_proc_port.mp_Flags = PA_SIGNAL;
    main_proc_port.mp_SigBit = SIGB_M68KEMU;
    native_char(ctx, &cpu, opened, 3);
    main_proc_port.mp_SigBit = SIGB_DOS;
    caller.tc_Node.ln_Type = NT_TASK;
    native_char(ctx, &cpu, opened, 3);
    caller.tc_Node.ln_Type = NT_PROCESS;
    main_state.exec_task = TRUE;
    native_char(ctx, &cpu, opened, 3);
    main_state.exec_task = FALSE;
    main_state.process = FALSE;
    native_char(ctx, &cpu, opened, 3);
    main_state.process = TRUE;
    main_state.task = &peer;
    native_char(ctx, &cpu, opened, 3);
    main_state.task = &caller;
    main_proc_port.mp_Node.ln_Type = NT_MESSAGE;
    native_char(ctx, &cpu, opened, 3);
    main_proc_port.mp_Node.ln_Type = NT_MSGPORT;
    ctx->gil.depth = 2;
    native_char(ctx, &cpu, opened, 3);
    ctx->gil.depth = 1;
    ctx->gil.owner = &peer;
    native_char(ctx, &cpu, opened, 3);
    ctx->gil.owner = &caller;
    peer_busy = TRUE;
    native_char(ctx, &cpu, opened, 3);
    peer_busy = FALSE;
    ctx->chipset.irq_active = 1U << 3;
    ctx->chipset.irq[3].owner = &caller;
    native_char(ctx, &cpu, opened, 3);
    ctx->chipset.irq[3].owner = &peer;
    run_char(ctx, file, opened, IMMEDIATE, PEER_IDLE, 10, DOSTRUE, 71);
    ctx->chipset.irq_active = 0;
    ctx->chipset.irq[3].owner = NULL;
    /* The handler of a device reply cannot hold the private packet wait. */
    struct M68KSoftOwner soft = { NULL, &caller };
    ctx->chipset.soft_owners = &soft;
    native_char(ctx, &cpu, opened, 3);
    soft.task = &peer;
    run_char(ctx, file, opened, IMMEDIATE, PEER_IDLE, 10, DOSTRUE, 71);
    ctx->chipset.soft_owners = NULL;
    main_state.cur_cpu = &cpu;
    main_state.nest_depth = 1;
    native_char(ctx, &cpu, opened, 3);
    main_state.nest_depth = 0;
    main_state.cause_depth = 1;
    native_char(ctx, &cpu, opened, 3);
    main_state.cause_depth = 0;
    main_state.cur_cpu = NULL;
    native_char(ctx, &cpu, opened, 3);
    main_state.cur_cpu = &cpu;
    /* A stopped caller must take neither route. */
    SetIoErr(IOERR_SEED);
    ctx->running = FALSE;
    CHECK(thunk_dos_WaitForChar_m(ctx, &cpu) == DOSFALSE && IoErr() == IOERR_SEED);
    ctx->running = TRUE;
    ctx->faulted = TRUE;
    CHECK(thunk_dos_WaitForChar_m(ctx, &cpu) == DOSFALSE && IoErr() == IOERR_SEED);
    ctx->faulted = FALSE;
    main_state.running = FALSE;
    CHECK(thunk_dos_WaitForChar_m(ctx, &cpu) == DOSFALSE && IoErr() == IOERR_SEED);
    main_state.running = TRUE;
    main_state.file_packet_out = TRUE;
    CHECK(thunk_dos_WaitForChar_m(ctx, &cpu) == DOSFALSE && IoErr() == IOERR_SEED);
    main_state.file_packet_out = FALSE;
    cpu.d[1] = m68k_bptr_out(ctx, MKBADDR(&borrowed));
    native_char(ctx, &cpu, MKBADDR(&borrowed), 3);
    main_proc.pr_CIS = MKBADDR(&borrowed);
    main_proc.pr_COS = MKBADDR(&nil);
    input = thunk_dos_Input(ctx, &cpu);
    output = thunk_dos_Output(ctx, &cpu);
    CHECK(input == cpu.d[1]);
    cpu.d[1] = output;
    native_char(ctx, &cpu, MKBADDR(&nil), TRUE);
    main_proc.pr_CIS = BNULL;
    main_proc.pr_COS = MKBADDR(&borrowed);
    run_char(ctx, thunk_dos_Output(ctx, &cpu), MKBADDR(&borrowed), IMMEDIATE, PEER_IDLE, 0, 1, 0);
    main_proc.pr_COS = BNULL;
    m68k_bptr_drop(ctx, input);
    m68k_bptr_drop(ctx, output);
    break_task = &caller;
    run_char(ctx, file, opened, DELAYED, PEER_WRITES_AND_ENDS, INT32_MAX, DOSFALSE, 0);
    run_char(ctx, file, opened, DELAYED, PEER_READS, 50000, DOSFALSE, 0);
    run_char(ctx, file, opened, DELAYED, PEER_WAITS, 50000, DOSTRUE, 0);
    run_char(ctx, file, opened, DELAYED, PEER_CLOSES, INT32_MAX, DOSFALSE, 0);
    CHECK(!active_native && !m68k_bptr_in(ctx, alias));
    CHECK(m68k_fh_port(ctx, port) && !m68k_port_in(ctx, port));
    CHECK(main_proc_port.mp_MsgList.lh_Head == &startup.msg &&
          main_proc_port.mp_MsgList.following == &next && !main_proc.pr_PktWait);
    main_proc_port.mp_MsgList.lh_Head = main_proc_port.mp_MsgList.following = NULL;
    opened_fh.fh_Type = &console_port;
    drop_reply(&main_state);
}

/* The installed Read entry with real packet preparation and collection */
static void run_read(struct M68KEmuContext *ctx, ULONG handle, BPTR native, ULONG addr, LONG length,
                     enum PacketCase scenario, enum PeerCall peer_call,
                     const char *data, SIPTR result, SIPTR error)
{
    struct Registers cpu = { .d = {0, handle, addr, (ULONG)length} };
    struct FileHandle *fh = BADDR(native);
    BOOL sent = scenario != BAD_MEMORY && scenario != BAD_TYPE && scenario != NO_PACKET &&
                scenario != STOPPED;
    struct PacketScript s = { .ctx = ctx, .scenario = scenario, .native = native, .handle = handle,
        .result = result, .error = error, .packet_out = &current_state->file_packet_out,
        .removed = scenario == STOPPED, .action = ACTION_READ,
        .args = {fh->fh_Arg1, (SIPTR)(ctx->mem + addr), length}, .data = data,
        .pin = length && addr < STACK, .peer_call = peer_call,
    };
    struct M68KChipsetWaiter *waiters = ctx->chipset_waiters;
    struct timerequest timer = {0};
    ULONG pending = SIGF_DOS | SIGBREAKF_CTRL_C | (1UL << 21);
    SIPTR seed = (SIPTR)UINT64_C(0x1234567800000141);
    unsigned old_reads = reads, old_closes = closes, old_updates = window_updates;
    unsigned old_bad_ports = bad_port_logs, old_protocol_logs = protocol_logs;
    UBYTE expected[BLOCK_SIZE + 2];

    memset(ctx->mem + addr - 1, 0xa5, sizeof(expected));
    memset(expected, 0xa5, sizeof(expected));
    if (sent && data && result > 0)
        memcpy(expected + 1, data, result);
    script = &s;
    handler_proc_port.mp_Node.ln_Type = scenario == BAD_TYPE ? NT_MESSAGE : NT_MSGPORT;
    current_state->cur_cpu = &cpu;
    current_state->cia_req = scenario == NO_TIMER ? NULL : &timer;
    running->pending = scenario == PERIODS ? pending & ~SIGBREAKF_CTRL_C : pending;
    SetIoErr(seed);
    CHECK(thunk_dos_Read(ctx, &cpu) == (IPTR)(LONG)result);
    CHECK(IoErr() == (sent ? error : seed));
    CHECK(!memcmp(ctx->mem + addr - 1, expected, sizeof(expected)));
    CHECK(cpu.d[1] == handle && cpu.d[2] == addr && cpu.d[3] == (ULONG)length);
    CHECK(gil && !pinned && ctx->chipset_waiters == waiters && !current_state->file_packet_out);
    CHECK(s.sends == (unsigned)sent && s.collected == s.sends && s.frees == s.sends);
    CHECK(s.marked_at_reply == sent && (!sent || current_state->file_reply == s.reply));
    CHECK((running->pending & ~SIGF_M68KEMU) == pending);
    CHECK(reads == old_reads && window_updates == old_updates + (scenario != STOPPED));
    CHECK(closes == old_closes && !s.peer_done);
    CHECK(bad_port_logs == old_bad_ports + (scenario == BAD_TYPE || scenario == BAD_MEMORY));
    CHECK(protocol_logs == old_protocol_logs + (scenario == FOREIGN));
    if (scenario == PERIODS)
        CHECK(s.irqs == 2 && s.sleeps == 3 && s.waits == 3);
    if (scenario == DELAYED)
        CHECK(s.waits == 1 && s.sleeps == 1);
    if (scenario == SOFT_REPLIES)
        CHECK(s.soft_calls == 3 && !s.soft_due && !s.irqs);
    if (scenario == TYPED_IN_SERVER)
        CHECK(s.waits == 1 && s.sleeps == 1 && s.irqs == 1);
    if (scenario == NO_TIMER)
        CHECK(s.waits == 1 && !s.sleeps && !s.irqs);
    if (scenario == FAULT || scenario == REMOVED)
        CHECK(s.waits == 2 && s.sleeps == 1 && !s.irqs);
    CHECK(ctx->faulted == (scenario == FAULT));
    ctx->faulted = FALSE;
    current_state->cia_req = NULL;
    current_state->cur_cpu = NULL;
    script = NULL;
    peer_after(&s);
}

/* DOS itself reads, with the program lock held */
static void native_read(struct M68KEmuContext *ctx, ULONG handle, BPTR native, ULONG addr, LONG length)
{
    struct Registers cpu = { .d = {0, handle, addr, (ULONG)length} };
    struct WaitControl dos = {native, length, -9, 57, 0};
    unsigned before = native_sends;

    main_state.cur_cpu = &cpu;
    control = &dos;
    SetIoErr(IOERR_SEED);
    CHECK((LONG)thunk_dos_Read(ctx, &cpu) == -9 && IoErr() == 57);
    CHECK(dos.calls == 1 && native_sends == before && gil && !pinned);
    control = NULL;
    main_state.cur_cpu = NULL;
}

static void refused_read(struct M68KEmuContext *ctx, ULONG handle, ULONG addr)
{
    struct Registers cpu = { .d = {0, handle, addr, 4} };
    unsigned before = native_sends, old_reads = reads;

    main_state.cur_cpu = &cpu;
    SetIoErr(IOERR_SEED);
    CHECK((LONG)thunk_dos_Read(ctx, &cpu) == -1 && IoErr() == IOERR_SEED);
    CHECK(native_sends == before && reads == old_reads && !pinned);
    main_state.cur_cpu = NULL;
}

/* A console sends CTRL-C to the task whose read it saw last. That must be the
   task that waits, whoever used the console before and whatever another task
   tries during the read. CTRL-C does not end the read: the line does. */
static void console_reads(struct M68KEmuContext *ctx, ULONG file)
{
    const ULONG stack = STACK + 1, heap = BLOCK + 1;

    interactive = TRUE;
    CHECK(IsInteractive(opened));
    break_task = &peer;
    run_read(ctx, file, opened, heap, 4, PERIODS, PEER_IDLE, "go\n", 3, 0);
    CHECK(break_task == &caller);
    run_read(ctx, file, opened, stack, 4, PERIODS, PEER_IDLE, "go\n", 3, 0);
    /* Each line reaches the program once, also one typed in the handler. */
    run_read(ctx, file, opened, heap, 4, TYPED_IN_SERVER, PEER_IDLE, "one\n", 4, 0);
    run_read(ctx, file, opened, stack, 4, TYPED_IN_SERVER, PEER_IDLE, "two\n", 4, 0);
    run_read(ctx, file, opened, heap, 4, IMMEDIATE, PEER_IDLE, NULL, 0, 0);
    break_task = &peer;
    run_read(ctx, file, opened, heap, 4, DELAYED, PEER_WRITES_AND_ENDS, "go\n", 3, 0);
    run_read(ctx, file, opened, heap, 4, DELAYED, PEER_READS_SAME, "go\n", 3, 0);
    run_read(ctx, file, opened, heap, 4, FAULT, PEER_IDLE, "go\n", 3, 0);
    run_read(ctx, file, opened, heap, 4, REMOVED, PEER_IDLE, "go\n", 3, 0);
    drop_reply(&main_state);
    interactive = FALSE;
}

/* Music fed by the interrupt of its own device replies, with no chipset
   interrupt armed */
static void soft_reads(struct M68KEmuContext *ctx, ULONG file)
{
    soft_expected = TRUE;
    for (unsigned console = 0; console < 2; console++)
    {
        interactive = console;
        run_read(ctx, file, opened, BLOCK + 1, 4, SOFT_REPLIES, PEER_IDLE, "go\n", 3, 0);
        run_read(ctx, file, opened, STACK + 1, 4, SOFT_REPLIES, PEER_IDLE, "go\n", 3, 0);
        /* None can run before the caller lowers its level or calls Enable(). */
        caller_sr = 0x0100;
        native_read(ctx, file, opened, BLOCK, 4);
        caller_sr = 0;
        ctx->disable = 1;
        native_read(ctx, file, opened, BLOCK, 4);
        ctx->disable = 0;
    }
    interactive = soft_expected = FALSE;
}

static void test_read(struct M68KEmuContext *ctx)
{
    struct FileHandle nil = {0};
    ULONG file = open_file(ctx), alias = m68k_bptr_out(ctx, opened);
    ULONG empty = m68k_bptr_out(ctx, MKBADDR(&nil));

    opened_fh.fh_Type = &handler_proc_port;
    ctx->stack_bottom = STACK;
    ctx->stack_top = STACK + STACK_SIZE;

    /* A file takes the packet while an interrupt handler is armed. */
    interactive = FALSE;
    source_armed = TRUE;
    run_read(ctx, file, opened, BLOCK, BLOCK_SIZE, IMMEDIATE, PEER_IDLE, "ok\n", 3, (SIPTR)UINT64_C(0x100000058));
    run_read(ctx, alias, opened, BLOCK + 5, 4, PERIODS, PEER_IDLE, "line", 4, 0);
    run_read(ctx, file, opened, STACK + 1, 4, PERIODS, PEER_IDLE, "\x9b" "A", 2, 0);
    run_read(ctx, file, opened, BLOCK + 1, 0, IMMEDIATE, PEER_IDLE, NULL, 0, 0);
    run_read(ctx, file, opened, BLOCK + 1, 4, IMMEDIATE, PEER_IDLE, NULL, -1, ERROR_SEEK_ERROR);
    run_read(ctx, file, opened, BLOCK + 1, 4, DELAYED, PEER_WRITES_AND_ENDS, "fi", 2, 0);
    CHECK(contents[0] == 'f');
    run_read(ctx, file, opened, BLOCK + 1, 4, DELAYED, PEER_READS, "data", 4, 77);
    run_read(ctx, file, opened, BLOCK + 1, 4, DELAYED, PEER_READS_SAME, "data", 4, 77);
    run_read(ctx, file, opened, BLOCK + 1, 4, NO_TIMER, PEER_IDLE, "data", 4, 78);
    run_read(ctx, file, opened, BLOCK + 1, 4, FOREIGN, PEER_IDLE, "data", 4, 79);
    /* The handler still owns the buffer after a fault or a removal. */
    run_read(ctx, file, opened, BLOCK + 1, 4, FAULT, PEER_IDLE, "data", 4, 80);
    run_read(ctx, file, opened, BLOCK + 1, 4, REMOVED, PEER_IDLE, "data", 4, 81);
    run_read(ctx, file, opened, BLOCK + 1, 4, STOPPED, PEER_IDLE, NULL, -1, 0);
    run_read(ctx, file, opened, BLOCK + 1, 4, BAD_TYPE, PEER_IDLE, NULL, 0, 0);
    run_read(ctx, file, opened, BLOCK + 1, 4, BAD_MEMORY, PEER_IDLE, NULL, 0, 0);
    run_read(ctx, file, opened, BLOCK + 1, 4, NO_PACKET, PEER_IDLE, NULL, 0, 0);
    drop_reply(&main_state);
    console_reads(ctx, file);

    /* DOS keeps these: no handler, nothing armed, a caller in a nested call,
       and buffers that no single block or the fixed stack holds */
    native_read(ctx, 0, BNULL, BLOCK, 4);
    native_read(ctx, empty, MKBADDR(&nil), BLOCK, 4);
    source_armed = FALSE;
    native_read(ctx, file, opened, BLOCK, 4);
    interactive = TRUE;
    native_read(ctx, file, opened, BLOCK, 4);
    soft_reads(ctx, file);
    drop_reply(&main_state);
    interactive = TRUE;
    source_armed = TRUE;
    native_read(ctx, file, opened, STACK - 1, 4);
    interactive = FALSE;
    main_state.nest_depth = 1;
    native_read(ctx, file, opened, BLOCK, 4);
    main_state.nest_depth = 0;
    native_read(ctx, file, opened, BLOCK, -1);
    native_read(ctx, file, opened, BLOCK, INT32_MIN);
    native_read(ctx, file, opened, BLOCK, INT32_MAX);
    native_read(ctx, file, opened, BLOCK, BLOCK_SIZE + 1);
    native_read(ctx, file, opened, BLOCK - 1, 4);
    native_read(ctx, file, opened, STACK - 1, 4);
    native_read(ctx, file, opened, STACK + STACK_SIZE - 1, 2);
    native_read(ctx, file, opened, ctx->mem_size - 2, 4);
    ctx->low_guard = TRUE;
    ctx->stack_bottom = 0;
    native_read(ctx, file, opened, 0x101, 4);
    ctx->stack_bottom = STACK;
    ctx->low_guard = FALSE;
    struct PacketScript no_port = { .ctx = ctx, .scenario = NO_PORT, .native = opened };
    script = &no_port;
    native_read(ctx, file, opened, BLOCK, 4);
    CHECK(no_port.ports == 1 && no_port.frees == 1 && !no_port.sends && !main_state.file_reply);
    script = NULL;

    refused_read(ctx, file, 0);
    refused_read(ctx, file, ctx->mem_size);
    ctx->running = FALSE;
    refused_read(ctx, file, BLOCK);
    ctx->running = TRUE;
    main_state.file_packet_out = TRUE;
    refused_read(ctx, file, BLOCK);
    main_state.file_packet_out = FALSE;

    /* A second task wants to close the file during the read. */
    run_read(ctx, file, opened, BLOCK + 1, 4, DELAYED, PEER_CLOSES, NULL, 0, 0);
    interactive = TRUE;
    source_armed = FALSE;
    CHECK(!active_native && !m68k_bptr_in(ctx, alias));
    m68k_bptr_drop(ctx, empty);
    opened_fh.fh_Type = &console_port;
    drop_reply(&main_state);
}

int main(void)
{
    UBYTE mem[MEM_SIZE] = {0};
    struct M68KEmuContext ctx = { .mem = mem, .mem_size = sizeof(mem) };

    main_proc_port.mp_SigTask = &caller;
    peer_proc_port.mp_SigTask = &peer;
    memcpy(mem + NAME, "file", 5);
#ifdef TEST_SENDPKT
    heap_next += RAM;
    test_sendpkt_program_packet(&ctx);
    test_private_packets(&ctx);
    printf("SendPkt program packet: %u checks, %u failures\n", checks, failures);
#else
    test_open_and_packets(&ctx);
    test_handler_ports(&ctx);
    test_handler_processes(&ctx);
    test_handler_kept(&ctx);
    test_error_report_args(&ctx);
    test_child_output(&ctx);
    test_legacy_and_locks(&ctx);
    test_wait_char(&ctx);
    test_read(&ctx);
    CHECK(!ctx.files);
    while (ctx.files_closed)
    {
        struct M68KFileHandle *file = ctx.files_closed;

        ctx.files_closed = file->next;
        FreeVec(file);
    }
    FreeVec(ctx.handles);
    test_check_signal(&ctx);
    test_private_packets(&ctx);
    printf("FileHandle packets: %u checks, %u failures\n", checks, failures);
#endif
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
