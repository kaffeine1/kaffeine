/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Compile the extracted production GIL, engine-busy wait, nesting count,
    and Forbid/Disable/Enable/Permit/Cause thunk functions as C11.
*/
#include <aros/debug.h>
#include <devices/audio.h>
#include <exec/memory.h>
#include <exec/tasks.h>

#include "m68kemu_intern.h"
#include "m68kemu_offsets.h"
#include "m68kemu_thunks.h"
#include "test_engine_busy_native.h"

#define M68KEMU_HOST_CUSTOM_IO
#include <proto/exec.h>

#undef FindTask
#define FindTask(name) engine_busy_find_task(name)
#define Wait(mask) engine_busy_wait(mask)
#define Signal(task, mask) engine_busy_signal(task, mask)
#define Forbid() engine_busy_forbid()
#define Permit() engine_busy_permit()
#define Delay(ticks) engine_busy_delay(ticks)
#define gil_switch_task(ctx) engine_busy_gil_switch_task(ctx)

#include "nesting.inc"
#include "gil.inc"
#define m68k_log engine_busy_removal_log
#include "removal.inc"
#undef m68k_log

void m68k_window_flags_in(struct M68KEmuContext *ctx) { (void)ctx; }

ULONG m68k_ioreq_of(struct M68KEmuContext *ctx, APTR native)
{
    (void)ctx;
    (void)native;
    return 0;
}

static struct Message *WaitPort(struct MsgPort *port)
{
    (void)port;
    abort();
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "thunks.inc"
BOOL m68k_idcmp_delete(struct M68KEmuContext *ctx, struct MsgPort *port)
{ (void)ctx; (void)port; return FALSE; }
static ULONG idcmp_head(struct M68KEmuContext *ctx, struct MsgPort *port, BOOL take)
{ (void)ctx; (void)port; (void)take; return 0; }

#include "waitport.inc"
static struct MsgPort *CreateMsgPort(void) { return NULL; }
struct M68KStructLayout { UWORD shadow_type; };
static const struct M68KStructLayout *shadow_find_layout(const char *name) { return NULL; }
#include "ports.inc"
#pragma GCC diagnostic pop

IPTR engine_busy_thunk_Forbid(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_exec_Forbid(ctx, cpu);
}

IPTR engine_busy_thunk_Disable(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_exec_Disable_m(ctx, cpu);
}

IPTR engine_busy_thunk_Enable(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_exec_Enable_m(ctx, cpu);
}

IPTR engine_busy_thunk_Permit(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_exec_Permit(ctx, cpu);
}

IPTR engine_busy_thunk_Cause(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_exec_Cause(ctx, cpu);
}

IPTR engine_busy_thunk_RemTask(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_exec_RemTask_m(ctx, cpu);
}

IPTR engine_busy_thunk_WaitPort(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_exec_WaitPort(ctx, cpu);
}

IPTR engine_busy_thunk_AllocEntry(struct M68KEmuContext *ctx, void *cpu)
{
    return thunk_exec_AllocEntry_m(ctx, cpu);
}

/* A DOS handler that answers one packet when the test tells it to */
#include "packet-types.inc"
static struct MsgPort packet_dest = { .mp_Node.ln_Type = NT_MSGPORT };
static struct Message packet_carrier;
static struct DosPacket packet;
static struct MsgPort *packet_port;
static BOOL packet_answered;

static struct DosPacket *AllocDosObject(ULONG type, const void *tags)
{
    (void)type;
    (void)tags;
    packet.dp_Link = &packet_carrier;
    packet_carrier.mn_Node.ln_Name = (char *)&packet;
    return &packet;
}

static void FreeDosObject(ULONG type, struct DosPacket *dp)
{
    (void)type;
    (void)dp;
}

static void SendPkt(struct DosPacket *dp, struct MsgPort *dest, struct MsgPort *reply)
{
    (void)dp;
    (void)dest;
    __atomic_store_n(&packet_port, reply, __ATOMIC_RELEASE);
}

static struct Message *packet_message(struct MsgPort *port)
{
    if (port != packet_port || !__atomic_exchange_n(&packet_answered, FALSE, __ATOMIC_ACQ_REL))
        return NULL;
    return &packet_carrier;
}

void engine_busy_packet_answer(void)
{
    packet.dp_Res1 = 5;
    packet.dp_Res2 = 6;
    __atomic_store_n(&packet_answered, TRUE, __ATOMIC_RELEASE);
    engine_busy_signal(packet_port->mp_SigTask, 1UL << packet_port->mp_SigBit);
}

#define GetMsg(port) packet_message(port)
#define TypeOfMem(address) TRUE
#define wait_until engine_busy_wait_until
#define cia_wait_req engine_busy_wait_req
#define packet_reply_port engine_busy_reply_port
#include "packet.inc"

enum M68KPacketStatus engine_busy_packet(struct M68KEmuContext *ctx, struct M68KPacketResult *result)
{
    return m68k_file_packet(ctx, &packet_dest, 1, 1, 0, 0, result);
}

/* The control semaphore of the input handlers. A task that finds it held
   sleeps in the double of ObtainSemaphore() until the holder releases it. */
static BOOL AttemptSemaphore(struct SignalSemaphore *sem)
{
    struct Task *none = NULL;

    return __atomic_compare_exchange_n(&sem->ss_Owner, &none, engine_busy_find_task(NULL), FALSE,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void ObtainSemaphore(struct SignalSemaphore *sem)
{
    while (!AttemptSemaphore(sem))
        engine_busy_control_wait();
}

static void ReleaseSemaphore(struct SignalSemaphore *sem)
{
    __atomic_store_n(&sem->ss_Owner, NULL, __ATOMIC_RELEASE);
}

#include "input-control.inc"

void engine_busy_control_obtain(struct M68KEmuContext *ctx) { input_control_obtain(ctx); }
void engine_busy_control_release(struct M68KEmuContext *ctx) { input_control_release(ctx); }
