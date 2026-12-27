#include "chipset_sound.h"
#include "chipset_sound_queue.h"
#include "chipset_sound_ring.h"
#include "chipset_trace.h"

#include <devices/ahi.h>
#include <dos/dostags.h>
#include <exec/memory.h>
#include <proto/ahi.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/timer.h>
#include <proto/utility.h>
#include <aros/asmcall.h>
#include <utility/hooks.h>
#include <stdlib.h>
#include <strings.h>

struct Device *TimerBase;
struct Library *AHIBase;

static uint32_t microseconds(void)
{
    struct EClockVal now;
    ULONG frequency = ReadEClock(&now);

    return (uint32_t)((((UQUAD)now.ev_hi << 32) | now.ev_lo) * 1000000 / frequency);
}

/* How sound reaches AHI. BLOCKS40 is what ChipsetRun does, and needs only what AHI
 * documents. The variable CHIPSETRUN_SOUND chooses another: "blocks", the 30 ms of before,
 * to compare; "ring", an experiment; "hook", rejected because it takes the sound card for
 * itself. See docs/sound-buffering.md. */
enum Strategy { BLOCKS40, BLOCKS, RING, HOOK };
static const char *const strategies[] = {"blocks40", "blocks", "ring", "hook"};

#define HALF (SOUND_QUEUE / 2u)     /* RING: 186 ms in each request */
#define PASS (SOUND_RATE / 50u)     /* HOOK: what AHI mixes at once */

struct ChipsetSound {
    enum Strategy strategy;
    struct SoundRing ring;          /* RING and HOOK. Forbid() while using it */
    struct AHIRequest *requests[2]; /* RING: each plays one half of the ring, in turn */
    uint32_t start[2];              /* the place in time of each half's first sample */
    BOOL out[2];
    int older;                      /* the request that ends first */
    int16_t pass[PASS * 2];         /* HOOK */
    struct SoundQueue queue;
    struct Task *owner, *player;
    ULONG owner_signal, data_signal;    /* masks */
    const char *reason;
    BOOL silence;
    volatile BOOL quit, playing;
    LONG error;
    ULONG blocks, gaps;
    volatile uint32_t silent_time;      /* microseconds, see chipset_sound_silence() */
    int16_t samples[2][SOUND_BLOCK_MOST * 2];
};

/* Sound is queued behind the other request when that one is still out. AHI's
 * device follows one link only, so more than two requests would not play. */
static void send(struct AHIRequest *request, int16_t *samples, ULONG count,
    struct AHIRequest *other)
{
    request->ahir_Std.io_Message.mn_Node.ln_Pri = 0;
    request->ahir_Std.io_Command = CMD_WRITE;
    request->ahir_Std.io_Data = samples;
    request->ahir_Std.io_Length = count * 4;
    request->ahir_Std.io_Offset = 0;
    request->ahir_Type = AHIST_S16S;
    request->ahir_Frequency = SOUND_RATE;
    request->ahir_Volume = 0x10000;
    request->ahir_Position = 0x8000;
    request->ahir_Link = other;
    SendIO((struct IORequest *)request);
}

static void play(struct ChipsetSound *shared, struct MsgPort *port, struct AHIRequest *requests[2])
{
    BOOL out[2] = {FALSE, FALSE};
    uint32_t silent_since = 0;
    int next = 0;                       /* they are sent, and return, in turn */

    while (!shared->quit) {
        struct AHIRequest *done;

        Wait((1UL << port->mp_SigBit) | shared->data_signal);
        while ((done = (struct AHIRequest *)GetMsg(port)) != NULL) {
            out[done == requests[1]] = FALSE;
            if (done->ahir_Std.io_Error != 0)
                shared->error = done->ahir_Std.io_Error;
            sound_queue_block_played(&shared->queue, microseconds());
            shared->blocks++;
            TRACE('D', done == requests[1], sound_queue_waiting(&shared->queue));
        }
        if (shared->quit || shared->error != 0) {
            shared->playing = FALSE;
            continue;
        }
        if (shared->playing && !out[0] && !out[1]) {
            shared->playing = FALSE;
            shared->gaps++;
            silent_since = microseconds();
            TRACE('G', shared->gaps, sound_queue_waiting(&shared->queue));
        }
        if (!shared->playing) {
            if (sound_queue_waiting(&shared->queue) < SOUND_TARGET)
                continue;
            uint32_t now = microseconds();
            if (shared->gaps != 0)
                shared->silent_time += now - silent_since;
            sound_queue_block_started(&shared->queue, now);
            shared->playing = TRUE;
        }
        while (!out[next] && sound_queue_take(&shared->queue, shared->samples[next])) {
            send(requests[next], shared->samples[next], shared->queue.block, out[!next] ? requests[!next] : NULL);
            out[next] = TRUE;
            TRACE('S', next, shared->queue.skipped);
            next = !next;
        }
    }
    /* The later one first: it may be waiting for the other. */
    for (int i = 0; i < 2; i++) {
        next = !next;
        if (out[next]) {
            AbortIO((struct IORequest *)requests[next]);
            WaitIO((struct IORequest *)requests[next]);
        }
    }
}

/* RING. ahi.device keeps io_Actual of a request that plays up to date after each pass.
 * Called under Forbid(). */
static uint32_t mixer_position(const struct ChipsetSound *shared)
{
    for (int i = 0; i < 2; i++) {
        int which = i == 0 ? !shared->older : shared->older;
        ULONG done = *(volatile ULONG *)&shared->requests[which]->ahir_Std.io_Actual;
        if (shared->out[which] && (done != 0 || i == 1))
            return shared->start[which] + (done < HALF ? done : HALF);
    }
    return shared->ring.position;
}

static void send_half(struct ChipsetSound *shared, int which)
{
    struct AHIRequest *request = shared->requests[which];

    request->ahir_Std.io_Actual = 0;
    shared->out[which] = TRUE;
    send(request, shared->ring.frames[which * HALF], HALF, shared->out[!which] ? shared->requests[!which] : NULL);
}

static void play_ring(struct ChipsetSound *shared, struct MsgPort *port)
{
    struct AHIRequest *done;

    while (!shared->quit) {
        Wait((1UL << port->mp_SigBit) | shared->data_signal);
        Forbid();
        while ((done = (struct AHIRequest *)GetMsg(port)) != NULL) {
            int which = done == shared->requests[1];
            shared->out[which] = FALSE;
            shared->blocks++;
            if (done->ahir_Std.io_Error != 0)
                shared->error = done->ahir_Std.io_Error;
            sound_ring_moved(&shared->ring, shared->start[which] + HALF);
            shared->older = !which;
            shared->start[which] += SOUND_QUEUE;
            if (shared->playing && !shared->quit && shared->error == 0 && shared->out[!which])
                send_half(shared, which);
        }
        if (shared->error != 0) {
            shared->playing = FALSE;
        } else if (!shared->out[0] && !shared->out[1]) {
            if (shared->playing) {          /* this task was held up for 186 ms */
                sound_ring_reset(&shared->ring);
                shared->gaps++;
                shared->playing = FALSE;
            } else if (shared->ring.written >= SOUND_TARGET) {
                shared->start[0] = shared->older = 0;
                shared->start[1] = HALF;
                send_half(shared, 0);
                send_half(shared, 1);
                shared->playing = TRUE;
            }
        }
        Permit();
    }
    for (int i = 0; i < 2; i++) {
        int which = i == 0 ? !shared->older : shared->older;
        if (shared->out[which]) {
            AbortIO((struct IORequest *)shared->requests[which]);
            WaitIO((struct IORequest *)shared->requests[which]);
        }
    }
}

/* HOOK. AHI calls this before each pass. */
AROS_UFH3S(IPTR, before_pass,
    AROS_UFHA(struct Hook *, hook, A0),
    AROS_UFHA(struct AHIAudioCtrl *, control, A2),
    AROS_UFHA(APTR, unused, A1))
{
    AROS_USERFUNC_INIT
    struct ChipsetSound *shared = hook->h_Data;

    (void)control;
    (void)unused;
    if (shared->playing) {
        sound_ring_take(&shared->ring, shared->pass, PASS);
        shared->blocks++;
    }
    return 0;
    AROS_USERFUNC_EXIT
}

static void play_hook(struct ChipsetSound *shared)
{
    struct Hook hook = {.h_Entry = (HOOKFUNC)before_pass, .h_Data = shared};
    struct AHISampleInfo sample = {AHIST_S16S, shared->pass, PASS};
    ULONG rate = 0;
    struct AHIAudioCtrl *control = AHI_AllocAudio(AHIA_AudioID, AHI_DEFAULT_ID, AHIA_MixFreq, SOUND_RATE,
        AHIA_Channels, 1, AHIA_Sounds, 1, AHIA_PlayerFunc, (IPTR)&hook, AHIA_PlayerFreq, 50 << 16,
        AHIA_MinPlayerFreq, 50 << 16, AHIA_MaxPlayerFreq, 50 << 16, TAG_DONE);

    if (control == NULL) {
        shared->reason = "AHI's sound card is in use by another program";
        return;
    }
    AHI_ControlAudio(control, AHIC_MixFreq_Query, (IPTR)&rate, TAG_DONE);
    if (rate != SOUND_RATE || AHI_LoadSound(0, AHIST_DYNAMICSAMPLE, &sample, control) != AHIE_OK) {
        shared->reason = "AHI's sound card does not suit the experiment";
    } else if (AHI_ControlAudio(control, AHIC_Play, TRUE, TAG_DONE) != AHIE_OK) {
        shared->reason = "AHI's sound output does not play";
    } else {
        AHI_SetFreq(0, SOUND_RATE, control, AHISF_IMM);
        AHI_SetVol(0, 0x10000, 0x8000, control, AHISF_IMM);
        AHI_SetSound(0, 0, 0, 0, control, AHISF_IMM);
        shared->player = FindTask(NULL);
        Signal(shared->owner, shared->owner_signal);
        while (!shared->quit) {
            Wait(shared->data_signal);
            if (!shared->playing && shared->ring.written >= SOUND_TARGET)
                shared->playing = TRUE;
        }
        AHI_ControlAudio(control, AHIC_Play, FALSE, TAG_DONE);
    }
    AHI_FreeAudio(control);
}

/* TRUE when some mode belongs to a driver that is heard. */
static BOOL audible(void)
{
    ULONG mode = AHI_INVALID_ID;

    while ((mode = AHI_NextAudioID(mode)) != (ULONG)AHI_INVALID_ID) {
        char driver[32] = "";
        AHI_GetAudioAttrs(mode, NULL, AHIDB_BufferLen, sizeof(driver),
            AHIDB_Driver, (IPTR)driver, TAG_DONE);
        if (driver[0] != 0 && strcasecmp(driver, "void") != 0)
            return TRUE;
    }
    return FALSE;
}

/* A block of silence shows whether the card plays, before the program starts. It
 * also takes the start: PulseAudio may need two seconds for it. */
static BOOL card_plays(struct ChipsetSound *shared, struct AHIRequest *request)
{
    send(request, shared->samples[0], SOUND_BLOCK, NULL);
    for (int i = 0; i < 5 * TICKS_PER_SECOND && !CheckIO((struct IORequest *)request); i++)
        Delay(1);
    if (!CheckIO((struct IORequest *)request))
        AbortIO((struct IORequest *)request);
    return WaitIO((struct IORequest *)request) == 0;
}

static void player(void)
{
    struct ChipsetSound *shared = FindTask(NULL)->tc_UserData;
    struct MsgPort *port = CreateMsgPort();
    struct AHIRequest *requests[2] = {
        (struct AHIRequest *)CreateIORequest(port, sizeof(struct AHIRequest)),
        (struct AHIRequest *)CreateIORequest(port, sizeof(struct AHIRequest))
    };
    struct timerequest timer = {0};
    BYTE bit = AllocSignal(-1);

    if (port == NULL || requests[0] == NULL || requests[1] == NULL || bit < 0) {
        shared->reason = "no memory for the sound";
    } else if (OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_VBLANK, &timer.tr_node, 0) != 0) {
        shared->reason = "timer.device could not be opened";
    } else {
        TimerBase = timer.tr_node.io_Device;
        requests[0]->ahir_Version = 4;
        if (OpenDevice((CONST_STRPTR)AHINAME, shared->strategy == HOOK ? AHI_NO_UNIT : AHI_DEFAULT_UNIT, (struct IORequest *)requests[0], 0) != 0) {
            shared->reason = "ahi.device has no usable sound output; see the AHI preferences";
        } else {
            AHIBase = (struct Library *)requests[0]->ahir_Std.io_Device;
            *requests[1] = *requests[0];
            if (!shared->silence && !audible()) {
                shared->reason = "AHI has no sound card, only its silent mode";
            } else if (shared->strategy == HOOK) {
                shared->data_signal = 1UL << bit;
                play_hook(shared);
            } else if (!card_plays(shared, requests[0])) {
                shared->reason = "AHI's sound output does not play";
            } else {
                shared->data_signal = 1UL << bit;
                shared->player = FindTask(NULL);
                Signal(shared->owner, shared->owner_signal);
                shared->requests[0] = requests[0];
                shared->requests[1] = requests[1];
                if (shared->strategy == RING)
                    play_ring(shared, port);
                else
                    play(shared, port, requests);
            }
            CloseDevice((struct IORequest *)requests[0]);
        }
        CloseDevice(&timer.tr_node);
    }
    if (bit >= 0)
        FreeSignal(bit);
    DeleteIORequest((struct IORequest *)requests[1]);
    DeleteIORequest((struct IORequest *)requests[0]);
    DeleteMsgPort(port);
    /* The owner frees everything, this code included, once this process is gone. */
    Forbid();
    shared->player = NULL;
    Signal(shared->owner, shared->owner_signal);
}

struct ChipsetSound *chipset_sound_open(BOOL silence, const char **reason)
{
    struct ChipsetSound *shared = AllocVec(sizeof(*shared), MEMF_PUBLIC | MEMF_CLEAR);
    BYTE bit = AllocSignal(-1);

    *reason = "no memory for the sound";
    if (shared == NULL || bit < 0) {
        if (bit >= 0)
            FreeSignal(bit);
        FreeVec(shared);
        return NULL;
    }
    char name[16];
    if (GetVar((CONST_STRPTR)"CHIPSETRUN_SOUND", (STRPTR)name, sizeof(name), 0) > 0) {
        while (shared->strategy <= HOOK && strcasecmp(name, strategies[shared->strategy]) != 0)
            shared->strategy++;
        if (shared->strategy > HOOK) {
            *reason = "CHIPSETRUN_SOUND must be blocks, blocks40, ring or hook";
            FreeSignal(bit);
            FreeVec(shared);
            return NULL;
        }
    }
    sound_queue_reset(&shared->queue);
    if (shared->strategy == BLOCKS40)
        shared->queue.block = SOUND_BLOCK_MOST;
    shared->owner = FindTask(NULL);
    shared->owner_signal = 1UL << bit;
    shared->silence = silence;
    shared->reason = "its process could not be started";
    /* Above the program and the window: it has little to do, but in time. */
    struct Process *process = CreateNewProcTags(
        NP_Entry, (IPTR)player,
        NP_Name, (IPTR)"ChipsetRun sound",
        NP_Priority, shared->owner->tc_Node.ln_Pri + 5,
        NP_StackSize, 65536,
        NP_UserData, (IPTR)shared,
        TAG_DONE);
    if (process != NULL)
        Wait(shared->owner_signal);
    if (shared->player == NULL) {
        *reason = shared->reason;
        FreeSignal(bit);
        FreeVec(shared);
        return NULL;
    }
    return shared;
}

ULONG chipset_sound_write(struct ChipsetSound *shared, const int16_t *frames, ULONG count)
{
    if (shared->strategy >= RING) {
        Forbid();                   /* also keeps AHI's mixer out, a task like any other */
        if (shared->strategy == RING && shared->playing)
            sound_ring_moved(&shared->ring, mixer_position(shared));
        sound_ring_write(&shared->ring, frames, count);
        int32_t unplayed = (int32_t)(shared->ring.written - shared->ring.position);
        Permit();
        if (!shared->playing) {
            Signal(shared->player, shared->data_signal);
            return shared->queue.rate;
        }
        return sound_queue_steer_by(&shared->queue, (int64_t)unplayed - (int64_t)SOUND_TARGET);
    }
    sound_queue_write(&shared->queue, frames, count);
    Signal(shared->player, shared->data_signal);
    return shared->playing ? sound_queue_steer(&shared->queue, microseconds()) : shared->queue.rate;
}

uint32_t chipset_sound_silence(const struct ChipsetSound *shared)
{
    return shared->silent_time;
}

BOOL chipset_sound_playing(const struct ChipsetSound *shared)
{
    return shared->playing;
}

void chipset_sound_close(struct ChipsetSound *shared, struct ChipsetSoundTotals *totals)
{
    /* A program's leftover signal must not pass for the player's. */
    SetSignal(0, shared->owner_signal);
    shared->quit = TRUE;
    Signal(shared->player, shared->data_signal);
    while (shared->player != NULL)
        Wait(shared->owner_signal);
    totals->played = shared->blocks * (shared->queue.block * 1000 / SOUND_RATE);
    totals->gaps = shared->gaps;
    totals->dropped = (shared->queue.dropped + shared->queue.skipped) / (SOUND_RATE / 1000);
    if (shared->strategy >= RING) {
        totals->played = shared->ring.position / (SOUND_RATE / 1000);
        totals->gaps += shared->ring.gaps;
        totals->dropped = shared->ring.dropped / (SOUND_RATE / 1000);
    }
    totals->lowest = shared->queue.lowest;
    totals->highest = shared->queue.highest;
    totals->error = shared->error;
    FreeSignal(__builtin_ctz(shared->owner_signal));
    FreeVec(shared);
}
