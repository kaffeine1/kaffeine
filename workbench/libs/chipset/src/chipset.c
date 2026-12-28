#include "chipset.h"

#include <stdlib.h>
#include <rigel/rigel.h>

#define CHIPSET_PAL_CCK_PER_SECOND 3546895u

struct Chipset {
    struct ChipsetConfig config;
    RigelContext *rigel;
    uint32_t events;
    uint8_t ipl;
    bool memory_fault;
};

static bool valid_word(Chipset *chipset, uint32_t address)
{
    if ((address & 1u) != 0u ||
        address > chipset->config.chip_ram_size - 2u) {
        chipset->memory_fault = true;
        return false;
    }
    return true;
}

static rigel_u16 dma_read(void *opaque, rigel_u32 address)
{
    Chipset *chipset = opaque;
    if (!valid_word(chipset, address)) {
        return 0xffffu;
    }
    const uint8_t *ram = chipset->config.chip_ram + address;
    return (uint16_t)(((uint16_t)ram[0] << 8) | ram[1]);
}

static void dma_write(void *opaque, rigel_u32 address, rigel_u16 value)
{
    Chipset *chipset = opaque;
    if (!valid_word(chipset, address)) {
        return;
    }
    uint8_t *ram = chipset->config.chip_ram + address;
    ram[0] = (uint8_t)(value >> 8);
    ram[1] = (uint8_t)value;
    chipset->config.dma_changed(chipset->config.opaque, address, 2u);
}

static void refresh_ipl(Chipset *chipset)
{
    uint8_t level = rigel_get_ipl(chipset->rigel);
    if (level != chipset->ipl) {
        chipset->ipl = level;
        chipset->events |= RIGEL_EVENT_IRQ_CHANGED;
        chipset->config.set_ipl(chipset->config.opaque, level);
    }
}

Chipset *chipset_open(const struct ChipsetConfig *config)
{
    if (config == NULL ||
        (config->profile != CHIPSET_PROFILE_EXISTING &&
         config->profile != CHIPSET_PROFILE_RIGEL)) {
        return NULL;
    }
    if (config->profile == CHIPSET_PROFILE_RIGEL &&
        (config->chip_ram == NULL || config->dma_changed == NULL ||
         config->set_ipl == NULL ||
         (config->chip_ram_size != 0x80000u &&
          config->chip_ram_size != 0x100000u))) {
        return NULL;
    }

    Chipset *chipset = calloc(1, sizeof(*chipset));
    if (chipset == NULL) {
        return NULL;
    }
    chipset->config = *config;
    if (config->profile == CHIPSET_PROFILE_RIGEL) {
        rigel_config_t rigel_config = {0};
        rigel_config.chipset_model = RIGEL_CHIPSET_ECS;
        rigel_config.video_std = RIGEL_VIDEO_PAL;
        /* Rigel wants the 68000's clock and counts time in colour clocks, half as many. */
        rigel_config.clock_hz = 2u * CHIPSET_PAL_CCK_PER_SECOND;
        rigel_config.chip_ram_size = (rigel_u32)config->chip_ram_size;
        rigel_config.chip_ram.opaque = chipset;
        rigel_config.chip_ram.read16 = dma_read;
        rigel_config.chip_ram.write16 = dma_write;
        chipset->rigel = rigel_create(&rigel_config);
        if (chipset->rigel == NULL) {
            free(chipset);
            return NULL;
        }
    }
    return chipset;
}

void chipset_close(Chipset *chipset)
{
    if (chipset == NULL) {
        return;
    }
    if (chipset->ipl != 0u) {
        chipset->config.set_ipl(chipset->config.opaque, 0u);
    }
    if (chipset->rigel != NULL) {
        rigel_destroy(chipset->rigel);
    }
    free(chipset);
}

void chipset_reset(Chipset *chipset)
{
    if (chipset == NULL || chipset->rigel == NULL) {
        return;
    }
    rigel_reset(chipset->rigel);
    chipset->events = 0u;
    chipset->memory_fault = false;
    refresh_ipl(chipset);
}

struct ChipsetState chipset_state(const Chipset *chipset)
{
    struct ChipsetState state = {0};
    state.next_deadline_cck = UINT64_MAX;
    if (chipset != NULL && chipset->rigel != NULL) {
        state.time_cck = rigel_get_time(chipset->rigel);
        if (chipset->config.sync == CHIPSET_SYNC_INSTRUCTIONS) {
            state.next_deadline_cck = rigel_get_next_deadline(chipset->rigel);
            state.follow = true;
        } else {
            state.next_deadline_cck = rigel_get_next_observable_deadline(chipset->rigel);
            state.follow = rigel_cpu_must_follow(chipset->rigel);
        }
        state.events = chipset->events;
        state.ipl = chipset->ipl;
        state.memory_fault = chipset->memory_fault;
        state.intena = rigel_get_intena(chipset->rigel);
        state.intreq = rigel_get_intreq(chipset->rigel);
    }
    return state;
}

bool chipset_sync(Chipset *chipset, uint64_t time_cck)
{
    if (chipset == NULL || chipset->memory_fault) {
        return false;
    }
    if (chipset->rigel == NULL) {
        return true;
    }
    uint64_t current = rigel_get_time(chipset->rigel);
    if (time_cck < current || time_cck - current > UINT32_MAX) {
        return false;
    }
    rigel_step_result_t step = rigel_step_until(chipset->rigel, time_cck);
    chipset->events = step.events;
    refresh_ipl(chipset);
    return !chipset->memory_fault;
}

static uint16_t raised(const Chipset *chipset)
{
    uint16_t enabled = rigel_get_intena(chipset->rigel);
    return (enabled & 0x4000u) != 0u ? enabled & rigel_get_intreq(chipset->rigel) & 0x3fffu : 0u;
}

uint32_t chipset_run(Chipset *chipset, uint64_t until_cck, uint32_t wanted)
{
    if (chipset == NULL || chipset->rigel == NULL) {
        return 0u;
    }
    uint16_t before = raised(chipset);
    while (!chipset->memory_fault) {
        uint64_t now = rigel_get_time(chipset->rigel);
        if (now >= until_cck) {
            return 0u;
        }
        uint64_t next = rigel_get_next_observable_deadline(chipset->rigel);
        if (next <= now || ((wanted & CHIPSET_RUN_INTERRUPT) != 0u && rigel_cpu_must_follow(chipset->rigel))) {
            next = now + 1u;
        }
        if (next > until_cck) {
            next = until_cck;
        }
        if (!chipset_sync(chipset, next - now > UINT32_MAX ? now + UINT32_MAX : next)) {
            break;
        }
        uint16_t after = raised(chipset);
        uint32_t happened = (chipset->events & RIGEL_EVENT_FRAME_READY) != 0u ? CHIPSET_RUN_FRAME : 0u;
        if ((after & ~before) != 0) {
            happened |= CHIPSET_RUN_INTERRUPT;
        }
        before = after;
        if ((happened & wanted) != 0u) {
            return happened & wanted;
        }
    }
    return CHIPSET_RUN_FAULT;
}

uint32_t chipset_clock_rate(const Chipset *chipset)
{
    return chipset == NULL || chipset->rigel == NULL ? 0u : rigel_get_clock_hz(chipset->rigel) / 2u;
}

bool chipset_frame(const Chipset *chipset, struct ChipsetImage *frame)
{
    rigel_frame_t source;

    if (chipset == NULL || frame == NULL || chipset->rigel == NULL ||
        !rigel_get_raster_frame(chipset->rigel, &source) || source.pixels == NULL ||
        source.format != RIGEL_PIXEL_RGBA8888) {
        return false;
    }
    frame->pixels = source.pixels;
    frame->format = CHIPSET_PIXEL_XRGB32;
    frame->field = (source.flags & RIGEL_FRAME_INTERLACE_ODD) ? CHIPSET_FIELD_ODD :
        (source.flags & RIGEL_FRAME_INTERLACE_EVEN) ? CHIPSET_FIELD_EVEN : CHIPSET_FIELD_NONE;
    /* The raster frame has one size, borders included, and always high
     * resolution pixels: a program can move its display window from one line
     * to the next and the picture stays where it is. */
    frame->hires = true;
    frame->width = source.width;
    frame->height = source.height;
    frame->pitch = source.pitch;
    frame->number = source.frame_count;
    return true;
}

bool chipset_sound_rate(Chipset *chipset, uint32_t rate_hz)
{
    return chipset != NULL && chipset->rigel != NULL &&
        rigel_audio_set_rate(chipset->rigel, rate_hz);
}

uint32_t chipset_sound_read(Chipset *chipset, int16_t *out, uint32_t max_frames)
{
    if (chipset == NULL || chipset->rigel == NULL) {
        return 0u;
    }
    return rigel_audio_read(chipset->rigel, out, max_frames);
}

uint32_t chipset_serial_read(Chipset *chipset, struct ChipsetSerialWord *out, uint32_t max_words)
{
    rigel_serial_word_t words[64];
    uint32_t total = 0u, count;

    if (chipset == NULL || chipset->rigel == NULL || out == NULL) {
        return 0u;
    }
    do {
        count = max_words - total < 64u ? max_words - total : 64u;
        count = rigel_serial_read_tx(chipset->rigel, words, count);
        for (uint32_t i = 0; i < count; ++i, ++total) {
            out[total].time_cck = words[i].time;
            out[total].word = words[i].word;
            out[total].bits = words[i].bits;
        }
    } while (count != 0u);
    return total;
}

uint32_t chipset_serial_lost(const Chipset *chipset)
{
    return chipset == NULL || chipset->rigel == NULL ? 0u : rigel_serial_tx_lost(chipset->rigel);
}

uint32_t chipset_serial_write(Chipset *chipset, const uint16_t *words, uint32_t count)
{
    return chipset == NULL || chipset->rigel == NULL ? 0u :
        rigel_serial_write_rx(chipset->rigel, words, count);
}

bool chipset_key(Chipset *chipset, uint8_t code, bool pressed)
{
    return chipset != NULL && chipset->rigel != NULL && code <= 0x77u &&
        rigel_keyboard_inject(chipset->rigel, code, pressed);
}

bool chipset_port(Chipset *chipset, uint8_t port, uint16_t counters, uint8_t buttons)
{
    if (chipset == NULL || chipset->rigel == NULL || port > 1u) {
        return false;
    }
    rigel_input_set_joydat(chipset->rigel, port, counters);
    rigel_input_set_fire(chipset->rigel, port, (buttons & CHIPSET_BUTTON_FIRST) != 0);
    /* POTGOR has the right button in the Y line of a port and the middle one in X. */
    rigel_input_set_pot_button_y(chipset->rigel, port, (buttons & CHIPSET_BUTTON_SECOND) != 0);
    rigel_input_set_pot_button_x(chipset->rigel, port, (buttons & CHIPSET_BUTTON_THIRD) != 0);
    return true;
}

static enum ChipsetAccess access_result(rigel_mmio_result_t result)
{
    switch (result) {
    case RIGEL_MMIO_HANDLED: return CHIPSET_ACCESS_HANDLED;
    case RIGEL_MMIO_UNSUPPORTED: return CHIPSET_ACCESS_UNSUPPORTED;
    case RIGEL_MMIO_UNMAPPED: return CHIPSET_ACCESS_UNMAPPED;
    }
    return CHIPSET_ACCESS_ERROR;
}

enum ChipsetAccess chipset_read(Chipset *chipset, uint64_t time_cck,
    uint32_t address, uint8_t size, uint32_t *value)
{
    if (chipset == NULL || value == NULL) {
        return CHIPSET_ACCESS_ERROR;
    }
    if (chipset->rigel == NULL) {
        return CHIPSET_ACCESS_UNMAPPED;
    }
    if (!chipset_sync(chipset, time_cck)) {
        return CHIPSET_ACCESS_ERROR;
    }
    rigel_u32 result = 0;
    enum ChipsetAccess status = access_result(
        rigel_mmio_read(chipset->rigel, address, size, &result));
    /* CIA ICR reads can deassert IPL without a step event. */
    refresh_ipl(chipset);
    if (chipset->memory_fault) {
        return CHIPSET_ACCESS_ERROR;
    }
    if (status == CHIPSET_ACCESS_HANDLED) {
        *value = result;
    }
    return status;
}

enum ChipsetAccess chipset_write(Chipset *chipset, uint64_t time_cck,
    uint32_t address, uint8_t size, uint32_t value)
{
    if (chipset == NULL) {
        return CHIPSET_ACCESS_ERROR;
    }
    if (chipset->rigel == NULL) {
        return CHIPSET_ACCESS_UNMAPPED;
    }
    if (!chipset_sync(chipset, time_cck)) {
        return CHIPSET_ACCESS_ERROR;
    }
    enum ChipsetAccess status = access_result(
        rigel_mmio_write(chipset->rigel, address, size, value));
    refresh_ipl(chipset);
    return chipset->memory_fault ? CHIPSET_ACCESS_ERROR : status;
}
