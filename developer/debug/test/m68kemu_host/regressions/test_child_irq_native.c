/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Compile the extracted task and device paths as C. The Moira fixture
    supplies the clock, native I/O and signal operations across a C ABI.
*/
#include "m68kemu_intern.h"
#include "m68kemu_offsets.h"
#include "m68kemu_thunks.h"
#include "test_child_irq_native.h"
#include <assert.h>
#include <devices/audio.h>
#include <devices/input.h>
#include <devices/timer.h>
#include <exec/errors.h>
#include <exec/memory.h>
#include <exec/tasks.h>
#include <proto/alib.h>
#include <stdlib.h>
#include <utility/tagitem.h>

#define M68KEMU_HOST_CUSTOM_IO
#include <proto/exec.h>

static void Forbid(void) {}
static void Permit(void) {}

static void AddTail(struct List *list, struct Node *node)
{
    node->ln_Succ = (struct Node *)&list->lh_Tail;
    node->ln_Pred = list->lh_TailPred;
    list->lh_TailPred->ln_Succ = node;
    list->lh_TailPred = node;
}

void m68k_console_refresh(struct M68KEmuContext *ctx) { assert(!ctx->num_console_units); }
static unsigned window_updates;
void m68k_window_flags_in(struct M68KEmuContext *ctx)
{
    (void)ctx;
    ++window_updates;
}
static void m68k_process_curdir(struct M68KEmuContext *ctx, ULONG mproc, struct Task *task)
{ (void)ctx; (void)mproc; (void)task; }

#define ForeachNode(list, entry) \
    for (struct MinNode *link = (list)->mlh_Head; \
         link->mln_Succ && ((entry) = (void *)link); \
         link = link->mln_Succ)
const BOOL *m68k_task_stop_flag(struct M68KEmuContext *ctx)
{
    (void)ctx;
    return NULL;
}

void m68k_exec_detach(struct M68KEmuContext *ctx, struct Task *task)
{
    (void)ctx;
    (void)task;
    assert(0);
}

BOOL m68k_idcmp_delete(struct M68KEmuContext *ctx, struct MsgPort *port)
{ (void)ctx; (void)port; return FALSE; }
static void idcmp_publish(struct M68KEmuContext *ctx) { (void)ctx; }

#include "wait.inc"
#undef ForeachNode

#include "packet-types.inc"
#include "packet-policy.inc"

struct Process {
    struct Task pr_Task;
    struct MsgPort pr_MsgPort;
    APTR pr_PktWait;
    BPTR pr_CIS, pr_COS;
};
struct FileHandle { struct MsgPort *fh_Type; SIPTR fh_Arg1; };
static struct Process waiter;
static struct MsgPort wait_port;
static struct FileHandle wait_file = { &wait_port, -27 };
static struct M68KFileHandle projection;
SIPTR child_wait_error;
unsigned child_wait_sends;

struct Task *child_irq_task(void)
{
    return &waiter.pr_Task;
}

void child_irq_wait_setup(struct M68KEmuContext *ctx)
{
    waiter.pr_Task.tc_Node.ln_Type = NT_PROCESS;
    waiter.pr_MsgPort.mp_Node.ln_Type = wait_port.mp_Node.ln_Type = NT_MSGPORT;
    waiter.pr_MsgPort.mp_SigTask = &waiter.pr_Task;
    waiter.pr_MsgPort.mp_SigBit = SIGB_DOS;
    waiter.pr_MsgPort.mp_Flags = PA_SIGNAL;
    projection.native = MKBADDR(&wait_file);
    ctx->files = &projection;
    child_wait_error = 0;
    child_wait_sends = 0;
    window_updates = 0;
}

static struct DosPacket packet;
static struct Message carrier;
struct Message *child_packet_message;

static ULONG TypeOfMem(APTR address)
{
    return address != NULL;
}

static APTR AllocDosObject(ULONG type, const struct TagItem *tags)
{
    assert(type == DOS_STDPKT && !tags && !child_packet_message);
    packet.dp_Link = &carrier;
    carrier.mn_Node.ln_Name = (char *)&packet;
    return &packet;
}

static void SendPkt(struct DosPacket *dp, const struct MsgPort *dest, struct MsgPort *reply)
{
    assert(dp == &packet && dest != reply && !child_packet_message);
    assert(dest == &wait_port && reply->mp_SigTask == &waiter.pr_Task);
    if (dp->dp_Type == ACTION_READ)
        assert(dp->dp_Arg1 == wait_file.fh_Arg1 && dp->dp_Arg2 && dp->dp_Arg3 == 4);
    else
        assert(dp->dp_Type == ACTION_WAIT_CHAR && dp->dp_Arg1 == 50000 &&
               !dp->dp_Arg2 && !dp->dp_Arg3);
    assert(window_updates == 1);
    ++child_wait_sends;
    dp->dp_Port = reply;
    child_packet_message = dp->dp_Link;
    child_packet_message->mn_ReplyPort = reply;
}

void child_irq_wait_reply(void)
{
    assert(child_packet_message == &carrier);
    packet.dp_Res1 = -1;
    if (packet.dp_Type == ACTION_READ)
    {
        memcpy((void *)packet.dp_Arg2, "ab", 2);
        packet.dp_Res1 = 2;
    }
    packet.dp_Res2 = 73;
}

static void FreeDosObject(ULONG type, APTR object)
{
    assert(type == DOS_STDPKT && object == &packet && !child_packet_message);
}

static SIPTR IoErr(void)
{
    return child_wait_error;
}

BPTR m68k_fh_in(struct M68KEmuContext *ctx, ULONG value, const char *what)
{
    if (ctx->files == &projection && value == 17 &&
        (!strcmp(what, "WaitForChar") || !strcmp(what, "Read") || !strcmp(what, "FGetC")))
        return projection.native;
    return BNULL;
}

struct DateStamp { LONG ds_Days, ds_Minute, ds_Tick; };
static struct DateStamp *DateStamp(struct DateStamp *ds)
{
    assert(child_packet_message);
    *ds = (struct DateStamp){5, 6, 7};
    return ds;
}
static LONG CompareDates(const struct DateStamp *a, const struct DateStamp *b)
{
    assert(child_packet_message && a->ds_Minute == 6 && a->ds_Tick == 7);
    return b->ds_Days - a->ds_Days;
}
static STRPTR FilePart(CONST_STRPTR path)
{
    assert(child_packet_message && !strcmp(path, "dir/file"));
    return (STRPTR)path + 4;
}

static SIPTR SetIoErr(SIPTR error)
{
    SIPTR old = IoErr();
    child_wait_error = error;
    return old;
}
BOOL child_interactive;
static LONG IsInteractive(BPTR file) { assert(file == projection.native); return child_interactive; }
static LONG WaitForChar(BPTR file, LONG timeout) { abort(); }
static LONG Read(BPTR file, APTR buffer, LONG length) { abort(); }
static LONG FGetC(BPTR file)
{
    assert(file == projection.native && !child_packet_message && FindTask(NULL) != child_irq_task());
    return 'A';
}

unsigned child_unlocks;
static void UnLockDosList(ULONG flags)
{
    assert(child_packet_message && flags == 17);
    ++child_unlocks;
    SetIoErr(0);
}

/* No case here queues a blit. The call comes with a single hold of the lock. */
void m68k_blitter_resume(struct M68KEmuContext *ctx, void *cpu)
{
    assert(cpu && ctx->gil.depth == 1 && !ctx->packet_held);
}
#include "packet.inc"

static BOOL predicate_ready(struct M68KWait *wait, void *data)
{
    return !wait->received && *(const BOOL *)data;
}

BOOL child_irq_wait_until(struct M68KEmuContext *ctx, BOOL *complete)
{
    struct M68KWait wait = {0};

    return wait_until(ctx, m68k_ts(ctx), &wait, predicate_ready, complete);
}

IPTR child_irq_wait_thunk(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_exec_Wait_m(ctx, cpu);
}

IPTR child_irq_delay_thunk(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_dos_Delay_m(ctx, cpu);
}

IPTR child_irq_waitblit_thunk(struct M68KEmuContext *ctx, void *cpu)
{
    blit_wait_idle(ctx);
    return M68KEmu_GetD(cpu, 0);
}

/* The console fixture opens a request with no guest reply port or input handler. */
static ULONG shadow_register(struct M68KEmuContext *ctx, ULONG addr, void *ptr, UWORD type) { return 0; }
struct M68KStructLayout { UWORD shadow_type; };
static const struct M68KStructLayout *shadow_find_layout(const char *name) { return NULL; }
static BOOL input_request(struct M68KEmuContext *ctx, struct M68KIoMap *io, UBYTE flags) { return FALSE; }
static void input_remove_handlers(struct M68KEmuContext *ctx, struct M68KIoMap *m, struct Task *task) { assert(0); }
static void Disable(void) { assert(0); }
static void Enable(void) { assert(0); }
static void Remove(struct Node *node) { assert(0); }
static void ReplyMsg(struct Message *msg) { assert(0); }
void m68k_child_hold_clear(struct M68KEmuContext *ctx, ULONG slot)
{ (void)ctx; (void)slot; }
static const struct M68KThunkEntry dev_std_tab[2], dev_console_tab[3], dev_timer_tab[7];

#include "no_console_window.h"
/* No case here submits an E clock wait. */
static ULONG ReadEClock(struct EClockVal *value) { (void)value; abort(); }
#include "devices.inc"
