#include "chipset_midi.h"
#include "chipset_midi_stream.h"

#include <devices/timer.h>
#include <dos/dostags.h>
#include <exec/memory.h>
#include <midi/camd.h>
#include <proto/camd.h>
#include <proto/dos.h>
#include <proto/exec.h>

/* The sound has a timer base of its own, in its own process. */
static struct Device *midi_timer;
#define __NOLIBBASE__
#define TimerBase midi_timer
#include <proto/timer.h>

struct Library *CamdBase;

#define QUEUE 16384u            /* a power of two; over five seconds of MIDI */
#define CCK_PER_SECOND 3546895u /* PAL */

struct TimedByte {
    uint32_t due;               /* microseconds */
    uint8_t byte;
};

struct ChipsetMidi {
    struct TimedByte queue[QUEUE];
    volatile uint32_t written, taken;   /* run freely; one task adds to each */
    struct Task *owner, *sender;
    ULONG owner_signal, data_signal;    /* masks */
    const char *reason;
    CONST_STRPTR cluster;
    ULONG delay;                        /* microseconds */
    BOOL heard;
    volatile BOOL quit;
    BOOL started;
    uint32_t base;                      /* real minus emulated time, smoothed */
    ULONG lost, messages, sysex_messages, latest;
    UWORD channels;                     /* a bit for each that was used */
    struct MidiStream stream;
    uint8_t sysex[MIDI_SYSEX_MOST];
};

static uint32_t microseconds(void)
{
    struct EClockVal now;
    ULONG frequency = ReadEClock(&now);

    return (uint32_t)((((UQUAD)now.ev_hi << 32) | now.ev_lo) * 1000000 / frequency);
}

static void send_byte(struct ChipsetMidi *shared, struct MidiLink *link, uint8_t byte)
{
    struct MidiMessage message;

    if (!midi_stream_byte(&shared->stream, byte, &message))
        return;
    if (message.length == 0) {
        shared->sysex_messages++;
        PutSysEx(link, (UBYTE *)message.sysex);
        return;
    }
    if (message.bytes[0] < 0xf0)
        shared->channels |= 1u << (message.bytes[0] & 15);
    shared->messages++;
    PutMidi(link, (ULONG)message.bytes[0] << 24 | (ULONG)message.bytes[1] << 16 | (ULONG)message.bytes[2] << 8);
}

static void forward(struct ChipsetMidi *shared, struct MidiLink *link, struct timerequest *timer, struct MsgPort *port)
{
    BOOL waiting = FALSE;

    while (!shared->quit || shared->taken != shared->written) {
        while (shared->taken != shared->written) {
            __sync_synchronize();
            struct TimedByte *next = &shared->queue[shared->taken % QUEUE];
            int32_t early = (int32_t)(next->due - microseconds());
            if (early > 300) {
                if (!waiting) {
                    timer->tr_node.io_Command = TR_ADDREQUEST;
                    timer->tr_time.tv_secs = early / 1000000;
                    timer->tr_time.tv_micro = early % 1000000;
                    SendIO(&timer->tr_node);
                    waiting = TRUE;
                }
                break;
            }
            if (-early > (int32_t)shared->latest)
                shared->latest = -early;
            send_byte(shared, link, next->byte);
            __sync_synchronize();
            shared->taken++;
        }
        if (shared->quit && shared->taken == shared->written)
            break;
        Wait((1UL << port->mp_SigBit) | shared->data_signal);
        if (waiting && CheckIO(&timer->tr_node)) {
            WaitIO(&timer->tr_node);
            waiting = FALSE;
        }
    }
    if (waiting) {
        AbortIO(&timer->tr_node);
        WaitIO(&timer->tr_node);
    }
    /* A program that is ended may leave notes sounding: pedal up, all notes off. */
    for (ULONG channel = 0; channel < 16; channel++)
        if (shared->channels & 1u << channel) {
            PutMidi(link, (0xb0UL | channel) << 24 | 64UL << 16);
            PutMidi(link, (0xb0UL | channel) << 24 | 123UL << 16);
        }
}

static void sender(void)
{
    struct ChipsetMidi *shared = FindTask(NULL)->tc_UserData;
    struct MsgPort *port = CreateMsgPort();
    struct timerequest *timer = (struct timerequest *)CreateIORequest(port, sizeof(*timer));
    struct MidiNode *node = NULL;
    BYTE bit = AllocSignal(-1);

    CamdBase = OpenLibrary((CONST_STRPTR)"camd.library", 40);
    if (CamdBase == NULL) {
        shared->reason = "camd.library could not be opened";
    } else if (timer == NULL || bit < 0) {
        shared->reason = "no memory for MIDI";
    } else if (OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_MICROHZ, &timer->tr_node, 0) != 0) {
        shared->reason = "timer.device could not be opened";
    } else {
        struct TagItem names[] = {{MIDI_Name, (IPTR)"ChipsetRun"}, {TAG_DONE, 0}};
        struct TagItem place[] = {{MLINK_Location, (IPTR)shared->cluster}, {TAG_DONE, 0}};
        struct MidiLink *link = NULL;

        midi_timer = timer->tr_node.io_Device;
        if ((node = CreateMidiA(names)) != NULL)
            link = AddMidiLinkA(node, MLTYPE_Sender, place);
        if (link == NULL) {
            shared->reason = "CAMD does not accept that MIDI destination";
        } else {
            shared->heard = MidiLinkConnected(link);
            shared->data_signal = 1UL << bit;
            shared->sender = FindTask(NULL);
            Signal(shared->owner, shared->owner_signal);
            forward(shared, link, timer, port);
            RemoveMidiLink(link);
        }
        if (node != NULL)
            DeleteMidi(node);
        CloseDevice(&timer->tr_node);
    }
    if (CamdBase != NULL)
        CloseLibrary(CamdBase);
    if (bit >= 0)
        FreeSignal(bit);
    DeleteIORequest(&timer->tr_node);
    DeleteMsgPort(port);
    /* The owner frees everything, this code included, once this process is gone. */
    Forbid();
    shared->sender = NULL;
    Signal(shared->owner, shared->owner_signal);
}

struct ChipsetMidi *chipset_midi_open(CONST_STRPTR cluster, ULONG delay, BOOL *heard, const char **reason)
{
    struct ChipsetMidi *shared = AllocVec(sizeof(*shared), MEMF_PUBLIC | MEMF_CLEAR);
    BYTE bit = AllocSignal(-1);

    *reason = "no memory for MIDI";
    if (shared == NULL || bit < 0) {
        if (bit >= 0)
            FreeSignal(bit);
        FreeVec(shared);
        return NULL;
    }
    midi_stream_reset(&shared->stream, shared->sysex);
    shared->owner = FindTask(NULL);
    shared->owner_signal = 1UL << bit;
    shared->cluster = cluster;
    shared->delay = delay * 1000;
    shared->reason = "its process could not be started";
    /* As the sound: little to do, but in time. */
    struct Process *process = CreateNewProcTags(
        NP_Entry, (IPTR)sender,
        NP_Name, (IPTR)"ChipsetRun MIDI",
        NP_Priority, shared->owner->tc_Node.ln_Pri + 5,
        NP_StackSize, 65536,
        NP_UserData, (IPTR)shared,
        TAG_DONE);
    if (process != NULL)
        Wait(shared->owner_signal);
    if (shared->sender == NULL) {
        *reason = shared->reason;
        FreeSignal(bit);
        FreeVec(shared);
        return NULL;
    }
    *heard = shared->heard;
    return shared;
}

/* Frames arrive a little early or late, often in pairs, while the words inside them have
 * exact times. So the distance between the two clocks is followed slowly; only a jump,
 * after a delay that ChipsetRun has given up, is taken over at once. */
void chipset_midi_write(struct ChipsetMidi *shared, const struct ChipsetSerialWord *words,
    ULONG count, uint64_t time_cck)
{
    uint32_t emulated = (uint32_t)(time_cck * 1000000u / CCK_PER_SECOND);
    int32_t change = (int32_t)(microseconds() - emulated - shared->base);

    if (!shared->started || change > 100000 || change < -100000)
        shared->base += change;
    else
        shared->base += change / 32;
    shared->started = TRUE;
    for (ULONG i = 0; i < count; i++) {
        if (shared->written - shared->taken >= QUEUE) {
            shared->lost += count - i;
            break;
        }
        struct TimedByte *next = &shared->queue[shared->written % QUEUE];
        next->byte = (uint8_t)words[i].word;
        next->due = shared->base + shared->delay +
            (uint32_t)(words[i].time_cck * 1000000u / CCK_PER_SECOND);
        __sync_synchronize();
        shared->written++;
    }
    if (count != 0)
        Signal(shared->sender, shared->data_signal);
}

void chipset_midi_close(struct ChipsetMidi *shared, struct ChipsetMidiTotals *totals)
{
    /* A program's leftover signal must not pass for the sender's. */
    SetSignal(0, shared->owner_signal);
    shared->quit = TRUE;
    Signal(shared->sender, shared->data_signal);
    while (shared->sender != NULL)
        Wait(shared->owner_signal);
    totals->messages = shared->messages;
    totals->sysex = shared->sysex_messages;
    totals->lost = shared->lost;
    totals->stray = shared->stream.stray;
    totals->cut = shared->stream.cut;
    totals->latest = shared->latest;
    FreeSignal(__builtin_ctz(shared->owner_signal));
    FreeVec(shared);
}
