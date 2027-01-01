#include "chipset_window.h"
#include "chipset_trace.h"

#include <cybergraphx/cybergraphics.h>
#include <devices/inputevent.h>
#include <dos/dostags.h>
#include <exec/memory.h>
#include <intuition/intuition.h>
#include <proto/cybergraphics.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <string.h>

/* The window shows a PAL display in high resolution pixels, two rows a line. */
#define CANVAS_WIDTH  720
#define CANVAS_HEIGHT 568
/* The largest frame Rigel completes. */
#define FRAME_WIDTH   1024
#define FRAME_HEIGHT  312
/* Above these AROS has codes for a mouse wheel and media keys. */
#define KEY_CODES     0x68

/* The joystick in port 1 is the keyboard: the cursor keys or 8, 4, 6 and 2 of
 * the numeric pad for its directions, the right Alt key or 0 of the numeric
 * pad for its button. The program's keyboard has those keys as well. */
#define KEY_UP        0x4C
#define KEY_DOWN      0x4D
#define KEY_RIGHT     0x4E
#define KEY_LEFT      0x4F
#define KEY_PAD_UP    0x3E
#define KEY_PAD_DOWN  0x1E
#define KEY_PAD_RIGHT 0x2F
#define KEY_PAD_LEFT  0x2D
#define KEY_FIRE      0x65
#define KEY_PAD_FIRE  0x0F

struct Picture {
    ULONG *pixels;                      /* 0x00RRGGBB, rows without gaps */
    ULONG width, height;
    BOOL hires;
};

/* Three pictures, each with one owner at a time. The program's task fills
 * incoming, the presenter reads shown, and either exchanges its own with
 * newest under Forbid(). Neither waits for the other, and a picture that was
 * not collected in time is overwritten. */
struct ChipsetWindow {
    struct Task *owner, *presenter;
    ULONG owner_signal, frame_signal;   /* masks */
    LONG frame_bit;
    CONST_STRPTR title;
    const char *reason;
    volatile BOOL quit, closed;
    struct Picture pictures[3];
    struct Picture *incoming, *newest, *shown;
    BOOL fresh;                         /* newest has not been collected */
    ULONG received, presented;
    /* Written by the presenter, read by the owner. The counts run freely. */
    volatile UBYTE keys[256];
    volatile ULONG keys_written, keys_read;
    UBYTE held[KEY_CODES];              /* the presenter's */
    /* The mouse in port 0 and the joystick in port 1, as chipset_port() takes
     * them. Written by the presenter, read by the owner. */
    volatile UWORD counters[2];
    volatile UBYTE buttons[2];
};

static BOOL blank(const struct Picture *picture)
{
    for (ULONG i = 1; i < picture->width * picture->height; i++)
        if (picture->pixels[i] != picture->pixels[0])
            return FALSE;
    return TRUE;
}

/* TRUE when the caller's picture was exchanged for a newer one. */
static BOOL collect(struct ChipsetWindow *shared)
{
    BOOL fresh;

    Forbid();
    fresh = shared->fresh;
    if (fresh) {
        struct Picture *picture = shared->shown;
        shared->shown = shared->newest;
        shared->newest = picture;
        shared->fresh = FALSE;
    }
    Permit();
    return fresh;
}

/* Centre the picture on the canvas, shrunk by divisor. The result is
 * A, R, G, B in memory on any processor, as RECTFMT_ARGB takes it. */
static void compose(const struct Picture *picture, UBYTE *canvas, ULONG divisor)
{
    LONG across = picture->hires ? 1 : 2;
    LONG left = (CANVAS_WIDTH - (LONG)picture->width * across) / 2;
    LONG top = (CANVAS_HEIGHT - (LONG)picture->height * 2) / 2;

    for (LONG y = 0; y < CANVAS_HEIGHT; y += divisor) {
        LONG line = y - top;
        const ULONG *row = line >= 0 && line / 2 < (LONG)picture->height ?
            picture->pixels + (line / 2) * picture->width : NULL;
        for (LONG x = 0; x < CANVAS_WIDTH; x += divisor) {
            LONG column = x - left;
            ULONG pixel = row && column >= 0 && column / across < (LONG)picture->width ?
                row[column / across] : 0;
            *canvas++ = 0xFF;
            *canvas++ = pixel >> 16;
            *canvas++ = pixel >> 8;
            *canvas++ = pixel;
        }
    }
}

static void present(struct ChipsetWindow *shared, struct Window *window, UBYTE *canvas, ULONG divisor)
{
    ULONG width = CANVAS_WIDTH / divisor, height = CANVAS_HEIGHT / divisor;

    WritePixelArray(canvas, 0, 0, width * 4, window->RPort,
        window->BorderLeft, window->BorderTop, width, height, RECTFMT_ARGB);
    shared->presented++;
}

static void put_key(struct ChipsetWindow *shared, UBYTE code)
{
    BOOL up = (code & IECODE_UP_PREFIX) != 0;
    UBYTE key = code & ~IECODE_UP_PREFIX;

    /* Only changes: no repetition, and no release of an unknown press. */
    if (key >= KEY_CODES || shared->held[key] == !up)
        return;
    /* A program that ignores its keyboard fills this. Keep room for releases. */
    if (shared->keys_written - shared->keys_read >= sizeof(shared->keys) - (up ? 0 : KEY_CODES))
        return;
    shared->held[key] = !up;
    shared->keys[shared->keys_written % sizeof(shared->keys)] = code;
    __sync_synchronize();
    shared->keys_written++;
}

/* The joystick from the keys that are held: JOY1DAT has right in bit 1, left
 * in bit 9, down in bit 0 exclusive-or bit 1 and up in bit 8 exclusive-or bit 9. */
static void put_joystick(struct ChipsetWindow *shared)
{
    const UBYTE *held = shared->held;
    BOOL up = held[KEY_UP] || held[KEY_PAD_UP], down = held[KEY_DOWN] || held[KEY_PAD_DOWN];
    BOOL left = held[KEY_LEFT] || held[KEY_PAD_LEFT], right = held[KEY_RIGHT] || held[KEY_PAD_RIGHT];

    shared->counters[1] = (right ? 0x0002 : 0) | (down != right ? 0x0001 : 0) |
        (left ? 0x0200 : 0) | (up != left ? 0x0100 : 0);
    shared->buttons[1] = held[KEY_FIRE] || held[KEY_PAD_FIRE] ? CHIPSET_BUTTON_FIRST : 0;
}

/* The mouse moved by this much: its two counters are a byte each and wrap. */
static void put_mouse_move(struct ChipsetWindow *shared, WORD dx, WORD dy)
{
    UWORD counters = shared->counters[0];

    shared->counters[0] = (UWORD)(((counters + ((UWORD)dy << 8)) & 0xFF00) | ((counters + (UWORD)dx) & 0x00FF));
}

static void put_mouse_button(struct ChipsetWindow *shared, UWORD code)
{
    UBYTE button = 0;

    switch (code & ~IECODE_UP_PREFIX) {
    case IECODE_LBUTTON: button = CHIPSET_BUTTON_FIRST; break;
    case IECODE_RBUTTON: button = CHIPSET_BUTTON_SECOND; break;
    case IECODE_MBUTTON: button = CHIPSET_BUTTON_THIRD; break;
    }
    if (code & IECODE_UP_PREFIX)
        shared->buttons[0] &= ~button;
    else
        shared->buttons[0] |= button;
}

static struct Window *open_window(struct ChipsetWindow *shared, ULONG *divisor)
{
    struct Window *window = NULL;
    struct Screen *screen = LockPubScreen(NULL);

    if (screen == NULL) {
        shared->reason = "there is no public screen";
        return NULL;
    }
    ULONG borders_x = screen->WBorLeft + screen->WBorRight;
    ULONG borders_y = screen->WBorTop + screen->Font->ta_YSize + 1 + screen->WBorBottom;
    *divisor = CANVAS_WIDTH + borders_x <= (ULONG)screen->Width &&
        CANVAS_HEIGHT + borders_y <= (ULONG)screen->Height ? 1 : 2;
    if (GetBitMapAttr(screen->RastPort.BitMap, BMA_DEPTH) < 15) {
        shared->reason = "the public screen has fewer than 15 bits a pixel";
    } else {
        window = OpenWindowTags(NULL,
            WA_Title, (IPTR)shared->title,
            WA_InnerWidth, CANVAS_WIDTH / *divisor,
            WA_InnerHeight, CANVAS_HEIGHT / *divisor,
            WA_PubScreen, (IPTR)screen,
            WA_CloseGadget, TRUE, WA_DragBar, TRUE, WA_DepthGadget, TRUE,
            WA_Activate, TRUE, WA_SmartRefresh, TRUE, WA_NoCareRefresh, TRUE,
            /* the mouse is the program's while the window is active: its
             * movement as it comes, and the right button too */
            WA_ReportMouse, TRUE, WA_RMBTrap, TRUE,
            WA_IDCMP, IDCMP_CLOSEWINDOW | IDCMP_RAWKEY | IDCMP_INACTIVEWINDOW |
                IDCMP_MOUSEBUTTONS | IDCMP_MOUSEMOVE | IDCMP_DELTAMOVE,
            TAG_DONE);
        if (window == NULL)
            shared->reason = "the window could not be opened";
    }
    UnlockPubScreen(NULL, screen);
    return window;
}

static void presenter(void)
{
    struct ChipsetWindow *shared = FindTask(NULL)->tc_UserData;
    ULONG divisor = 1;
    BOOL raised = FALSE;
    UBYTE *canvas = AllocVec(CANVAS_WIDTH * CANVAS_HEIGHT * 4, MEMF_ANY | MEMF_CLEAR);
    struct Window *window = NULL;

    shared->frame_bit = AllocSignal(-1);
    if (canvas == NULL || shared->frame_bit < 0)
        shared->reason = "no memory for the window";
    else
        window = open_window(shared, &divisor);
    if (window != NULL) {
        ULONG port = 1UL << window->UserPort->mp_SigBit;

        shared->frame_signal = 1UL << shared->frame_bit;
        shared->presenter = FindTask(NULL);
        Signal(shared->owner, shared->owner_signal);
        while (!shared->quit) {
            ULONG signals = Wait(port | shared->frame_signal);
            struct IntuiMessage *message;

            while ((message = (struct IntuiMessage *)GetMsg(window->UserPort)) != NULL) {
                if (message->Class == IDCMP_CLOSEWINDOW)
                    shared->closed = TRUE;
                else if (message->Class == IDCMP_RAWKEY) {
                    put_key(shared, message->Code);
                    put_joystick(shared);
                } else if (message->Class == IDCMP_MOUSEMOVE)
                    put_mouse_move(shared, message->MouseX, message->MouseY);
                else if (message->Class == IDCMP_MOUSEBUTTONS)
                    put_mouse_button(shared, message->Code);
                else if (message->Class == IDCMP_INACTIVEWINDOW) {
                    for (UBYTE key = 0; key < KEY_CODES; key++)
                        put_key(shared, key | IECODE_UP_PREFIX);
                    put_joystick(shared);
                    shared->buttons[0] = 0;
                }
                ReplyMsg((struct Message *)message);
            }
            if (!(signals & shared->frame_signal) || shared->quit || !collect(shared))
                continue;
            /* The program may have opened a screen of its own in front. */
            if (!raised && !blank(shared->shown)) {
                raised = TRUE;
                ScreenToFront(window->WScreen);
            }
            TRACE('P', 0, 0);
            compose(shared->shown, canvas, divisor);
            TRACE('Q', 0, 0);
            present(shared, window, canvas, divisor);
            TRACE('R', 0, 0);
        }
        CloseWindow(window);
    }
    if (shared->frame_bit >= 0)
        FreeSignal(shared->frame_bit);
    FreeVec(canvas);
    /* The owner frees everything, this code included, once this process is gone. */
    Forbid();
    shared->presenter = NULL;
    Signal(shared->owner, shared->owner_signal);
}

BOOL chipset_window_frame(struct ChipsetWindow *shared, const struct ChipsetImage *frame)
{
    struct Picture *picture = shared->incoming;

    if (frame == NULL)
        return !shared->closed;
    if (shared->closed || frame->format != CHIPSET_PIXEL_XRGB32)
        return FALSE;
    picture->hires = frame->hires;
    picture->width = frame->width <= FRAME_WIDTH ? frame->width : FRAME_WIDTH;
    picture->height = frame->height <= FRAME_HEIGHT ? frame->height : FRAME_HEIGHT;
    for (ULONG y = 0; y < picture->height; y++)
        memcpy(picture->pixels + y * picture->width,
            (const UBYTE *)frame->pixels + y * frame->pitch, picture->width * sizeof(ULONG));
    shared->received++;
    Forbid();
    shared->incoming = shared->newest;
    shared->newest = picture;
    shared->fresh = TRUE;
    Permit();
    Signal(shared->presenter, shared->frame_signal);
    return TRUE;
}

BOOL chipset_window_closed(const struct ChipsetWindow *shared)
{
    return shared->closed;
}

void chipset_window_keys(struct ChipsetWindow *shared, struct ChipsetFrameSink *sink)
{
    while (shared->keys_read != shared->keys_written && sink->key_count < sizeof(sink->keys)) {
        __sync_synchronize();
        sink->keys[sink->key_count++] = shared->keys[shared->keys_read % sizeof(shared->keys)];
        shared->keys_read++;
    }
}

void chipset_window_ports(struct ChipsetWindow *shared, struct ChipsetFrameSink *sink)
{
    for (int port = 0; port < 2; port++) {
        sink->port_counters[port] = shared->counters[port];
        sink->port_buttons[port] = shared->buttons[port];
    }
}

struct ChipsetWindow *chipset_window_open(CONST_STRPTR title, const char **reason)
{
    struct ChipsetWindow *shared = AllocVec(sizeof(*shared), MEMF_PUBLIC | MEMF_CLEAR);
    ULONG *pixels = AllocVec(3 * FRAME_WIDTH * FRAME_HEIGHT * sizeof(ULONG), MEMF_ANY);
    BYTE bit = AllocSignal(-1);

    *reason = "no memory for the window";
    if (shared == NULL || pixels == NULL || bit < 0) {
        if (bit >= 0)
            FreeSignal(bit);
        FreeVec(pixels);
        FreeVec(shared);
        return NULL;
    }
    shared->owner = FindTask(NULL);
    shared->owner_signal = 1UL << bit;
    shared->title = title;
    for (ULONG i = 0; i < 3; i++)
        shared->pictures[i].pixels = pixels + i * FRAME_WIDTH * FRAME_HEIGHT;
    shared->incoming = &shared->pictures[0];
    shared->newest = &shared->pictures[1];
    shared->shown = &shared->pictures[2];
    shared->reason = "its process could not be started";
    /* Above the program, which never waits once it owns the machine. */
    struct Process *process = CreateNewProcTags(
        NP_Entry, (IPTR)presenter,
        NP_Name, (IPTR)"ChipsetRun window",
        NP_Priority, shared->owner->tc_Node.ln_Pri + 1,
        NP_StackSize, 65536,
        NP_UserData, (IPTR)shared,
        TAG_DONE);
    if (process != NULL)
        Wait(shared->owner_signal);
    if (shared->presenter == NULL) {
        *reason = shared->reason;
        FreeSignal(bit);
        FreeVec(pixels);
        FreeVec(shared);
        return NULL;
    }
    return shared;
}

void chipset_window_close(struct ChipsetWindow *shared, struct ChipsetWindowTotals *totals)
{
    ULONG *pixels = shared->pictures[0].pixels;

    /* A program's leftover signal must not pass for the presenter's. */
    SetSignal(0, shared->owner_signal);
    shared->quit = TRUE;
    Signal(shared->presenter, shared->frame_signal);
    while (shared->presenter != NULL)
        Wait(shared->owner_signal);
    totals->received = shared->received;
    totals->presented = shared->presented;
    totals->closed = shared->closed;
    FreeSignal(__builtin_ctz(shared->owner_signal));
    FreeVec(pixels);
    FreeVec(shared);
}
