#include <exec/types.h>
#include <exec/tasks.h>
#include <proto/exec.h>
#include "chipset_provider.h"
#include "chipset_m68kemu.h"
#include "chipset_frames.h"

static const struct ChipsetProvider provider = {
    .abi = CHIPSET_PROVIDER_ABI,
    .size = sizeof(struct ChipsetProvider),
    .open = chipset_open,
    .close = chipset_close,
    .reset = chipset_reset,
    .state = chipset_state,
    .sync = chipset_sync,
    .read = chipset_read,
    .write = chipset_write,
    .frame = chipset_frame,
    .sound_rate = chipset_sound_rate,
    .sound_read = chipset_sound_read,
    .serial_read = chipset_serial_read,
    .serial_lost = chipset_serial_lost,
    .serial_write = chipset_serial_write,
    .key = chipset_key,
    .port = chipset_port
};

/* Receivers of pictures and sound, each for the programs its own task runs. The caller
 * keeps the sink until it has removed it. */
static struct ChipsetFrameSink *sinks;
static struct ChipsetProgram *programs;

/* A program that is still there when its receiver goes must end, and no longer calls it.
 * An output() that is under way is waited for. */
static void forget_receiver(const struct ChipsetFrameSink *sink)
{
    struct ChipsetProgram *program = programs;

    while (program != NULL) {
        if (program->sink == sink) {
            program->ended = program->returned = TRUE;
            if (program->busy) {
                SetSignal(0, SIGF_SINGLE);
                program->remover = FindTask(NULL);
                Wait(SIGF_SINGLE);          /* others ran: the list may have changed */
                program = programs;
                continue;
            }
            program->sink = NULL;
        }
        program = program->next;
    }
}

ULONG ChipsetExperimentFrames(APTR sink, ULONG add)
{
    struct ChipsetFrameSink **link = &sinks;

    Forbid();
    while (*link != NULL && *link != sink)
        link = &(*link)->next;
    if (add && *link == NULL) {
        ((struct ChipsetFrameSink *)sink)->next = NULL;
        *link = sink;
    } else if (!add && *link != NULL) {
        *link = (*link)->next;
        forget_receiver(sink);
    }
    Permit();
    return TRUE;
}

ULONG ChipsetExperimentPrograms(APTR sink, ULONG what)
{
    ULONG count = 0;

    Forbid();
    for (struct ChipsetProgram *program = programs; program != NULL; program = program->next) {
        if (program->sink != sink)
            continue;
        if (what & CHIPSET_PROGRAMS_RETURNED)
            program->returned = TRUE;
        if (what & CHIPSET_PROGRAMS_END)
            program->ended = TRUE;
        count++;
    }
    Permit();
    return count;
}

void chipset_program_add(struct ChipsetProgram *program)
{
    Forbid();
    program->next = programs;
    programs = program;
    Permit();
}

void chipset_program_remove(struct ChipsetProgram *program)
{
    struct ChipsetProgram **link = &programs;

    Forbid();
    while (*link != NULL && *link != program)
        link = &(*link)->next;
    if (*link != NULL)
        *link = program->next;
    Permit();
}

struct ChipsetFrameSink *chipset_program_enter(struct ChipsetProgram *program)
{
    struct ChipsetFrameSink *sink;

    Forbid();
    sink = program->ended ? NULL : program->sink;
    program->busy = sink != NULL;
    Permit();
    return sink;
}

void chipset_program_leave(struct ChipsetProgram *program)
{
    Forbid();
    program->busy = FALSE;
    if (program->remover != NULL)
        Signal(program->remover, SIGF_SINGLE);
    program->remover = NULL;
    Permit();
}

struct ChipsetFrameSink *chipset_m68kemu_sink(void)
{
    struct ChipsetFrameSink *sink;

    Forbid();
    for (sink = sinks; sink != NULL && sink->task != FindTask(NULL); sink = sink->next)
        ;
    Permit();
    return sink;
}

APTR ChipsetGetInterface(ULONG abi, ULONG size)
{
    /* m68kemu.library asks for its own interface: <libraries/m68kemu_chips.h>. */
    if (abi == M68KCHIPS_INTERFACE)
        return size == sizeof(struct M68KChipsOps) ? (APTR)chipset_m68kemu_ops() : NULL;
    if (abi != provider.abi || size != provider.size) {
        return NULL;
    }
    return (APTR)&provider;
}
