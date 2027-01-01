/* The chips of one 68k program that m68kemu.library runs. m68kemu owns the processor,
 * the program's memory and the delivery of interrupts; it says what time it is and
 * passes on each access to a register. Pictures, sound and keys go between the chips
 * and the receiver of the program's task, and m68kemu has no part in them. */
#include "chipset_m68kemu.h"
#include "chipset.h"
#include "chipset_frames.h"

#include <stdlib.h>
#include <string.h>

struct Chips {
    Chipset *chipset;
    struct M68KChipsHost host;
    struct ChipsetProgram program;
    struct ChipsetState state;  /* after the last operation */
    uint64_t time;              /* where the chips are */
    uint32_t sound_rate;
    uint16_t port_counters[2];  /* the controllers as the chipset has them */
    uint8_t port_buttons[2];
    int16_t sound[2 * 2048];    /* more than two video frames at 48 kHz */
    struct ChipsetSerialWord serial[1024];  /* all that the chipset keeps */
};

static void dma_changed(void *opaque, uint32_t address, uint32_t size)
{
    struct Chips *chips = opaque;
    chips->host.ram_written(chips->host.host, address, size);
}

/* m68kemu reads INTENA and INTREQ, and has the levels from them. */
static void set_ipl(void *opaque, uint8_t level)
{
    (void)opaque;
    (void)level;
}

static void answer(const struct Chips *chips, struct M68KChipsState *state)
{
    state->time = chips->time;
    state->deadline = chips->state.next_deadline_cck;
    state->intena = chips->state.intena;
    state->intreq = chips->state.intreq;
    state->follow = chips->state.follow;
    /* Once the first process has returned a stop would end nothing, and m68kemu would
     * let no more time pass in the waits of the others: see reach(). */
    state->stop = chips->program.ended && !chips->program.returned;
}

static void take_keys(struct Chips *chips, struct ChipsetFrameSink *sink)
{
    ULONG taken = 0;

    while (taken < sink->key_count && taken < sizeof(sink->keys) &&
           chipset_key(chips->chipset, sink->keys[taken] & 0x7f, !(sink->keys[taken] & 0x80)))
        taken++;
    if (taken == 0)
        return;
    sink->key_count -= taken;
    memmove(sink->keys, sink->keys + taken, sink->key_count);
    chips->state = chipset_state(chips->chipset);   /* the deadline has changed */
}

/* The controllers, when the receiver has changed them. */
static void take_ports(struct Chips *chips, const struct ChipsetFrameSink *sink)
{
    for (uint8_t port = 0; port < 2; port++) {
        if (sink->port_counters[port] == chips->port_counters[port] &&
            sink->port_buttons[port] == chips->port_buttons[port])
            continue;
        chips->port_counters[port] = sink->port_counters[port];
        chips->port_buttons[port] = sink->port_buttons[port];
        chipset_port(chips->chipset, port, chips->port_counters[port], chips->port_buttons[port]);
    }
}

/* One video frame's picture and sound, the keys and the controllers. false when the
 * program must end. */
static bool hand_over(struct Chips *chips, struct ChipsetFrameSink *sink)
{
    struct ChipsetImage frame;
    struct ChipsetOutput output = {
        .time_cck = chips->time,
        .frame = chipset_frame(chips->chipset, &frame) ? &frame : NULL,
        .sound = chips->sound
    };

    if (chips->sound_rate != 0)
        output.sound_frames = chipset_sound_read(chips->chipset, chips->sound,
            sizeof(chips->sound) / (2 * sizeof(chips->sound[0])));
    output.serial = chips->serial;
    output.serial_words = chipset_serial_read(chips->chipset, chips->serial,
        sizeof(chips->serial) / sizeof(chips->serial[0]));
    output.serial_lost = chipset_serial_lost(chips->chipset);
    if (!sink->output(sink->opaque, &output))
        return false;
    if (chips->sound_rate != 0 && sink->sound_rate != chips->sound_rate &&
        sink->sound_rate != 0 && chipset_sound_rate(chips->chipset, sink->sound_rate))
        chips->sound_rate = sink->sound_rate;
    if (sink->key_count != 0)
        take_keys(chips, sink);
    take_ports(chips, sink);
    return true;
}

/* A video frame is complete: its receiver, if there is one, has it. */
static void frame_ready(struct Chips *chips)
{
    struct ChipsetFrameSink *sink = chipset_program_enter(&chips->program);

    if (sink == NULL)
        return;
    if (sink->output != NULL && !hand_over(chips, sink))
        chips->program.ended = TRUE;
    chipset_program_leave(&chips->program);
}

/* To the program's time, in the steps of chipset_next_stop(). After the receiver has
 * ended the program the chips still go where they were asked to, and show nothing more.
 * Processes that go on without the program's first one end when the chips fail. */
static LONG reach(struct Chips *chips, uint64_t time)
{
    if (chips->program.ended && chips->program.returned)
        return M68KCHIPS_ERR_OTHER;
    if (time < chips->time)
        return M68KCHIPS_ERR_TIME;
    while (chips->time < time) {
        uint64_t next = chipset_next_stop(&chips->state, chips->time, time);
        if (!chipset_sync(chips->chipset, next))
            return M68KCHIPS_ERR_FAULT;
        chips->time = next;
        chips->state = chipset_state(chips->chipset);
        if (chips->state.events & RIGEL_EVENT_FRAME_READY)
            frame_ready(chips);
    }
    return M68KCHIPS_OK;
}

static void chips_close(APTR handle)
{
    struct Chips *chips = handle;

    chipset_program_remove(&chips->program);
    chipset_close(chips->chipset);
    free(chips);
}

static LONG chips_open(const struct M68KChipsHost *host, CONST_STRPTR name,
    struct M68KChipsOpened *opened, struct M68KChipsState *state)
{
    struct ChipsetConfig config = {.profile = CHIPSET_PROFILE_RIGEL, .dma_changed = dma_changed, .set_ipl = set_ipl};

    if (strcmp((const char *)name, "rigel") == 0)
        config.sync = CHIPSET_SYNC_EVENTS;
    else if (strcmp((const char *)name, "rigel-instructions") == 0)
        config.sync = CHIPSET_SYNC_INSTRUCTIONS;
    else
        return M68KCHIPS_ERR_NAME;
    if (host->size_of < sizeof(*host) || host->ram == NULL || host->ram_written == NULL)
        return M68KCHIPS_ERR_OTHER;
    /* The sizes this revision's ECS DMA window supports. */
    config.chip_ram_size = host->ram_size >= 0x100000u ? 0x100000u : host->ram_size >= 0x80000u ? 0x80000u : 0;
    if (config.chip_ram_size == 0)
        return M68KCHIPS_ERR_RAM;

    struct Chips *chips = calloc(1, sizeof(*chips));
    if (chips == NULL)
        return M68KCHIPS_ERR_NOMEM;
    chips->host = *host;
    config.chip_ram = host->ram;
    config.opaque = chips;
    chips->chipset = chipset_open(&config);
    if (chips->chipset == NULL) {
        free(chips);
        return M68KCHIPS_ERR_NOMEM;
    }
    struct ChipsetFrameSink *sink = chipset_m68kemu_sink();
    if (sink != NULL) {
        if (sink->sound_rate != 0 && !chipset_sound_rate(chips->chipset, sink->sound_rate)) {
            chips_close(chips);
            return M68KCHIPS_ERR_OTHER;     /* a rate the chips cannot make */
        }
        chips->sound_rate = sink->sound_rate;
        sink->programs++;
    }
    chips->program.sink = sink;
    chipset_program_add(&chips->program);
    chips->state = chipset_state(chips->chipset);
    opened->chips = chips;
    opened->ram_size = (ULONG)config.chip_ram_size;
    opened->clock_hz = chipset_clock_rate(chips->chipset);
    answer(chips, state);
    return M68KCHIPS_OK;
}

static LONG chips_advance(APTR handle, UQUAD time, struct M68KChipsState *state)
{
    struct Chips *chips = handle;
    LONG status = reach(chips, time);

    answer(chips, state);
    return status;
}

static LONG access_status(enum ChipsetAccess access)
{
    return access == CHIPSET_ACCESS_HANDLED ? M68KCHIPS_OK :
        access == CHIPSET_ACCESS_ERROR ? M68KCHIPS_ERR_FAULT : M68KCHIPS_ERR_ACCESS;
}

static LONG chips_read(APTR handle, UQUAD time, ULONG addr, ULONG size, ULONG *value,
    struct M68KChipsState *state)
{
    struct Chips *chips = handle;
    LONG status = reach(chips, time);

    if (status == M68KCHIPS_OK) {
        uint32_t result = 0;
        status = access_status(chipset_read(chips->chipset, chips->time, addr, (uint8_t)size, &result));
        if (status == M68KCHIPS_OK)
            *value = result;
        chips->state = chipset_state(chips->chipset);
    }
    answer(chips, state);
    return status;
}

static LONG chips_write(APTR handle, UQUAD time, ULONG addr, ULONG size, ULONG value,
    struct M68KChipsState *state)
{
    struct Chips *chips = handle;
    LONG status = reach(chips, time);

    if (status == M68KCHIPS_OK) {
        status = access_status(chipset_write(chips->chipset, chips->time, addr, (uint8_t)size, value));
        chips->state = chipset_state(chips->chipset);
    }
    answer(chips, state);
    return status;
}

static const struct M68KChipsOps ops = {
    .size_of = sizeof(struct M68KChipsOps),
    .interface = M68KCHIPS_INTERFACE,
    .open = chips_open,
    .close = chips_close,
    .advance = chips_advance,
    .read = chips_read,
    .write = chips_write
};

const struct M68KChipsOps *chipset_m68kemu_ops(void)
{
    return &ops;
}
