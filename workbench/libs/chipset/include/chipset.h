#ifndef CHIPSET_H
#define CHIPSET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <rigel/rigel_events.h>

/* Private experiment, not a proposed chipset.library ABI. All calls and hooks
 * run on one host thread; hooks must not reenter or destroy the context. */
typedef struct Chipset Chipset;

enum ChipsetProfile {
    CHIPSET_PROFILE_EXISTING = 0,
    CHIPSET_PROFILE_RIGEL = 1
};

/* What ChipsetState asks of a host that follows chipset_must_sync(). A program cannot
 * tell the difference; docs/synchronization.md says why. */
enum ChipsetSync {
    CHIPSET_SYNC_EVENTS = 0,        /* only when the program could notice something */
    CHIPSET_SYNC_INSTRUCTIONS = 1   /* after each instruction and at each DMA slot: the
                                     * earlier way, kept to compare with */
};

enum ChipsetAccess {
    CHIPSET_ACCESS_UNMAPPED = 0,
    CHIPSET_ACCESS_HANDLED,
    CHIPSET_ACCESS_UNSUPPORTED,
    CHIPSET_ACCESS_ERROR
};

struct ChipsetConfig {
    enum ChipsetProfile profile;
    /* Borrowed byte array at guest address zero. The caller owns its lifetime.
     * This revision's ECS DMA window supports 512 KiB or 1 MiB here. */
    uint8_t *chip_ram;
    size_t chip_ram_size;
    enum ChipsetSync sync;
    void *opaque;
    /* Called after a DMA store, with the mapped guest address and byte count.
     * An execution engine must invalidate translations before resuming. */
    void (*dma_changed)(void *opaque, uint32_t address, uint32_t size);
    /* Current interrupt level, including deassertion. Delivery is host-owned.
     * Both hooks are mandatory for the explicit Rigel profile. */
    void (*set_ipl)(void *opaque, uint8_t level);
};

struct ChipsetState {
    uint64_t time_cck;
    uint64_t next_deadline_cck;
    uint32_t events; /* RIGEL_EVENT_* from the last sync/MMIO/reset operation */
    uint8_t ipl;
    bool memory_fault;
    bool follow;    /* what comes next cannot be told: synchronize after each instruction */
    uint16_t intena, intreq; /* as INTENAR and INTREQR read, without the cost */
};

enum ChipsetPixelFormat {
    CHIPSET_PIXEL_XRGB32 = 1
};

enum ChipsetField {
    CHIPSET_FIELD_NONE = 0, /* not interlaced */
    CHIPSET_FIELD_ODD,
    CHIPSET_FIELD_EVEN
};

/* The last completed frame: the visible part of the raster, whose size follows
 * the program's display window. A receiver must refuse a format it does not know.
 * CHIPSET_PIXEL_XRGB32 pixels are 0x00RRGGBB values in the host's byte
 * order (Rigel's documentation says 0xRRGGBBAA) and belong to the core. */
struct ChipsetImage {
    const uint32_t *pixels; /* valid until the next sync, access or reset */
    enum ChipsetPixelFormat format;
    enum ChipsetField field; /* the rows are always one field, not both */
    bool hires;             /* pixels half as wide; derived from the width */
    uint32_t width, height;
    uint32_t pitch;         /* bytes from one row to the next */
    uint64_t number;        /* gaps are frames nobody asked for */
};

/* Zeroed configuration leaves all accesses for the existing backend. Explicit
 * Rigel selection fails with NULL on bad config/allocation, without fallback. */
Chipset *chipset_open(const struct ChipsetConfig *config);
void chipset_close(Chipset *chipset);
void chipset_reset(Chipset *chipset); /* preserves caller's RAM */
struct ChipsetState chipset_state(const Chipset *chipset);

/* Absolute colour clocks from reset, supplied by the host, not instructions.
 * Reject backward time or a delta > UINT32_MAX without advancing the core.
 * This is not a scheduler: the host decides when to call it. The CPU may run ahead if the
 * host synchronizes to the CPU's time
 *  - before each register access, and before anything but DMA writes Chip RAM;
 *  - after each instruction for which chipset_must_sync() is true, in steps that end at
 *    chipset_next_stop(), with the state as of the last operation of any kind. */
bool chipset_sync(Chipset *chipset, uint64_t time_cck);

static inline bool chipset_must_sync(const struct ChipsetState *state, uint64_t cpu_cck)
{
    return state->follow || cpu_cck >= state->next_deadline_cck;
}

/* Where the next step on the way from now_cck to cpu_cck ends. */
static inline uint64_t chipset_next_stop(const struct ChipsetState *state, uint64_t now_cck, uint64_t cpu_cck)
{
    uint64_t next = state->next_deadline_cck;
    if (next <= now_cck || next > cpu_cck)
        next = cpu_cck;
    return next - now_cck > UINT32_MAX ? now_cck + UINT32_MAX : next;
}

/* For a host without a processor of its own kind: lets time pass until then, or until a
 * wanted CHIPSET_RUN_ event, and returns those that happened at the time reached. It stops
 * at the exact clock. An interrupt counts when an enabled source is raised, not while it
 * stays so. A memory fault ends it at once and is always reported. */
enum {
    CHIPSET_RUN_FRAME = 1u << 0,
    CHIPSET_RUN_INTERRUPT = 1u << 1,
    CHIPSET_RUN_FAULT = 1u << 2
};
uint32_t chipset_run(Chipset *chipset, uint64_t until_cck, uint32_t wanted);

/* Colour clocks in a second; 0 without a Rigel core. */
uint32_t chipset_clock_rate(const Chipset *chipset);

/* Ask after an operation reports RIGEL_EVENT_FRAME_READY. False without a
 * Rigel core, or when the display window of the frame is empty. */
bool chipset_frame(const Chipset *chipset, struct ChipsetImage *frame);

/* Sound as pairs of samples, left then right, on the chipset's own clock: with
 * the rate unchanged, frame n is the emulated time n / rate from the start.
 * 0 turns it off, as it is at first. Another rate takes effect at once and
 * without a break, so a host can follow its sound card. False without a Rigel
 * core or for a rate outside 8000 to 192000. */
bool chipset_sound_rate(Chipset *chipset, uint32_t rate_hz);
/* Moves up to max_frames pairs to out and returns how many. The core keeps 8192,
 * dropping the oldest: read at least once for each video frame. */
uint32_t chipset_sound_read(Chipset *chipset, int16_t *out, uint32_t max_frames);

/* The serial port as words with the time at which their last bit was sent. A word is as
 * the program wrote it to SERDAT: the data, then the stop bits. */
struct ChipsetSerialWord {
    uint64_t time_cck;
    uint16_t word;
    uint8_t bits;           /* bit times it took, with the start bit */
};
/* Moves up to max_words sent words to out and returns how many. The core keeps 1024;
 * chipset_serial_lost() counts those lost since the reset. Reading once for each video
 * frame is enough up to about 500000 baud. */
uint32_t chipset_serial_read(Chipset *chipset, struct ChipsetSerialWord *out, uint32_t max_words);
uint32_t chipset_serial_lost(const Chipset *chipset);
/* Sends words of 8 or 9 data bits to the program, at the rate it has set in SERPER;
 * this changes the next deadline. Returns how many were taken; 256 may wait. */
uint32_t chipset_serial_write(Chipset *chipset, const uint16_t *words, uint32_t count);

/* A key of the emulated keyboard, by its raw code (0 to 0x77), went down or up.
 * Report a held key once. The program receives the codes in this order over the
 * keyboard's serial line, each after it has acknowledged the one before; this
 * changes the next deadline. False without a Rigel core, for another code, or
 * while 32 are waiting: try again later. */
bool chipset_key(Chipset *chipset, uint8_t code, bool pressed);

/* The buttons of a controller: the first is the left mouse button or the fire
 * button, the second the right mouse button, the third the middle one. */
enum {
    CHIPSET_BUTTON_FIRST = 1,
    CHIPSET_BUTTON_SECOND = 2,
    CHIPSET_BUTTON_THIRD = 4
};

/* What the controller in port 0 (where the mouse goes) or port 1 (the joystick)
 * shows now: its direction counters as the program reads them in JOY0DAT or
 * JOY1DAT, Y in the high byte and X in the low one, and its buttons. A mouse
 * counts its movement in the two bytes; a joystick has right in bit 1, left in
 * bit 9, down in bit 0 exclusive-or bit 1 and up in bit 8 exclusive-or bit 9.
 * The values stay until the next call. False without a Rigel core or for
 * another port. */
bool chipset_port(Chipset *chipset, uint8_t port, uint16_t counters, uint8_t buttons);

/* Synchronize before MMIO, using CPU-visible addresses and logical big-endian
 * values. An unhandled read preserves *value. Only UNMAPPED permits forwarding
 * to another backend; UNSUPPORTED/ERROR must be handled by the host. Ordinary
 * Chip RAM accesses remain the host's responsibility. */
enum ChipsetAccess chipset_read(Chipset *chipset, uint64_t time_cck,
    uint32_t address, uint8_t size, uint32_t *value);
enum ChipsetAccess chipset_write(Chipset *chipset, uint64_t time_cck,
    uint32_t address, uint8_t size, uint32_t value);

#endif
