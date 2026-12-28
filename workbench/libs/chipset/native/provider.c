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
 * keeps the sink until it has removed it, after its program returned. */
static struct ChipsetFrameSink *sinks;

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
    }
    Permit();
    return TRUE;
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
