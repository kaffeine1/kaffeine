#ifndef CHIPSET_MIDI_STREAM_H
#define CHIPSET_MIDI_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Puts the bytes of a MIDI cable together into complete messages, without changing
 * them. No AROS code, so Linux can test it. It knows the form of messages, and
 * nothing of notes or instruments. */

#define MIDI_SYSEX_MOST 65536u  /* longer ones are dropped, and counted */

struct MidiStream {
    uint8_t status;             /* running status, or 0 */
    uint8_t data[2];
    uint8_t have, need;
    bool in_sysex, too_long;
    uint8_t *sysex;             /* MIDI_SYSEX_MOST bytes, the caller's */
    uint32_t sysex_length;
    uint32_t stray;             /* bytes that belong to no message */
    uint32_t cut;               /* SysEx messages without an end, or too long */
};

struct MidiMessage {
    uint8_t bytes[3];           /* a short message, with its status byte */
    uint8_t length;             /* 1 to 3; or 0 for SysEx */
    const uint8_t *sysex;       /* F0 to F7; valid until the next byte */
    uint32_t sysex_length;
};

void midi_stream_reset(struct MidiStream *stream, uint8_t *sysex);
/* True when this byte completed a message. */
bool midi_stream_byte(struct MidiStream *stream, uint8_t byte, struct MidiMessage *message);

#endif
