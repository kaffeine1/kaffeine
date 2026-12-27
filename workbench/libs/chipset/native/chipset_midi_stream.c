#include "chipset_midi_stream.h"

#include <string.h>

void midi_stream_reset(struct MidiStream *stream, uint8_t *sysex)
{
    memset(stream, 0, sizeof(*stream));
    stream->sysex = sysex;
}

/* Data bytes that follow a status byte, except F0 and F7. */
static uint8_t data_bytes(uint8_t status)
{
    if (status < 0xf0)
        return (status & 0xe0) == 0xc0 ? 1 : 2;     /* C and D: program, pressure */
    return status == 0xf2 ? 2 : status == 0xf1 || status == 0xf3 ? 1 : 0;
}

static bool complete(struct MidiStream *stream, struct MidiMessage *message)
{
    message->bytes[0] = stream->status;
    message->bytes[1] = stream->data[0];
    message->bytes[2] = stream->data[1];
    message->length = stream->need + 1u;
    stream->have = 0;
    if (stream->status >= 0xf0)
        stream->status = 0;             /* these have no running status */
    return true;
}

bool midi_stream_byte(struct MidiStream *stream, uint8_t byte, struct MidiMessage *message)
{
    memset(message, 0, sizeof(*message));
    if (byte >= 0xf8) {                 /* real time: anywhere, and disturbs nothing */
        message->bytes[0] = byte;
        message->length = 1;
        return true;
    }
    if (byte == 0xf7 && stream->in_sysex) {
        stream->in_sysex = false;
        if (stream->too_long || stream->sysex_length >= MIDI_SYSEX_MOST) {
            stream->cut++;
            return false;
        }
        stream->sysex[stream->sysex_length++] = byte;
        message->sysex = stream->sysex;
        message->sysex_length = stream->sysex_length;
        return true;
    }
    if (byte >= 0x80) {
        if (stream->in_sysex)
            stream->cut++;
        stream->stray += stream->have;
        stream->in_sysex = stream->too_long = false;
        stream->have = 0;
        stream->status = 0;
        if (byte == 0xf0) {
            stream->in_sysex = true;
            stream->sysex[0] = byte;
            stream->sysex_length = 1;
        } else if (byte == 0xf7 || byte == 0xf4 || byte == 0xf5) {
            stream->stray++;
        } else {
            stream->status = byte;
            stream->data[0] = stream->data[1] = 0;
            stream->need = data_bytes(byte);
            if (stream->need == 0)
                return complete(stream, message);
        }
        return false;
    }
    if (stream->in_sysex) {
        if (stream->sysex_length < MIDI_SYSEX_MOST)
            stream->sysex[stream->sysex_length++] = byte;
        else
            stream->too_long = true;
        return false;
    }
    if (stream->status == 0) {
        stream->stray++;
        return false;
    }
    stream->data[stream->have++] = byte;
    return stream->have == stream->need && complete(stream, message);
}
