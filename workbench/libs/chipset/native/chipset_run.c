/* Explicit opt-in for one unmodified 68k executable and its guest context.
 * The native command owns its local variables; the invoking Shell is untouched. */
#include <dos/rdargs.h>
#include <dos/var.h>
#include <dos/dostags.h>
#include <dos/doshunks.h>
#include <dos/dosextens.h>
#include <aros/libcall.h>
#include <aros/macros.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/m68kemu.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chipset_midi.h"
#include "chipset_sound.h"
#include "chipset_window.h"
#include "chipset_trace.h"

static struct Library *ChipsetBase;

/* Sound leaves AHI about this many video frames after it was made, as measured by
 * scripts/measure-playback.py. The picture waits as long, so that the two meet.
 * Without sound, nothing waits. */
#define PICTURE_DELAY 6

/* Without sound to meet, MIDI waits only for a frame and its variations. */
#define MIDI_DELAY 40       /* milliseconds */

/* How long the processes of a program that must end may take for it. */
#define END_SECONDS 5

struct HeldPicture {
    struct ChipsetImage frame;
    uint32_t *pixels;
    size_t size;
    BOOL shown;             /* something was displayed */
};

struct Playback {
    struct ChipsetWindow *window;
    struct ChipsetSound *sound;
    struct ChipsetMidi *midi;
    ULONG serial_lost;
    struct ChipsetFrameSink sink;
    struct HeldPicture held[PICTURE_DELAY];
    ULONG frames;
    uint64_t time_cck;
    uint64_t limit_cck;     /* emulated time to end at, or 0 */
    LONG first, start;      /* ticks: the first frame, and emulated time zero */
    LONG waited, behind;    /* ticks: spent waiting, and given up */
    BOOL broken;            /* ended by Ctrl-C */
    BOOL stalled;           /* ended by LIMIT, in real time */
    BOOL give_time;         /* experiment: see give_silence() */
    LONG given;             /* ticks: given up during the present gap in the sound */
    uint32_t silence;       /* microseconds: what give_silence() has dealt with */
};

#define CCK_PER_SECOND 3546895u     /* PAL */

/* One program at a time. Its sink is registered for every run, also when nothing is
 * shown, to know that the program was given this library's chips. */
static struct Playback playback;

static void receive(BOOL add)
{
    AROS_LC2(ULONG, ChipsetExperimentFrames,
        AROS_LCA(APTR, &playback.sink, A0), AROS_LCA(ULONG, add, D0),
        struct Library *, ChipsetBase, CHIPSET_EXPERIMENT_FRAMES, Chipset);
}

/* How many programs of the sink still have their chips. */
static ULONG programs(ULONG what)
{
    return AROS_LC2(ULONG, ChipsetExperimentPrograms,
        AROS_LCA(APTR, &playback.sink, A0), AROS_LCA(ULONG, what, D0),
        struct Library *, ChipsetBase, CHIPSET_EXPERIMENT_PROGRAMS, Chipset);
}

static LONG ticks_now(void)
{
    struct DateStamp now;
    DateStamp(&now);
    return ((now.ds_Days % 365) * 1440 + now.ds_Minute) * 60 * TICKS_PER_SECOND + now.ds_Tick;
}

/* Holds a program that is ahead of a PAL Amiga. Short delays are caught up; one
 * that falls a tenth of a second behind goes on from there. */
static void keep_time(struct Playback *playback, uint64_t time_cck)
{
    LONG now = ticks_now();
    LONG emulated = (LONG)(time_cck * TICKS_PER_SECOND / CCK_PER_SECOND);

    if (playback->frames++ == 0) {
        playback->first = now;
        playback->start = now - emulated;
    }
    LONG ahead = playback->start + emulated - now;
    if (ahead < -TICKS_PER_SECOND / 10 || ahead > TICKS_PER_SECOND) {
        playback->behind -= ahead;
        if (playback->sound != NULL && !chipset_sound_playing(playback->sound))
            playback->given -= ahead;
        playback->start = now - emulated;
    } else if (ahead > 0 && FindTask(NULL)->tc_Node.ln_Type == NT_PROCESS) {
        playback->waited += ahead;
        Delay(ahead);
    }
}

/* After a gap the card has been silent, yet the sound of that time is still made. By
 * catching up with real time, the program would end up ahead of what is heard, until
 * the surplus is cut. Instead real time is taken to have stood still for the silence,
 * and the program goes on from there. Nothing that is emulated changes: only the
 * real time at which the emulated time zero is taken to have been. */
static void give_silence(struct Playback *playback, uint64_t time_cck)
{
    const uint32_t tick = 1000000 / TICKS_PER_SECOND;
    uint32_t silence = chipset_sound_silence(playback->sound) - playback->silence;

    if (silence < tick)
        return;                             /* no new gap, or a rest of the last one */
    LONG ticks = silence / tick;
    playback->silence += ticks * tick;
    ticks -= playback->given;               /* keep_time() was first */
    playback->given = 0;
    if (ticks > 0) {
        playback->start += ticks;
        playback->behind += ticks;
    }
    /* The queue is as full as it should be: nothing is left to catch up. */
    LONG late = ticks_now() - playback->start - (LONG)(time_cck * TICKS_PER_SECOND / CCK_PER_SECOND);
    if (late > 0) {
        playback->start += late;
        playback->behind += late;
    }
}

/* Shows the picture of PICTURE_DELAY frames ago and keeps this one. */
static BOOL show_later(struct Playback *playback, const struct ChipsetImage *frame)
{
    struct HeldPicture *held = &playback->held[playback->frames % PICTURE_DELAY];
    BOOL open = chipset_window_frame(playback->window, held->shown ? &held->frame : NULL);

    held->shown = FALSE;
    if (frame != NULL) {
        size_t size = (size_t)frame->pitch * frame->height;
        if (size > held->size) {
            free(held->pixels);
            held->pixels = malloc(size);
            held->size = held->pixels != NULL ? size : 0;
        }
        if (held->pixels != NULL) {
            memcpy(held->pixels, frame->pixels, size);
            held->frame = *frame;
            held->frame.pixels = held->pixels;
            held->shown = TRUE;
        }
    }
    return open;
}

#ifdef CHIPSET_DIGEST
/* For scripts/check-sync.py: what each video frame contained, to compare two runs. */
struct Digest { uint64_t time_cck, picture, sound, serial; };
static struct Digest digests[4096];
static uint32_t digest_count;

static uint64_t digest(uint64_t value, const void *data, size_t size)
{
    for (const uint8_t *byte = data; size-- > 0; byte++)
        value = (value ^ *byte) * 1099511628211u;
    return value;
}

static void take_digest(const struct ChipsetOutput *output)
{
    const uint64_t start = 14695981039346656037u;
    struct Digest entry = {output->time_cck, start, digest(start, output->sound, output->sound_frames * 4), start};
    if (output->frame != NULL)
        for (uint32_t y = 0; y < output->frame->height; y++)
            entry.picture = digest(entry.picture, (const uint8_t *)output->frame->pixels + (size_t)y * output->frame->pitch,
                output->frame->width * 4);
    for (uint32_t i = 0; i < output->serial_words; i++) {
        entry.serial = digest(entry.serial, &output->serial[i].time_cck, sizeof(uint64_t));
        entry.serial = digest(entry.serial, &output->serial[i].word, sizeof(uint16_t));
    }
    if (digest_count < sizeof(digests) / sizeof(digests[0]))
        digests[digest_count++] = entry;
}
#endif

static BOOL play_output(void *opaque, const struct ChipsetOutput *output)
{
    struct Playback *playback = opaque;

    playback->time_cck = output->time_cck;
#ifdef CHIPSET_DIGEST
    take_digest(output);
#endif
#ifdef CHIPSET_TRACE_DELAYS
    chipset_trace_delay(playback->frames);
#endif
    TRACE('F', output->time_cck / 100, output->sound_frames);
#ifdef CHIPSET_TRACE
    TRACE('Y', chipset_trace_yardstick(), 0);
#endif
    if (playback->sound != NULL) {
        playback->sink.sound_rate =
            chipset_sound_write(playback->sound, output->sound, output->sound_frames);
        if (playback->give_time)
            give_silence(playback, output->time_cck);
    }
    if (playback->midi != NULL)
        chipset_midi_write(playback->midi, output->serial, output->serial_words, output->time_cck);
    playback->serial_lost = output->serial_lost;
    if (playback->window != NULL &&
        !(playback->sound != NULL ? show_later(playback, output->frame) :
            chipset_window_frame(playback->window, output->frame)))
        return FALSE;
    if (playback->window != NULL) {
        chipset_window_keys(playback->window, &playback->sink);
        chipset_window_ports(playback->window, &playback->sink);
    }
    TRACE('W', 0, playback->sink.sound_rate);
#ifdef CHIPSET_DIGEST
    playback->sink.sound_rate = CHIPSET_SOUND_RATE;  /* does not follow the card, so that runs are alike */
#endif
    keep_time(playback, output->time_cck);
    TRACE('K', playback->behind, 0);
    return playback->limit_cck == 0 || output->time_cck < playback->limit_cck;
}

#ifdef CHIPSET_TRACE
struct ChipsetTraceRecord chipset_trace[CHIPSET_TRACE_SIZE];
uint32_t chipset_trace_count;

static void print_trace(void)
{
    for (uint32_t i = 0; i < chipset_trace_count && i < CHIPSET_TRACE_SIZE; i++)
        printf("TRACE %llu %c %lu %lu\n", (unsigned long long)chipset_trace[i].time, chipset_trace[i].kind,
            (unsigned long)chipset_trace[i].a, (unsigned long)chipset_trace[i].b);
}
#endif

/* An overlaid 68k executable, the form that some packers of the time give a
 * program: two hunks or more, the first of them code with $ABCD after a branch. */
static BOOL is_overlaid(CONST_STRPTR file)
{
    ULONG words[256];
    BPTR handle = Open(file, MODE_OLDFILE);
    LONG size = handle ? Read(handle, words, sizeof(words)) : 0;
    ULONG count = size > 0 ? (ULONG)size / sizeof(ULONG) : 0, at = 5;

    if (handle)
        Close(handle);
    for (ULONG i = 0; i < count; i++)
        words[i] = AROS_BE2LONG(words[i]);
    /* The header without resident names: table size, first and last hunk, sizes. */
    if (count < at || words[0] != HUNK_HEADER || words[1] != 0 || words[4] <= words[3])
        return FALSE;
    for (ULONG hunk = words[3]; hunk <= words[4] && at < count; hunk++)
        at += words[at] >> 30 == 3 ? 2 : 1;     /* or a longword of memory flags as well */
    return at < count && count - at >= 4 && (words[at] & 0x3FFFFFFF) == HUNK_CODE && words[at + 3] == 0xABCD;
}

/* Many programs start their work in a process of their own and let the first one return,
 * which gives the Shell back. m68kemu.library keeps the program's memory and its chips for
 * the processes that are left, and these go on calling play_output(). The chips are closed
 * with the last of them: only then is the program over. */
static void wait_for_processes(void)
{
    BOOL end = FALSE;
    ULONG waits = 0, still = 0, frames = playback.frames;
    /* The chips stand still for a process that waits in a system call, or has crashed
     * there: then LIMIT counts real seconds. */
    ULONG patience = (ULONG)(playback.limit_cck / CCK_PER_SECOND) * 10;

    while (programs(CHIPSET_PROGRAMS_RETURNED | (end ? CHIPSET_PROGRAMS_END : 0)) != 0) {
        if (!end) {
            playback.broken = (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) != 0;
            still = playback.frames == frames ? still + 1 : 0;
            frames = playback.frames;
            playback.stalled = patience != 0 && still > patience;
            end = playback.broken || playback.stalled || (playback.window != NULL && chipset_window_closed(playback.window)) ||
                (playback.limit_cck != 0 && playback.time_cck >= playback.limit_cck);
        } else if (waits++ >= END_SECONDS * 10) {
            /* One that waits for something else than the chips does not notice. Without
             * its receiver it can do no harm, and ends when it uses the chips again. */
            printf("ChipsetRun: a process of the program does not end and is left behind\n");
            break;
        }
        Delay(TICKS_PER_SECOND / 10);
    }
}

/* Runs the program's first process. Without a segment, the program is an overlaid one. */
static LONG run_first(BPTR segment, CONST_STRPTR file, STRPTR arguments, ULONG length)
{
    if (segment)
        return RunCommand(segment, 65536, arguments, length);

    struct Library *M68KEmuBase = OpenLibrary((CONST_STRPTR)"m68kemu.library", 0);
    if (M68KEmuBase == NULL) {
        SetIoErr(ERROR_INVALID_RESIDENT_LIBRARY);
        return -1;
    }
    LONG result = RunFile(file, 65536, arguments, length);
    LONG saved_error = IoErr();
    CloseLibrary(M68KEmuBase);
    /* As RunCommand() does: arguments the program did not read are not the Shell's
     * next command. The program may have closed its input. */
    if (Input() && ((struct FileHandle *)BADDR(Input()))->fh_Func3 != -1)
        Flush(Input());
    SetIoErr(saved_error);
    return result;
}

/* Returns the result of the first process when the last one has ended. */
static LONG run_program(BPTR segment, CONST_STRPTR file, STRPTR arguments, ULONG length)
{
    char own_name[256];
    /* As the Shell does for a command: a program may look for its files by its name. */
    BOOL named = GetProgramName((STRPTR)own_name, sizeof(own_name)) && SetProgramName(file);
    LONG result = run_first(segment, file, arguments, length);
    LONG saved_error = IoErr();

    wait_for_processes();
    receive(FALSE);         /* before what it uses is closed */
    if (named)
        SetProgramName((CONST_STRPTR)own_name);
    SetIoErr(saved_error);
    return result;
}

/* The program does not start without the window or sound that was asked for. */
static LONG run_presented(BPTR segment, CONST_STRPTR file, BOOL window, BOOL sound,
    BOOL give_time, CONST_STRPTR midi, ULONG limit, STRPTR arguments, ULONG length)
{
    const char *reason = NULL;
    LONG result = 20, saved_error = 0;

    if (sound && (playback.sound = chipset_sound_open(FALSE, &reason)) == NULL) {
        printf("ChipsetRun: %s\n", reason);
        return 20;
    }
    if (midi != NULL) {
        BOOL heard;
        playback.midi = chipset_midi_open(midi, sound ? PICTURE_DELAY * 20 : MIDI_DELAY, &heard, &reason);
        if (playback.midi == NULL) {
            struct ChipsetSoundTotals unused;
            printf("ChipsetRun: %s\n", reason);
            if (playback.sound != NULL)
                chipset_sound_close(playback.sound, &unused);
            return 20;
        }
        if (!heard)
            printf("ChipsetRun: nothing receives from \"%s\" yet\n", (const char *)midi);
    }
    if (window && (playback.window = chipset_window_open((CONST_STRPTR)FilePart(file), &reason)) == NULL) {
        printf("ChipsetRun: %s\n", reason);
    } else {
        playback.give_time = give_time;
        playback.limit_cck = (uint64_t)limit * CCK_PER_SECOND;
        playback.sink.output = play_output;
        playback.sink.sound_rate = sound ? CHIPSET_SOUND_RATE : 0;
        result = run_program(segment, file, arguments, length);
        saved_error = IoErr();
    }
    BOOL limited = playback.stalled || (playback.limit_cck != 0 && playback.time_cck >= playback.limit_cck);
    if (limited)
        result = 0;
    LONG elapsed = playback.frames != 0 ? ticks_now() - playback.first : 0;
    if (playback.midi != NULL) {
        struct ChipsetMidiTotals totals;
        chipset_midi_close(playback.midi, &totals);
        printf("ChipsetRun: MIDI %lu messages, %lu SysEx, %lu bytes lost, %lu outside messages, "
            "%lu SysEx cut, at most %lu ms late\n",
            (unsigned long)totals.messages, (unsigned long)totals.sysex,
            (unsigned long)(totals.lost + playback.serial_lost), (unsigned long)totals.stray,
            (unsigned long)totals.cut, (unsigned long)totals.latest / 1000);
    }
    if (playback.sound != NULL) {
        struct ChipsetSoundTotals totals;
        chipset_sound_close(playback.sound, &totals);
        printf("ChipsetRun: sound %lu ms, %lu gaps, %lu ms lost, %lu to %lu Hz\n",
            (unsigned long)totals.played, (unsigned long)totals.gaps, (unsigned long)totals.dropped,
            (unsigned long)totals.lowest, (unsigned long)totals.highest);
        if (totals.error != 0)
            printf("ChipsetRun: AHI stopped the sound with error %ld\n", (long)totals.error);
    }
    if (playback.window != NULL) {
        struct ChipsetWindowTotals totals;
        chipset_window_close(playback.window, &totals);
        printf("ChipsetRun: %lu frames received, %lu presented%s\n",
            (unsigned long)totals.received, (unsigned long)totals.presented,
            totals.closed ? ", window closed" : "");
        if (totals.closed)
            result = 0;     /* ended on request; the program left no result */
    }
    printf("ChipsetRun: %lu video frames in %ld.%02ld seconds, %ld%% of them idle, %ld ms behind%s\n", (unsigned long)playback.frames,
        (long)(elapsed / TICKS_PER_SECOND), (long)(elapsed % TICKS_PER_SECOND * 2),
        (long)(elapsed ? playback.waited * 100 / elapsed : 0), (long)playback.behind * 20,
        limited ? ", ended by LIMIT" : playback.broken ? ", ended by Ctrl-C" : "");
#ifdef CHIPSET_TRACE
    print_trace();
#endif
#ifdef CHIPSET_DIGEST
    for (uint32_t i = 0; i < digest_count; i++)
        printf("DIGEST %lu %llu %016llx %016llx %016llx\n", (unsigned long)i, (unsigned long long)digests[i].time_cck,
            (unsigned long long)digests[i].picture, (unsigned long long)digests[i].sound, (unsigned long long)digests[i].serial);
#endif
    for (int i = 0; i < PICTURE_DELAY; i++)
        free(playback.held[i].pixels);
    SetIoErr(saved_error);
    return result;
}

int main(void)
{
    SIPTR values[7] = {0};
    struct RDArgs *args = ReadArgs((CONST_STRPTR)"WINDOW/S,SOUND/S,GIVETIME/S,MIDI/K,LIMIT/K/N,FILE/A,ARGS/F", values, NULL);
    if (args == NULL) {
        PrintFault(IoErr(), (CONST_STRPTR)"ChipsetRun");
        return 20;
    }
    const char *tail = values[6] ? (const char *)values[6] : "";
    /* Emulated seconds after which to end the program, for measurements. */
    ULONG limit = values[4] ? *(const LONG *)values[4] : 0;
    size_t length = strlen(tail);
    char *arguments = malloc(length + 2u);
    if (arguments == NULL) {
        FreeArgs(args);
        return 20;
    }
    memcpy(arguments, tail, length);
    arguments[length] = '\n';
    arguments[length + 1u] = 0;
    LONG result = -1;
    /* For qualification only: M68KEMU_CHIPSET_SYNC "instructions" asks for the chips
     * that are kept in step the earlier way. */
    char sync[16] = "";
    const char *chips = GetVar((CONST_STRPTR)"M68KEMU_CHIPSET_SYNC", (STRPTR)sync, sizeof(sync), 0) > 0 &&
        strncmp(sync, "instructions", 12) == 0 ? "rigel-instructions" : "rigel";
    BOOL selected = SetVar((CONST_STRPTR)"M68KEMU_CHIPSET", (CONST_STRPTR)chips, (LONG)strlen(chips), GVF_LOCAL_ONLY) &&
        SetVar((CONST_STRPTR)"M68KEMU_CPU", (CONST_STRPTR)"interpreter", 11, GVF_LOCAL_ONLY);
    ChipsetBase = selected ? OpenLibrary((CONST_STRPTR)"chipset.library", 1) : NULL;
    if (ChipsetBase != NULL) {
        BOOL capable = ChipsetBase->lib_NegSize >= CHIPSET_EXPERIMENT_PROGRAMS * LIB_VECTSIZE;
        if (capable) {
            CONST_STRPTR file = (CONST_STRPTR)values[5];
            BPTR segment = LoadSeg(file);
            LONG load_error = IoErr();
            /* DOS loads overlaid files on 32 bit machines only, where a file handle and
             * an address fit the program's longwords: m68kemu.library loads them. */
            BOOL overlaid = !segment && is_overlaid(file);
            SetIoErr(load_error);
            if (segment || overlaid) {
                IPTR hunk = 0;
                struct TagItem tags[] = {
                    {GSLI_68KHUNK, (IPTR)&hunk}, {TAG_DONE, 0}
                };
                if (overlaid || (GetSegListInfo(segment, tags) && hunk)) {
                    /* DOS injects arguments into Input for native ReadArgs,
                     * then routes a 68k HUNK through m68kemu's RunHunk. */
                    playback.sink.task = FindTask(NULL);
                    playback.sink.opaque = &playback;
                    receive(TRUE);
                    result = values[0] || values[1] || values[3] || limit ?
                        run_presented(segment, file,
                            values[0] != 0, values[1] != 0, values[2] != 0, (CONST_STRPTR)values[3], limit, (STRPTR)arguments, length + 1u) :
                        run_program(segment, file, (STRPTR)arguments, length + 1u);
                    LONG saved_error = IoErr();
                    receive(FALSE);
                    if (result != -1 && playback.sink.programs == 0) {
                        /* An m68kemu.library that does not know M68KEMU_CHIPSET ignores it. */
                        printf("ChipsetRun: m68kemu.library did not ask chipset.library for the program's chips\n");
                        result = 20;
                    }
                    SetIoErr(saved_error);
                } else {
                    printf("ChipsetRun: FILE must be a 68k HUNK executable\n");
                }
                LONG saved_error = IoErr();
                if (segment)
                    UnLoadSeg(segment);
                SetIoErr(saved_error);
            }
            if (result == -1)
                PrintFault(IoErr(), (CONST_STRPTR)"ChipsetRun");
        } else {
            printf("ChipsetRun: chipset.library has no receiver of pictures and sound\n");
        }
        CloseLibrary(ChipsetBase);
    } else {
        PrintFault(IoErr(), (CONST_STRPTR)"ChipsetRun: chipset.library");
    }
    DeleteVar((CONST_STRPTR)"M68KEMU_CHIPSET", GVF_LOCAL_ONLY);
    DeleteVar((CONST_STRPTR)"M68KEMU_CPU", GVF_LOCAL_ONLY);
    printf("CHIPSET RUN result=%ld\n", (long)result);
    free(arguments);
    FreeArgs(args);
    return result >= 0 && result <= 255 ? result : 20;
}
