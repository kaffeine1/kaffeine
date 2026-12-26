/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.
*/
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <exec/types.h>
#include "m68kemu_offsets.h"

#define M68KEMU_MAX_OWNED_PORTS 2
struct Task { int id; };
struct MsgPort { UBYTE mp_SigBit; };
struct M68KTaskState { struct Task *task; ULONG sig_except; };
struct M68KStructLayout { UWORD shadow_type; };
struct Field { ULONG offset, size; };
struct M68KEmuContext
{
    UBYTE mem[4096];
    ULONG mem_size, m68k_proc;
    BOOL low_guard, stubs_in_rom, main_task_reused;
    struct Task *emu_task;
    struct M68KTaskState tasks[2], orphan;
    struct MsgPort *owned_ports[M68KEMU_MAX_OWNED_PORTS];
    UWORD num_owned_ports;
    UWORD num_shadows;
    struct { struct Task *native_ptr; ULONG m68k_addr; UWORD type; BOOL saved_addr_only; } shadow_map[1];
};

static struct M68KEmuContext ctx;
static unsigned current, native_calls;

static struct M68KTaskState *m68k_ts(struct M68KEmuContext *context)
{
    return &context->tasks[current];
}

static const struct M68KStructLayout *shadow_find_layout(const char *name)
{
    static const struct M68KStructLayout layout = { 1 };
    assert(!strcmp(name, "Task") || !strcmp(name, "MsgPort"));
    return &layout;
}

static ULONG SetExcept(ULONG signals, ULONG mask)
{
    native_calls++;
    return 0;
}

static BYTE allocated;
static BYTE AllocSignal(LONG number)
{
    assert(number == 20 || number == -1);
    return allocated;
}

static struct MsgPort native_port;
static unsigned deleted_ports;
static struct MsgPort *CreateMsgPort(void) { return &native_port; }
static void DeleteMsgPort(const struct MsgPort *port)
{
    assert(port == &native_port);
    deleted_ports++;
}
static void msgport_invalidate_aliases(const struct M68KEmuContext *context,
                                       const struct M68KStructLayout *layout, const struct MsgPort *port)
{}
static ULONG shadow_create(const struct M68KEmuContext *context,
                           const struct M68KStructLayout *layout, const struct MsgPort *port)
{ return 0x800; }

#define THUNK_D(n) (((ULONG *)cpu)[n])
#define m68k_low_write_trap(context, addr, source) assert(0)
#include "setexcept.inc"

static void change(unsigned task, ULONG signals, ULONG mask, ULONG old, ULONG expected)
{
    ULONG cpu[] = { signals, mask };
    ULONG addr = task ? ctx.shadow_map[0].m68k_addr : ctx.m68k_proc;
    current = task;
    IPTR result = thunk_exec_SetExcept(&ctx, cpu);
    assert(native_calls == 0);
    assert(result == old);
    assert(m68k_read32(&ctx, addr + SIGEXCEPT_OFFSET) == expected);
}

static void allocate(unsigned task, LONG number, BYTE result)
{
    ULONG cpu[] = { (ULONG)number, 0 };
    current = task;
    allocated = result;
    assert((LONG)thunk_exec_AllocSignal(&ctx, cpu) == result);
}

int main(void)
{
    struct Task parent = { 0 }, child = { 1 };
    ctx.mem_size = sizeof(ctx.mem);
    ctx.emu_task = ctx.tasks[0].task = &parent;
    ctx.m68k_proc = 0x400;
    ctx.tasks[1].task = ctx.shadow_map[0].native_ptr = &child;
    ctx.shadow_map[0].m68k_addr = 0x600;
    ctx.shadow_map[0].type = 1;
    ctx.num_shadows = 1;

    change(0, 0x80000005, 0x80000005, 0, 0x80000005);
    change(1, 0x40, 0x40, 0, 0x40);
    change(0, 0x82, 0x03, 0x80000005, 0x80000006);

    /* A refresh from a native task with zeroed fields must preserve the mask. */
    for (size_t i = 0; i < sizeof(Task_fields) / sizeof(Task_fields[0]); i++)
        memset(ctx.mem + ctx.m68k_proc + Task_fields[i].offset, 0, Task_fields[i].size);
    for (size_t i = 0; i < sizeof(Process_fields) / sizeof(Process_fields[0]); i++)
        memset(ctx.mem + ctx.m68k_proc + Process_fields[i].offset, 0, Process_fields[i].size);
    assert(m68k_read32(&ctx, ctx.m68k_proc + SIGEXCEPT_OFFSET) == 0x80000006);

    /* The bridge owns the mask even if the program overwrites its copy. */
    m68k_write32(&ctx, ctx.m68k_proc + SIGEXCEPT_OFFSET, 0);
    change(0, ~0u, 0, 0x80000006, 0x80000006);
    change(0, 0, ~0u, 0x80000006, 0);
    assert(m68k_read32(&ctx, ctx.shadow_map[0].m68k_addr + SIGEXCEPT_OFFSET) == 0x40);
    change(1, 0, ~0u, 0x40, 0);
    change(0, 0, 0, 0, 0);

    /* A signal that is freed and allocated again is no longer armed. */
    change(1, 0x80100000, 0x80100000, 0, 0x80100000);
    change(0, 0x80100000, 0x80100000, 0, 0x80100000);
    allocate(0, 20, -1);
    change(0, 0, 0, 0x80100000, 0x80100000);
    allocate(0, 20, 20);
    assert(m68k_read32(&ctx, ctx.m68k_proc + SIGEXCEPT_OFFSET) == 0x80000000);
    change(0, 0, 0, 0x80000000, 0x80000000);
    allocate(0, -1, 31);
    change(0, 0, 0, 0, 0);
    change(1, 0, 0, 0x80100000, 0x80100000);

    /* CreateMsgPort() allocates its signal natively and clears it as well. */
    change(0, 0x00300000, 0x00300000, 0, 0x00300000);
    native_port.mp_SigBit = 20;
    assert(thunk_exec_CreateMsgPort(&ctx, NULL) == 0x800 && !deleted_ports);
    assert(m68k_read32(&ctx, ctx.m68k_proc + SIGEXCEPT_OFFSET) == 0x00200000);
    change(0, 0, 0, 0x00200000, 0x00200000);
    ctx.num_owned_ports = M68KEMU_MAX_OWNED_PORTS;
    native_port.mp_SigBit = 21;
    assert(!thunk_exec_CreateMsgPort(&ctx, NULL) && deleted_ports == 1);
    change(0, 0, 0, 0, 0);
    change(1, 0, 0, 0x80100000, 0x80100000);
    puts("SetExcept routing passed");
    return 0;
}
