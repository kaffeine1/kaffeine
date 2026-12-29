/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Host regression for the RastPort fields a 68k program writes itself
    (the graphics/gfxmacros.h macros and direct field writes).
*/
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef uint8_t UBYTE;
typedef int8_t BYTE;
typedef uint16_t UWORD;
typedef int16_t WORD;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uintptr_t IPTR;
typedef void *APTR;
typedef APTR BPTR;
typedef int BOOL;
typedef char *STRPTR;
typedef const char *CONST_STRPTR;

#define TRUE 1
#define FALSE 0
#define MEMF_CLEAR (1UL << 16)

#include "constants.inc"

/* graphics/rastport.h, and AROS's private pen-less flag */
#define FRST_DOT    0x0001
#define AREAOUTLINE 0x0008
#define RPF_NO_PENS 0x4000
#define RPF_REMAP   0x2000
#define JAM1 0
#define JAM2 1

struct Layer_Info { struct Hook *BlankHook; };

struct ClipRect
{
    struct ClipRect *Next;
    struct Layer *lobs;
    struct BitMap *BitMap;
    struct { WORD MinX, MinY, MaxX, MaxY; } bounds;
};

struct Layer
{
    struct ClipRect *ClipRect;
    struct Layer *front, *back;
    struct RastPort *rp;
    struct { WORD MinX, MinY, MaxX, MaxY; } bounds;
    UWORD Flags;
    struct BitMap *SuperBitMap;
    APTR Window;
    WORD Scroll_X, Scroll_Y;
    struct Layer_Info *LayerInfo;
};
struct TextFont { struct { struct { STRPTR ln_Name; } mn_Node; } tf_Message; };

struct RastPort
{
    struct Layer *Layer;
    struct BitMap *BitMap;
    UBYTE Mask;
    BYTE FgPen, BgPen, AOlPen, DrawMode, AreaPtSz, linpatcnt, dummy;
    UWORD Flags, LinePtrn;
    WORD cp_x, cp_y, PenWidth, PenHeight;
    struct TextFont *Font;
    UBYTE AlgoStyle, TxFlags;
    UWORD TxHeight, TxWidth, TxBaseline;
    WORD TxSpacing;
    APTR RP_Extra;
};

struct TagItem { ULONG ti_Tag; IPTR ti_Data; };
struct TextAttr { STRPTR ta_Name; UWORD ta_YSize; UBYTE ta_Style, ta_Flags; };
struct ViewPort { struct ColorMap *ColorMap; };
struct Screen
{
    WORD LeftEdge, TopEdge, Width, Height;
    UWORD Flags;
    CONST_STRPTR Title;
    struct ViewPort ViewPort;
    struct RastPort RastPort;
    struct Layer_Info LayerInfo;
    struct Layer *BarLayer;
    struct TextAttr *Font;
    WORD MouseY, MouseX;
    UBYTE BarHeight, BarVBorder, BarHBorder, MenuVBorder, MenuHBorder;
    UBYTE WBorTop, WBorLeft, WBorRight, WBorBottom;
};

struct Window
{
    struct Layer *WLayer;
    APTR UserPort;
    struct Image *CheckMark;
    struct RastPort *BorderRPort;
    struct RastPort *RPort;
    struct Screen *WScreen;
    STRPTR Title;
    WORD LeftEdge, TopEdge, Width, Height, MouseY, MouseX, GZZWidth, GZZHeight;
    WORD MinWidth, MinHeight, ReqCount, GZZMouseX, GZZMouseY;
    UWORD MaxWidth, MaxHeight;
    BYTE BorderLeft, BorderTop, BorderRight, BorderBottom;
    BYTE PtrHeight, PtrWidth, XOffset, YOffset;
    UBYTE DetailPen, BlockPen;
    ULONG Flags, IDCMPFlags, MoreFlags;
    struct Window *parent;
};

struct IntuiMessage { ULONG Class; struct Window *IDCMPWindow; };

/* The state of a task of the program. Past the table they are linked. */
struct M68KTaskState
{
    const struct Task *task;
    struct WindowClose *window_dispose;
    UBYTE cause_depth;
    ULONG layer_answer;
    struct M68KTaskState *next;
};

struct M68KEmuContext
{
    struct M68KTaskState orphan, tasks[M68KEMU_MAX_TASKS], *more_tasks;
    const struct Task *chipset;     /* the task an interrupt of the program borrows */
    UBYTE *mem;
    ULONG mem_size;
    BOOL low_guard, stubs_in_rom;
    UWORD num_shadows;
    UWORD num_libs;
    struct { ULONG m68k_addr; } libs[1];
    BOOL shadow_full_logged;
    char program_name[32];
    ULONG num_handles;
    BPTR *handles;
    struct M68KFileHandle *files;
    struct
    {
        ULONG m68k_addr;
        void *native_ptr;
        UWORD type;
        UBYTE saved_addr_only;
        UBYTE child_window;
        UBYTE program_window;
        ULONG layer_owner;
        ULONG window_layer;
        ULONG clip_addr, clip_bytes;
        ULONG bar_refs;
    } shadow_map[M68KEMU_MAX_SHADOWS];
    struct M68KProgramLayer *program_layers;
    struct M68KProgramList *program_lists;
    UWORD num_own_rps;
    struct { ULONG mrp; APTR rp; UBYTE seen[M68KEMU_RP_SEEN_SIZE]; } rp_seen[M68KEMU_RP_SEEN_MAX];
    UBYTE rp_seen_next;
    struct M68KSysRequestText *sysrequest_texts;
    BOOL trace_calls;
    ULONG plane_base, plane_size, plane_bpr, plane_rows, plane_depth;
    struct Screen *plane_screen, *cbm_screen;
    ULONG cbm_bpr, cbm_depth;
    void *chips;    /* the chips of a library: none here */
};

struct FakeCPU { ULONG a[8], d[8]; };
#define THUNK_A(n) (((struct FakeCPU *)cpu)->a[n])
#define M68KEmu_GetA(cpu, n) (((struct FakeCPU *)(cpu))->a[n])
#define THUNK_D(n) (((struct FakeCPU *)cpu)->d[n])

static void m68k_low_write_trap(struct M68KEmuContext *ctx, ULONG addr, const char *who)
{
    (void)ctx;
    fprintf(stderr, "unexpected low write at 0x%lx by %s\n", (unsigned long)addr, who);
    abort();
}

static int vectors_held;
static BOOL no_vectors;
static void *AllocVec(ULONG size, ULONG flags)
{
    (void)flags;
    if (no_vectors)
        return NULL;
    vectors_held++;
    return calloc(1, size);
}

static void FreeVec(void *p)
{
    vectors_held -= p != NULL;
    free(p);
}

/* The line of a refused layer */
static char refused_line[256];

static void m68k_log(const struct M68KEmuContext *ctx, const char *format, ...)
{
    if (!strncmp(format, "layer with flags", 16))
    {
        va_list args;

        va_start(args, format);
        vsnprintf(refused_line, sizeof(refused_line), format, args);
        va_end(args);
        return;
    }
    if (!ctx->shadow_full_logged && !strstr(format, "ClipRects")) abort();
}

ULONG shadow_create_by_name(struct M68KEmuContext *ctx, const char *name, void *native);
#define D(x) ((void)0)
#define m68k_drawinfo_extras(ctx, m, d) abort()
#define m68k_textfont_extras(ctx, m, tf) abort()

struct M68KBoopsiObj { APTR owned[8]; };
static void dt_forget(const struct M68KEmuContext *ctx, const struct M68KBoopsiObj *b)
{
    (void)ctx;
    (void)b;
}
static struct M68KBoopsiObj object;
typedef struct ClassRec { const char *cl_ID; struct ClassRec *cl_Super; } Class;
typedef struct M68KBoopsiObj Object;
typedef struct opGet { ULONG MethodID, opg_AttrID; IPTR *opg_Storage; } *Msg;
static Class window_class = { "window.class", NULL };
#define OCLASS(o) ((void)(o), &window_class)
#define class_rec(ctx, cl) ((void)(ctx), (void)(cl), FALSE)
/* the consoles and the window's port are under test in io-copied-requests and intuimessage-reply-port */
#define M68KEMU_MAX_IOREQS 8
#define m68k_console_close_window(ctx, w) ((void)(ctx), (void)(w), TRUE)
#define m68k_string_objects_out(ctx, w) ((void)(w))   /* under test in string-objects */
#define m68k_window_detach(ctx, w, closing, port, kept) ((void)(w), (void)(closing), TRUE)
static BOOL port_busy;              /* a device request still replies to the port */
#define idcmp_release_window(ctx, mw, w, port, closing) ((void)(port), !port_busy)
/* Two tasks of the program use the lock of a layer copy. It is in the
   program's memory, so native Exec must never get it. A request that has to
   wait is counted and refused. */
#define NT_SIGNALSEM 15
struct Task { ULONG process; };
struct SignalSemaphore;
static struct Task first_task = { 0x1800 }, second_task = { 0x1900 }, *running = &first_task;
/* A task past the table, and one that got no state. */
static struct Task late_task, bare_task;
static struct M68KTaskState late_state = { .task = &late_task };
#define FindTask(name) ((void)(name), running)
static struct M68KTaskState *m68k_ts(struct M68KEmuContext *ctx)
{
    if (running == &bare_task)
        return &ctx->orphan;
    if (running == &late_task)
        return ctx->more_tasks = &late_state;
    struct M68KTaskState *ts = &ctx->tasks[running == &second_task ? M68KEMU_MAX_TASKS - 1 : 0];
    ts->task = running;
    return ts;
}
#define m68k_chipset_irq_active_for(chip, t) (*(chip) == (t))
#define m68k_process_of(ctx, task) ((void)(ctx), (task)->process)
#define m68k_task_removed(ctx) ((void)(ctx), FALSE)
#define m68k_gil_release(ctx) ((void)(ctx), abort())
#define m68k_gil_obtain(ctx) ((void)(ctx), abort())
static unsigned lock_waits;
static BOOL sem_wait(const struct M68KEmuContext *ctx, ULONG ss, BOOL shared)
{
    (void)ctx;
    (void)ss;
    (void)shared;
    lock_waits++;
    return FALSE;
}
static void Signal(const struct Task *task, ULONG mask) { (void)task; (void)mask; abort(); }
static void ObtainSemaphore(const struct SignalSemaphore *s) { (void)s; abort(); }
static void ObtainSemaphoreShared(const struct SignalSemaphore *s) { (void)s; abort(); }
static BOOL AttemptSemaphore(const struct SignalSemaphore *s) { (void)s; abort(); }
static BOOL AttemptSemaphoreShared(const struct SignalSemaphore *s) { (void)s; abort(); }
static void ReleaseSemaphore(const struct SignalSemaphore *s) { (void)s; abort(); }
static struct Window *class_window;
static ULONG class_id;
static BOOL keep_window, refuse_query;
static IPTR class_result = TRUE;
static void (*class_frees)(void);   /* frees what goes with the window */
/* window.class itself is asked for its window */
static IPTR CoerceMethodA(const Class *cl, const Object *o, const struct opGet *get)
{
    if (cl != &window_class || o != &object || get->MethodID != OM_GET || get->opg_AttrID != WINDOW_Window) abort();
    if (refuse_query) return FALSE;
    *get->opg_Storage = (IPTR)class_window;
    return TRUE;
}
static IPTR DoMethod(const Object *o, ULONG id)
{
    if (o != &object || !class_window) abort();
    class_id = id;
    if (!keep_window)
    {
        class_window = NULL;
        if (class_frees) class_frees();
    }
    return class_result;
}
static void m68k_gadget_detach(const struct M68KEmuContext *ctx, ULONG mo, const Object *o) { (void)ctx; (void)mo; (void)o; }
static void DisposeObject(const Object *o) { DoMethod(o, OM_DISPOSE); }
static void finish_object_dispose(struct M68KEmuContext *ctx, ULONG mo, const Object *o);
static struct M68KBoopsiObj *bobj_of(const struct M68KEmuContext *ctx, ULONG mo)
{
    (void)ctx;
    (void)mo;
    return &object;
}

static struct BitMap own_bitmap = { .BytesPerRow = 240, .Rows = 4, .Depth = 4 };

/* The native calls, as rom/graphics does them */
static void SetFont(struct RastPort *rp, struct TextFont *tf) { rp->Font = tf; }

static void InitRastPort(struct RastPort *rp)
{
    memset(rp, 0, sizeof(*rp));
    rp->Mask = 0xFF;
    rp->FgPen = -1;
    rp->AOlPen = -1;
    rp->DrawMode = JAM2;
    rp->LinePtrn = 0xFFFF;
}

static void SetABPenDrMd(struct RastPort *rp, ULONG apen, ULONG bpen, ULONG mode)
{
    rp->FgPen = (BYTE)apen;
    rp->BgPen = (BYTE)bpen;
    rp->DrawMode = (BYTE)mode;
    rp->linpatcnt = 15;
    rp->Flags &= ~RPF_NO_PENS;
}

static ULONG SetOutlinePen(struct RastPort *rp, ULONG pen)
{
    ULONG old = (UBYTE)rp->AOlPen;
    rp->AOlPen = (BYTE)pen;
    rp->Flags |= AREAOUTLINE;
    return old;
}

static ULONG SetWriteMask(struct RastPort *rp, ULONG mask)
{
    rp->Mask = (UBYTE)mask;
    return (ULONG)-1;
}

/* What Draw() saw on entry */
static struct RastPort drawn;
static unsigned draws;

static void Draw(struct RastPort *rp, LONG x, LONG y)
{
    drawn = *rp;
    draws++;
    rp->linpatcnt = (BYTE)(((LONG)rp->linpatcnt - (x - rp->cp_x)) & 15);
    rp->Flags &= ~FRST_DOT;
    rp->cp_x = (WORD)x;
    rp->cp_y = (WORD)y;
}

/* open_screen()'s native calls; the 68k heap hands out stale bytes */
static struct Screen screen;
static ULONG heap_next;
static ULONG heap_again, heap_again_size;   /* a freed block that is given out next */

enum { HEAP_START = 0x2000, HEAP_END = 0x8000, STALE = 0xA5 };

static ULONG M68KEmu_HeapAlloc(struct M68KEmuContext *ctx, ULONG size, ULONG flags)
{
    ULONG addr = heap_next;

    if (heap_again && size == heap_again_size)
    {
        addr = heap_again;
        heap_again = 0;
    }
    else if (size > HEAP_END - addr)
        return 0;
    else
        heap_next += (size + 3) & ~3UL;
    memset(ctx->mem + addr, (flags & MEMF_CLEAR) ? 0 : STALE, size);
    return addr;
}

static struct Screen *public_screen;
static unsigned visitors;
static struct Screen *LockPubScreen(CONST_STRPTR name)
{
    (void)name;
    if (public_screen) visitors++;
    return public_screen;
}
static void UnlockPubScreen(const UBYTE *name, const struct Screen *s)
{
    (void)name;
    if (s != public_screen || !visitors) abort();
    visitors--;
}
/* the font a program asks for is not under test here */
static BOOL textattr_in(struct M68KEmuContext *ctx, ULONG m68k_ta, struct TextAttr *ta)
{
    (void)ctx; (void)m68k_ta; (void)ta;
    return FALSE;
}
static struct TextFont *OpenFont(struct TextAttr *ta) { (void)ta; return NULL; }
static struct TextFont *OpenDiskFont(struct TextAttr *ta) { (void)ta; return NULL; }
static void CloseFont(struct TextFont *tf) { (void)tf; }
/* The fixture has no default public screen. */
struct screen_req;
static ULONG screen_mode_pick(const struct screen_req *r, ULONG mode, ULONG depth,
                              WORD width, WORD height, WORD *w, WORD *h)
{
    (void)r; (void)mode; (void)depth; (void)width; (void)height; (void)w; (void)h;
    return INVALID_ID;
}
static ULONG GetVPModeID(struct ViewPort *vp) { (void)vp; return INVALID_ID; }
static ULONG GetBitMapAttr(struct BitMap *bm, ULONG attr) { (void)bm; (void)attr; return 8; }

struct Node { CONST_STRPTR ln_Name; };
struct PubScreenNode { struct Node node; struct Screen *psn_Screen; };
struct List { struct PubScreenNode wb; };
static struct List public_screens = { { { "Workbench" }, &screen } };
#define ForeachNode(list, n) for ((n) = &(list)->wb.node; (n); (n) = NULL)
static BOOL list_locked;
static unsigned list_lookups;
static unsigned wb_closes;
static BOOL allow_close;
static BOOL CloseScreen(const struct Screen *s)
{
    if (s != &screen) abort();
    return allow_close;
}
static struct List *LockPubScreenList(void)
{
    if (list_locked) abort();
    list_locked = TRUE;
    return &public_screens;
}
static struct PubScreenNode *FindName(struct List *list, CONST_STRPTR name)
{
    if (!list_locked || list != &public_screens || strcmp(name, "Workbench")) abort();
    list_lookups++;
    return list->wb.psn_Screen ? &list->wb : NULL;
}
static void UnlockPubScreenList(void)
{
    if (!list_locked) abort();
    list_locked = FALSE;
}
static BOOL GetScreenData(struct Screen *wb, ULONG size, ULONG type, const struct Screen *s)
{
    if (!list_locked || size != sizeof(screen) || type != WBENCHSCREEN || s) abort();
    *wb = screen;
    return TRUE;
}
static LONG CloseWorkBench(void)
{
    if (list_locked) abort();
    wb_closes++;
    return allow_close;
}
#define pens_forget(ctx, cm) ((void)(cm))
#define screen_bitmap_drop(ctx) abort()
static void SetRast(struct RastPort *rp, ULONG pen) { (void)rp; (void)pen; }
static void m68k_aga_palette(const struct M68KEmuContext *ctx, const struct Screen *s)
{
    (void)ctx;
    (void)s;
}
static void note_screen_in_bases(struct M68KEmuContext *ctx, ULONG ms, BOOL opened)
{
    (void)ctx; (void)ms; (void)opened;
}

static void bug(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
}

static struct Screen *OpenScreenTags(void *ns, ...)
{
    (void)ns;
    return &screen;
}

/* screens on the program's own BitMap are not under test here */
static BOOL screen_bitmap_in(struct M68KEmuContext *ctx, ULONG ms, struct Screen *scr,
                             ULONG mbm, WORD req_w, WORD req_h)
{
    (void)ctx; (void)ms; (void)scr; (void)mbm; (void)req_w; (void)req_h;
    return FALSE;
}

static ULONG pair_block;
static unsigned pair_frees;
static ULONG freed_at, freed_size, watched_block, watched_bytes;
static unsigned watched_frees;

static void M68KEmu_HeapFree(const struct M68KEmuContext *ctx, ULONG addr, ULONG size)
{
    (void)ctx;
    if (addr == watched_block && size == watched_bytes)
        watched_frees++;
    if (addr == pair_block)
        pair_frees++;
    freed_at = addr;
    freed_size = size;
}

static void grow_of(const struct M68KEmuContext *ctx, const struct Window *w, WORD *dw, WORD *dh)
{
    (void)ctx;
    (void)w;
    *dw = *dh = 0;
}

static void window_userport_sync(const struct M68KEmuContext *ctx, ULONG mw, const struct Window *w)
{
    (void)ctx;
    (void)mw;
    (void)w;
}

/* No menus or requester text here. */
struct Image { UWORD unused; };
struct DrawInfo { struct Image *dri_CheckMark; };
struct M68KSysRequestText { struct M68KSysRequestText *next; ULONG window; };
#define strip_detach_window(ctx, w) ((void)0)
static unsigned growth_forgotten;
#define grow_forget(ctx, w) ((void)(ctx), growth_forgotten++)
#define requesters_close_window(ctx, mw) ((void)0)
#define GetScreenDrawInfo(scr) NULL
#define FreeScreenDrawInfo(scr, dri) abort()
static const struct Image *freed_check;
#define image_free(check) (freed_check = (check))
#define free_sysrequest_text(texts) abort()
static struct Window *freed_request;
static void FreeSysRequest(struct Window *w) { freed_request = w; }
static unsigned window_closes;
static void CloseWindow(const struct Window *w) { (void)w; window_closes++; }
static void Delay(ULONG ticks) { (void)ticks; abort(); }

static struct ClipRect *damage;
static BOOL fail_begin, redamaged;
static unsigned gt_begins, gt_ends;

static void BeginRefresh(struct Window *w)
{
    if (fail_begin) return;
    w->Flags |= WFLG_WINDOWREFRESH;
    w->WLayer->Flags |= LAYERUPDATING;
    w->WLayer->ClipRect = damage;
}

static void EndRefresh(struct Window *w, BOOL complete)
{
    w->Flags &= ~WFLG_WINDOWREFRESH;
    w->WLayer->Flags &= ~LAYERUPDATING;
    if (complete && !redamaged) w->WLayer->Flags &= ~LAYERREFRESH;
    /* A regular list after unlock must never reach the program. */
    w->WLayer->ClipRect = damage;
}

static void GT_BeginRefresh(struct Window *w) { gt_begins++; BeginRefresh(w); }
static void GT_EndRefresh(struct Window *w, BOOL complete) { gt_ends++; EndRefresh(w, complete); }

/* The bounds of the native layer stay behind: the bridge may not read them
   after these calls, as another task can close the window. */
static void MoveWindow(struct Window *w, WORD dx, WORD dy)
{
    w->LeftEdge += dx;
    w->TopEdge += dy;
}

static void SizeWindow(struct Window *w, WORD dx, WORD dy)
{
    w->Width += dx;
    w->Height += dy;
    w->GZZWidth += dx;
    w->GZZHeight += dy;
}

/* Intuition changes the flag of the screen on its own task, after the call. */
static unsigned title_calls;
static UWORD title_shown;
static void ShowTitle(const struct Screen *s, UWORD show)
{
    if (s != &screen) abort();
    title_calls++;
    title_shown = show;
}

/* Intuition moves no backdrop window. */
static const struct Window *depth_window;
static unsigned to_back, to_front;
static void WindowToBack(const struct Window *w) { depth_window = w; to_back++; }
static void WindowToFront(const struct Window *w) { depth_window = w; to_front++; }

static struct Layer created, *hit;
static struct RastPort paint;
static unsigned deletions;
static unsigned native_calls;       /* layers calls that take a layer or a list */

/* The other creators' layers. A deleted one's address is used again first. */
struct Made { struct Layer l; struct RastPort rp; const struct Layer *parent; struct Hook *hook; BOOL live; };
static struct Made made[4];

struct Hook;
#define LAYERS_BACKFILL   ((struct Hook *)0)
#define LAYERS_NOBACKFILL ((struct Hook *)1)
/* The list of a native screen keeps its hook. The program's own memory has
   no alignment for a pointer. */
static struct Hook *list_hook(const void *li)
{
    struct Hook *hook;

    memcpy(&hook, li, sizeof(hook));
    return hook;
}
static struct Hook *InstallLayerInfoHook(void *li, struct Hook *hook)
{
    struct Hook *old = list_hook(li);

    if (li == &screen.LayerInfo) abort();
    native_calls++;
    memcpy(li, &hook, sizeof(hook));
    return old;
}
static struct Hook *InstallLayerHook(const struct Layer *l, struct Hook *hook)
{
    struct Hook *old = NULL;

    native_calls += l != NULL;      /* layers returns at once without a layer */
    for (int i = 0; i < 4; i++)
        if (&made[i].l == l)
        {
            old = made[i].hook;
            made[i].hook = hook;
        }
    return old;
}

static struct Layer *CreateUpfrontLayer(struct Layer_Info *li, struct BitMap *bm,
    LONG x, LONG y, LONG right, LONG bottom, ULONG flags, struct BitMap *super)
{
    created = (struct Layer){ .LayerInfo = li, .rp = &paint, .Flags = flags,
                              .bounds = { x, y, right, bottom }, .SuperBitMap = super };
    paint = (struct RastPort){ .Layer = &created, .BitMap = bm };
    return &created;
}

static struct Layer *make_layer(struct Layer_Info *li, struct BitMap *bm, LONG x, LONG y,
    LONG right, LONG bottom, ULONG flags, struct Hook *hook, struct BitMap *super)
{
    struct Made *m = made;

    native_calls++;
    while (m < made + 4 && m->live)
        m++;
    if (m == made + 4) abort();
    *m = (struct Made){ .l = { .LayerInfo = li, .rp = &m->rp, .Flags = flags,
                               .bounds = { x, y, right, bottom }, .SuperBitMap = super },
                        .rp = { .Layer = &m->l, .BitMap = bm }, .hook = hook, .live = TRUE };
    return &m->l;
}
#define CreateBehindLayer(li, bm, x, y, r, b, flags, super) \
    make_layer(li, bm, x, y, r, b, flags, LAYERS_BACKFILL, super)
#define CreateUpfrontHookLayer make_layer
#define CreateBehindHookLayer make_layer
static struct Layer *make_tagged(struct Layer_Info *li, struct BitMap *bm, LONG x, LONG y,
    LONG right, LONG bottom, ULONG flags, const struct TagItem *tags)
{
    struct Layer *l = make_layer(li, bm, x, y, right, bottom, flags, LAYERS_BACKFILL, NULL);

    for (; tags && tags->ti_Tag != TAG_DONE; tags++)
        for (int i = 0; i < 4; i++)
        {
            if (&made[i].l != l) continue;
            if (tags->ti_Tag == LA_BackfillHook) made[i].hook = (struct Hook *)tags->ti_Data;
            if (tags->ti_Tag == LA_SuperBitMap) l->SuperBitMap = (struct BitMap *)tags->ti_Data;
            if (tags->ti_Tag == LA_ChildOf) made[i].parent = (const struct Layer *)tags->ti_Data;
        }
    return l;
}
#define CreateUpfrontLayerTagList make_tagged
#define CreateBehindLayerTagList make_tagged

/* Calls of which only the number counts here. */
static IPTR counted(const void *what)
{
    (void)what;
    native_calls++;
    return (IPTR)&native_calls;
}
#define UpfrontLayer(dummy, l) ((void)(dummy), counted(l))
#define BehindLayer(dummy, l) ((void)(dummy), counted(l))
#define SizeLayer(dummy, l, dw, dh) ((void)(dummy), counted(l))
#define ScrollLayer(dummy, l, dx, dy) ((void)(dummy), counted(l))
#define BeginUpdate(l) counted(l)
#define EndUpdate(l, flag) counted(l)
#define SortLayerCR(l, dx, dy) counted(l)
#define InstallClipRegion(l, region) ((void)(region), (struct Region *)counted(l))
#define MoveSizeLayer(l, dx, dy, dw, dh) counted(l)
#define ChangeLayerShape(l, shape, callback) ((void)(shape), (APTR)counted(l))
#define ScaleLayer(l, tags) counted(l)
#define ChangeLayerVisibility(l, visible) counted(l)
#define LockLayer(dummy, l) ((void)(dummy), counted(l))
#define UnlockLayer(l) counted(l)
#define IsLayerVisible(l) counted(l)
#define IsLayerHiddenBySibling(l, all) ((void)(all), counted(l))
#define LockLayerRom(l) counted(l)
#define UnlockLayerRom(l) counted(l)
#define AttemptLockLayerRom(l) counted(l)
#define SyncSBitMap(l) counted(l)
#define CopySBitMap(l) counted(l)
#define LockLayers(li) counted(li)
#define UnlockLayers(li) counted(li)
#define LockLayerInfo(li) counted(li)
#define UnlockLayerInfo(li) counted(li)
#define FattenLayerInfo(li) counted(li)
#define ThinLayerInfo(li) counted(li)

static struct Layer_Info own_list;  /* what NewLayerInfo() gives, always the same address */
static unsigned disposals;
static void DisposeLayerInfo(const struct Layer_Info *li)
{
    if (li != &own_list) abort();
    native_calls++;
    disposals++;
}

/* Handles as the runtime gives them: a pointer keeps its own, a dropped one
   is used again. */
static ULONG m68k_bptr_out(struct M68KEmuContext *ctx, BPTR b)
{
    ULONG slot = ctx->num_handles;

    for (ULONG i = ctx->num_handles; i-- > 0; )
        if (ctx->handles[i] == b || (!ctx->handles[i] && (slot == ctx->num_handles || ctx->handles[slot] != b)))
            slot = i;
    if (slot == ctx->num_handles) abort();
    ctx->handles[slot] = b;
    return M68KEMU_HANDLE_BASE + 4 * slot;
}
static void m68k_bptr_drop(struct M68KEmuContext *ctx, ULONG v)
{
    if (v >= M68KEMU_HANDLE_BASE)
        ctx->handles[(v - M68KEMU_HANDLE_BASE) / 4] = NULL;
}
#define M68KEmu_GuestValue(ctx, addr, value) (value)
#define M68KEMU_HEAP_BASE HEAP_START

static struct Layer *WhichLayer(const struct Layer_Info *li, LONG x, LONG y)
{
    native_calls++;
    (void)x;
    (void)y;
    return (hit && hit->LayerInfo == li) ? hit : NULL;
}

static LONG MoveLayer(LONG dummy, struct Layer *l, LONG dx, LONG dy)
{
    (void)dummy;
    native_calls++;
    l->bounds.MinX += dx;
    l->bounds.MinY += dy;
    return TRUE;
}

static LONG MoveLayerInFrontOf(struct Layer *l, struct Layer *other)
{
    native_calls++;
    l->front = other->back = NULL;
    l->back = other;
    other->front = l;
    return TRUE;
}

/* As in layers a layer with children stays. */
static struct Hook *deleted_hook, *deleted_list_hook;
static LONG DeleteLayer(LONG dummy, const struct Layer *l)
{
    (void)dummy;
    deletions++;
    for (int i = 0; i < 4; i++)
        if (made[i].live && made[i].parent == l)
            return FALSE;
    for (int i = 0; i < 4; i++)
        if (&made[i].l == l)
        {
            if (!made[i].live) abort();
            made[i].live = FALSE;
            deleted_hook = made[i].hook;
            deleted_list_hook = list_hook(l->LayerInfo);
            return TRUE;
        }
    return l == &created;
}

static void SetAPen(struct RastPort *rp, ULONG pen) { rp->FgPen = (BYTE)pen; }

#include "thunks.inc"
#undef ForeachNode
#define ForeachNode(list, n) for ((n) = *(list); (n); (n) = (n)->next)
#define Forbid() ((void)0)
#define Permit() ((void)0)
#include "answers.inc"

static unsigned checks, failures;

static void check(BOOL condition, const char *description)
{
    checks++;
    if (!condition)
    {
        fprintf(stderr, "FAIL: %s\n", description);
        failures++;
    }
}

enum { MEM_SIZE = HEAP_END, WIN_RP = 0x1000, OWN_RP = 0x1100, COPY_RP = 0x1200 };
enum { LINK_FRONT = 0, LINK_BACK = 4 };     /* Layer.front and Layer.back in the 68k layout */
enum { WIN_BORDERRPORT = 58 };              /* Window.BorderRPort there */

static UWORD get16(const UBYTE *p, ULONG o) { return (UWORD)((p[o] << 8) | p[o + 1]); }

static void put16(UBYTE *p, ULONG o, UWORD v)
{
    p[o] = (UBYTE)(v >> 8);
    p[o + 1] = (UBYTE)v;
}

/* graphics/gfxmacros.h on the 68k copy, with independent offsets */
static void set_open(UBYTE *rp, UBYTE pen) { rp[27] = pen; put16(rp, 32, get16(rp, 32) | AREAOUTLINE); }
static void bndryoff(UBYTE *rp) { put16(rp, 32, get16(rp, 32) & ~AREAOUTLINE); }
static void set_wrmsk(UBYTE *rp, UBYTE mask) { rp[24] = mask; }

static void set_drpt(UBYTE *rp, UWORD pattern)
{
    put16(rp, 34, pattern);
    put16(rp, 32, get16(rp, 32) | FRST_DOT | 0x10);
    rp[30] = 15;
}

static void draw(struct M68KEmuContext *ctx, ULONG rp, WORD x, WORD y)
{
    struct FakeCPU cpu = { .a = { 0, rp }, .d = { (ULONG)(LONG)x, (ULONG)(LONG)y } };
    CALL_DRAW(ctx, &cpu);
}

static void native_call(struct M68KEmuContext *ctx, IPTR (*thunk)(struct M68KEmuContext *, void *),
                        ULONG rp, ULONG value)
{
    struct FakeCPU cpu = { .a = { rp }, .d = { value } };
    thunk(ctx, &cpu);
}

/* A program's other fields, written straight into its RastPort */
static void write_fields(UBYTE *rp)
{
    rp[25] = 4;                 /* FgPen */
    rp[26] = 2;                 /* BgPen */
    rp[28] = JAM1;              /* DrawMode */
    put16(rp, 36, 10);          /* cp_x */
    put16(rp, 38, 20);          /* cp_y */
    put16(rp, 48, 2);           /* PenWidth */
    put16(rp, 50, 3);           /* PenHeight */
    rp[56] = 2;                 /* AlgoStyle FSF_BOLD */
    put16(rp, 64, 1);           /* TxSpacing */
}

static void check_fields(const char *kind)
{
    char text[160];
#define CHECK(cond, what) \
    do { snprintf(text, sizeof(text), "%s: %s", kind, what); check(cond, text); } while (0)
    CHECK(drawn.AOlPen == 5 && (drawn.Flags & AREAOUTLINE), "SetOPen gives the outline pen and AREAOUTLINE");
    CHECK(drawn.LinePtrn == 0xF0F0 && (drawn.Flags & FRST_DOT) && drawn.linpatcnt == 15,
          "SetDrPt gives the pattern, FRST_DOT and the counter");
    CHECK(drawn.Mask == 0x03, "SetWrMsk gives the write mask");
    CHECK(drawn.FgPen == 4 && drawn.BgPen == 2 && drawn.DrawMode == JAM1, "pens and DrawMode reach the call");
    CHECK(drawn.cp_x == 10 && drawn.cp_y == 20, "the pen position reaches the call");
    CHECK(drawn.PenWidth == 2 && drawn.PenHeight == 3, "PenWidth and PenHeight reach the call");
    CHECK(drawn.AlgoStyle == 2 && drawn.TxSpacing == 1, "AlgoStyle and TxSpacing reach the call");
#undef CHECK
}

/* Nothing may be left of a refused call. */
static ULONG try_layer(struct M68KEmuContext *ctx, ULONG info, ULONG bm, ULONG super, ULONG flags)
{
    struct FakeCPU cpu = { .a = { info, bm, super }, .d = { 2, 5, 23, 39, flags } };
    const ULONG records = ctx->num_shadows, heap = heap_next;

    created = (struct Layer){ .Flags = 0 };
    ULONG ml = thunk_layers_CreateUpfrontLayer_m(ctx, &cpu);
    if (!ml)
        check(!created.LayerInfo && ctx->num_shadows == records && heap_next == heap,
              "a refused layer reaches no native call and leaves nothing");
    return ml;
}

/* Layers over the sc_BitMap of a real Screen copy. */
static void check_screen_layer(struct M68KEmuContext *ctx, ULONG ms, const char *what)
{
    static struct Layer_Info own_info;
    const ULONG heap = heap_next;
    ULONG mli = M68KEmu_HeapAlloc(ctx, 256, 0);
    ULONG mbm = shadow_create_by_name(ctx, "BitMap", screen.RastPort.BitMap);
    ULONG ml = try_layer(ctx, ms + M68K_SCR_LAYERINFO, ms + M68K_SCR_BITMAP, 0, 0);

    check(ml && created.LayerInfo == &screen.LayerInfo && paint.BitMap == screen.RastPort.BitMap, what);
    struct FakeCPU cpu = { .a = { 0, ml } };
    check(ml && m68k_read32(ctx, m68k_read32(ctx, ml + M68K_LAYER_RP) + M68K_RP_BITMAP) == ms + M68K_SCR_BITMAP &&
          m68k_read32(ctx, ml + M68K_LAYER_INFO) == ms + M68K_SCR_LAYERINFO,
          "the layer and its port name what the program gave");
    check(thunk_layers_DeleteLayer_m(ctx, &cpu) && !shadow_lookup(ctx, ml) && !ctx->program_layers,
          "the program deletes its layer");
    check(mli && mbm && !try_layer(ctx, mli, ms + M68K_SCR_BITMAP, 0, 0),
          "sc_BitMap with a Layer_Info in the program's memory is refused");
    shadow_register(ctx, mli, &own_info, shadow_find_layout("Layer_Info")->shadow_type);
    check(!try_layer(ctx, mli, ms + M68K_SCR_BITMAP, 0, 0),
          "sc_BitMap with a Layer_Info from NewLayerInfo() is refused");
    shadow_remove(ctx, mli);
    check(!try_layer(ctx, ms + M68K_SCR_LAYERINFO, ms + M68K_SCR_BITMAP, mbm, LAYERSUPER) &&
          !try_layer(ctx, ms + M68K_SCR_LAYERINFO, mbm, ms + M68K_SCR_BITMAP, LAYERSUPER),
          "sc_BitMap is refused as either BitMap of a super BitMap layer");
    shadow_destroy(ctx, shadow_find_layout("BitMap"), mbm);
    heap_next = heap;           /* no record is left there, and the heap is small */
}

static void check_layer_reuse(struct M68KEmuContext *ctx)
{
    ULONG mbm = shadow_create_by_name(ctx, "BitMap", screen.RastPort.BitMap);
    /* A Layer_Info that the program set up in its own memory: no pair. */
    enum { LIST = 0x1A00 };
    struct FakeCPU cpu = { .a = { LIST, mbm }, .d = { 2, 5, 23, 39 } };
    ULONG small = thunk_layers_CreateUpfrontLayer_m(ctx, &cpu);
    ULONG guard = M68KEmu_HeapAlloc(ctx, 8, 0);
    UBYTE saved[M68K_SIZEOF_LAYER_SHADOW + 8];
    check(small && guard == small + M68K_SIZEOF_LAYER_SHADOW &&
          !m68k_layer_borrowed(ctx, small) &&
          m68k_read32(ctx, small + M68K_LAYER_RP) ==
              (sizeof(created.rp) == 8 ? 0 : (ULONG)(IPTR)created.rp),
          "the creator allocates just the Layer");
    memcpy(saved, ctx->mem + small, sizeof(saved));
    hit = &created;
    check(thunk_layers_WhichLayer_m(ctx, &cpu) == small &&
          !memcmp(saved + M68K_SIZEOF_LAYER_SHADOW, ctx->mem + guard, 8),
          "a plain hit reuses only the generated copy");
    cpu.a[1] = small;
    check(thunk_layers_MoveLayer_m(ctx, &cpu) && created.bounds.MinX == 4 &&
          !memcmp(saved, ctx->mem + small, sizeof(saved)),
          "MoveLayer preserves the small copy and both following words");
    check(thunk_layers_DeleteLayer_m(ctx, &cpu) && deletions == 1 &&
          shadow_lookup(ctx, small) == &created, "native delete leaves the generated mapping");

    struct Window win = { .WScreen = &screen, .WLayer = &created, .RPort = &paint };
    created.Window = &win;
    paint.BitMap = screen.RastPort.BitMap;
    ULONG mw = setup_window_shadow(ctx, &win);
    ULONG ml = m68k_read32(ctx, mw + M68K_WIN_WLAYER);
    ULONG mrp = m68k_read32(ctx, mw + M68K_WIN_RPORT);
    check(mw && ml && ml != small && m68k_layer_borrowed(ctx, ml) &&
          thunk_layers_WhichLayer_m(ctx, &cpu) == ml && mrp == ml + M68K_SIZEOF_LAYER_SHADOW &&
          m68k_read32(ctx, ml + M68K_LAYER_RP) == mrp &&
          m68k_read32(ctx, mrp + M68K_RP_LAYER) == ml && resolve_rp(ctx, mrp) == &paint,
          "a window reusing the native address gets a distinct drawable pair");
    m68k_layer_release(ctx, mw);
    shadow_destroy(ctx, shadow_find_layout("Window"), mw);
    check(!shadow_lookup(ctx, ml) && !shadow_lookup(ctx, mrp) &&
          shadow_lookup(ctx, small) == &created && !memcmp(saved, ctx->mem + small, sizeof(saved)),
          "closing releases only the borrowed pair");
    shadow_remove(ctx, small);
    shadow_destroy(ctx, shadow_find_layout("BitMap"), mbm);
}

static void check_clip(struct M68KEmuContext *ctx, ULONG mc, const struct ClipRect *cr, ULONG lobs)
{
    check(m68k_in_mem(ctx, mc, M68K_SIZEOF_CLIPRECT) &&
          (WORD)m68k_read16(ctx, mc + M68K_CR_MINX) == cr->bounds.MinX &&
          (WORD)m68k_read16(ctx, mc + M68K_CR_MINY) == cr->bounds.MinY &&
          (WORD)m68k_read16(ctx, mc + M68K_CR_MAXX) == cr->bounds.MaxX &&
          (WORD)m68k_read16(ctx, mc + M68K_CR_MAXY) == cr->bounds.MaxY &&
          m68k_read32(ctx, mc + M68K_CR_LOBS) == lobs &&
          !m68k_read32(ctx, mc + M68K_CR_BITMAP) &&
          m68k_read32(ctx, mc + M68K_CR_NEXT) == (cr->Next ? mc + M68K_SIZEOF_CLIPRECT : 0),
          "the copy keeps screen coordinates and links without native pointers");
}

static void check_refresh(struct M68KEmuContext *ctx, ULONG mw, ULONG ml, struct Window *w)
{
    struct FakeCPU cpu = { .a = { mw } };
    struct Layer *l = w->WLayer;
    struct ClipRect last = { .bounds = { 7, 37, 64, 39 } };
    struct ClipRect covered = { .Next = &last, .lobs = (struct Layer *)(IPTR)1,
                                .BitMap = l->rp->BitMap, .bounds = { 6, 8, 41, 12 } };
    struct ClipRect first = { .bounds = { -3, 21, 182, 24 } };
    ULONG field = ml + M68K_LAYER_CLIPRECT;
    check(!m68k_read32(ctx, field), "the window starts without a ClipRect copy");
    l->Flags = LAYERREFRESH;
    damage = &first;
    m68k_write32(ctx, mw + M68K_WIN_FLAGS, WFLG_RMBTRAP);
    m68k_write32(ctx, mw + M68K_WIN_FLAGS_SYNC, WFLG_REPORTMOUSE);
    CALL_BeginRefresh(ctx, &cpu);
    ULONG one = m68k_read32(ctx, field);
    check_clip(ctx, one, &first, 0);
    check(m68k_read16(ctx, ml + M68K_LAYER_FLAGS) == (LAYERREFRESH | LAYERUPDATING) &&
          m68k_read32(ctx, mw + M68K_WIN_FLAGS) == (WFLG_WINDOWREFRESH | WFLG_RMBTRAP) &&
          m68k_read32(ctx, mw + M68K_WIN_FLAGS_SYNC) == (WFLG_WINDOWREFRESH | WFLG_REPORTMOUSE),
          "BeginRefresh publishes the native flags without accepting pending window edits");
    CALL_EndRefresh(ctx, &cpu);
    check(!m68k_read32(ctx, field) && m68k_read16(ctx, ml + M68K_LAYER_FLAGS) == LAYERREFRESH &&
          m68k_read32(ctx, mw + M68K_WIN_FLAGS) == WFLG_RMBTRAP &&
          m68k_read32(ctx, mw + M68K_WIN_FLAGS_SYNC) == WFLG_REPORTMOUSE,
          "EndRefresh(FALSE) hides the list and keeps native damage");

    first.Next = &covered;
    ULONG saved = heap_next;
    heap_next = HEAP_END;
    CALL_BeginRefresh(ctx, &cpu);
    check(!m68k_read32(ctx, field), "failed growth hides the old list");
    CALL_EndRefresh(ctx, &cpu);
    heap_next = saved;
    first.Next = NULL;
    first.bounds.MinY++;
    CALL_BeginRefresh(ctx, &cpu);
    check(m68k_read32(ctx, field) == one && heap_next == saved, "failed growth kept the old block");
    check_clip(ctx, one, &first, 0);
    CALL_EndRefresh(ctx, &cpu);

    first.Next = &covered;
    CALL_GT_BeginRefresh(ctx, &cpu);
    ULONG many = m68k_read32(ctx, field);
    check(gt_begins == 1 && many && many != one && freed_at == one &&
          freed_size == M68K_SIZEOF_CLIPRECT &&
          m68k_read16(ctx, ml + M68K_LAYER_FLAGS) == (LAYERREFRESH | LAYERUPDATING),
          "GT_BeginRefresh publishes flags and replaces a small block");
    check_clip(ctx, many, &first, 0);
    check_clip(ctx, many + M68K_SIZEOF_CLIPRECT, &covered, ml);
    check_clip(ctx, many + 2 * M68K_SIZEOF_CLIPRECT, &last, 0);
    watched_block = many;
    watched_bytes = 3 * M68K_SIZEOF_CLIPRECT;
    cpu.d[0] = TRUE;
    CALL_GT_EndRefresh(ctx, &cpu);
    check(gt_ends == 1 && !m68k_read32(ctx, field) && !m68k_read16(ctx, ml + M68K_LAYER_FLAGS),
          "GT_EndRefresh(TRUE) clears the list and reflects completed damage");

    saved = heap_next;
    damage = NULL;
    CALL_BeginRefresh(ctx, &cpu);
    check(!m68k_read32(ctx, field) && heap_next == saved, "an empty update has no list");
    CALL_EndRefresh(ctx, &cpu);
    fail_begin = TRUE;
    l->ClipRect = damage = &last;
    CALL_BeginRefresh(ctx, &cpu);
    check(!m68k_read32(ctx, field), "an aborted BeginRefresh hides the regular list");
    CALL_EndRefresh(ctx, &cpu);
    fail_begin = FALSE;

    l->Flags = LAYERREFRESH;
    redamaged = TRUE;
    CALL_BeginRefresh(ctx, &cpu);
    check(m68k_read32(ctx, field) == many && heap_next == saved, "a shorter list reuses capacity");
    check_clip(ctx, many, &last, 0);
    CALL_EndRefresh(ctx, &cpu);
    check(m68k_read16(ctx, ml + M68K_LAYER_FLAGS) == LAYERREFRESH,
          "damage arriving at unlock survives a complete refresh");
    redamaged = FALSE;
    CALL_BeginRefresh(ctx, &cpu);
    CALL_EndRefresh(ctx, &cpu);
    check(!m68k_read16(ctx, ml + M68K_LAYER_FLAGS) && !m68k_read32(ctx, field) && !watched_frees,
          "EndRefresh(TRUE) hides the list and retains the allocation");
    /* A message sent before that refresh and taken after it. */
    damage = NULL;
    window_refresh_flags(ctx, mw, w, IDCMP_REFRESHWINDOW);
    check(m68k_read16(ctx, ml + M68K_LAYER_FLAGS) == LAYERREFRESH, "a late refresh message sets the flag");
    CALL_BeginRefresh(ctx, &cpu);
    check(m68k_read16(ctx, ml + M68K_LAYER_FLAGS) == LAYERUPDATING && !m68k_read32(ctx, field),
          "BeginRefresh takes the late flag back and shows no damage");
    CALL_EndRefresh(ctx, &cpu);
    check(!m68k_read16(ctx, ml + M68K_LAYER_FLAGS), "nothing of the late message is left");
    damage = &covered;
    l->Flags = LAYERREFRESH | LAYERCOMPOSITED;
    CALL_BeginRefresh(ctx, &cpu);
    check_clip(ctx, m68k_read32(ctx, field), &covered, 0);
    CALL_EndRefresh(ctx, &cpu);
    l->ClipRect = damage = NULL;
    l->Flags = 0;
}

/* The links out of a pair. Their targets can go while the pair stays. */
static BOOL links_zero(struct M68KEmuContext *ctx, ULONG ml)
{
    return ml && !m68k_read32(ctx, ml + M68K_LAYER_WINDOW) && !m68k_read32(ctx, ml + M68K_LAYER_INFO) &&
           !m68k_read32(ctx, ml + M68K_LAYER_SUPERBITMAP) && !m68k_read32(ctx, ml + LINK_FRONT) &&
           !m68k_read32(ctx, ml + LINK_BACK);
}

/* The lock in a layer copy as InitSemaphore() leaves one: free, no queue. */
enum { LOCK_SIZE = 46 };
static BOOL sem_free(struct M68KEmuContext *ctx, ULONG ss)
{
    ULONG queue = ss + SS_WAITQUEUE;
    return ctx->mem[ss + LN_TYPE] == NT_SIGNALSEM && (WORD)m68k_read16(ctx, ss + SS_QUEUECOUNT) == -1 &&
           !m68k_read16(ctx, ss + SS_NESTCOUNT) && !m68k_read32(ctx, ss + SS_OWNER) &&
           m68k_read32(ctx, queue) == queue + 4 && !m68k_read32(ctx, queue + 4) &&
           m68k_read32(ctx, queue + 8) == queue;
}
static BOOL lock_free(struct M68KEmuContext *ctx, ULONG ml)
{
    return ml && sem_free(ctx, ml + M68K_LAYER_LOCK);
}

static void check_window_layer(struct M68KEmuContext *ctx, ULONG ms)
{
    struct RastPort rp = { .BitMap = screen.RastPort.BitMap };
    struct Window win = { .WScreen = &screen, .RPort = &rp };
    struct Layer layer = { .Window = &win, .LayerInfo = &screen.LayerInfo, .rp = &rp,
                           .Flags = 0x1234, .Scroll_X = -3, .Scroll_Y = 7 };
    win.WLayer = rp.Layer = &layer;
    UWORD count = ctx->num_shadows;
    ULONG saved = heap_next;
    heap_next = HEAP_END - M68K_SIZEOF_WINDOW_SHADOW;
    freed_at = freed_size = 0;
    check(!attr_out(ctx, 1, WINDOW_Window, (IPTR)&win) && !window_closes && ctx->num_shadows == count &&
          freed_at == HEAP_END - M68K_SIZEOF_WINDOW_SHADOW && freed_size == M68K_SIZEOF_WINDOW_SHADOW,
          "pair allocation failure leaves the class window open and removes the partial copy");
    heap_next = saved;
    while (ctx->num_shadows < M68KEMU_MAX_SHADOWS - 2)
        shadow_register(ctx, 0x1000 + ctx->num_shadows, &object, 0);
    freed_at = freed_size = 0;
    check(!attr_out(ctx, 1, WINDOW_Window, (IPTR)&win) && !window_closes &&
          freed_at == saved && freed_size == M68K_SIZEOF_WINDOW_SHADOW &&
          ctx->num_shadows == M68KEMU_MAX_SHADOWS - 2 && !m68k_layer_pair(ctx, &layer),
          "RastPort registration failure rolls back the class projection");
    ctx->num_shadows = count;
    ULONG mw = attr_out(ctx, 1, WINDOW_Window, (IPTR)&win);
    check(shadow_lookup(ctx, mw) == &win, "the class can retry projection of the same window");
    ULONG ml = m68k_read32(ctx, mw + M68K_WIN_WLAYER);
    ULONG mrp = m68k_read32(ctx, mw + M68K_WIN_RPORT);
    check(ml && mrp == ml + M68K_SIZEOF_LAYER_SHADOW && m68k_layer_borrowed(ctx, ml) &&
          links_zero(ctx, ml) &&
          m68k_read32(ctx, ml + M68K_LAYER_RP) == mrp &&
          m68k_read32(ctx, mrp + M68K_RP_LAYER) == ml && resolve_rp(ctx, mrp) == &rp &&
          m68k_read32(ctx, mrp + M68K_RP_BITMAP) == ms + M68K_SCR_BITMAP &&
          m68k_read16(ctx, ml + M68K_LAYER_FLAGS) == layer.Flags &&
          (WORD)m68k_read16(ctx, ml + M68K_LAYER_SCROLL_X) == -3 &&
          m68k_read16(ctx, ml + M68K_LAYER_SCROLL_Y) == 7,
          "WLayer and RPort share a drawable pair with the BitMap of the screen");
    struct FakeCPU cpu = { .a = { mw }, .d = { 5, 6 } };
    ctx->mem[mrp + 25] = 9;
    win.WLayer = NULL;
    thunk_intuition_MoveWindow_w(ctx, &cpu);
    thunk_intuition_SizeWindow_w(ctx, &cpu);
    check(m68k_read16(ctx, ml + M68K_LAYER_BOUNDS) == 5 && m68k_read16(ctx, ml + M68K_LAYER_BOUNDS + 2) == 6 &&
          m68k_read16(ctx, ml + M68K_LAYER_BOUNDS + 4) == 9 && m68k_read16(ctx, ml + M68K_LAYER_BOUNDS + 6) == 11,
          "the layer bounds follow the window's own box, without a read of the native layer");
    win.Flags = WFLG_GIMMEZEROZERO;
    win.BorderLeft = 3;
    win.BorderTop = 4;
    thunk_intuition_MoveWindow_w(ctx, &cpu);
    check(m68k_read16(ctx, ml + M68K_LAYER_BOUNDS) == 13 && m68k_read16(ctx, ml + M68K_LAYER_BOUNDS + 2) == 16 &&
          m68k_read16(ctx, ml + M68K_LAYER_BOUNDS + 4) == 17 && m68k_read16(ctx, ml + M68K_LAYER_BOUNDS + 6) == 21,
          "the layer of a GimmeZeroZero window covers its inner area");
    win.Flags = 0;
    win.WLayer = &layer;
    check(resolve_rp(ctx, mrp)->FgPen == 9, "window box refresh preserves a direct pen edit");
    check_refresh(ctx, mw, ml, &win);
    cpu.a[1] = ml;
    unsigned before = deletions;
    check(ml && !thunk_layers_DeleteLayer_m(ctx, &cpu) && deletions == before &&
          shadow_lookup(ctx, mrp) == &rp,
          "DeleteLayer leaves the window's borrowed layer alone");
    m68k_write32(ctx, mw + M68K_WIN_WLAYER, 0);
    m68k_write32(ctx, ml + M68K_LAYER_RP, 0);
    m68k_layer_release(ctx, mw);
    shadow_destroy(ctx, shadow_find_layout("Window"), mw);
    check(!shadow_lookup(ctx, ml) && !shadow_lookup(ctx, mrp) && ctx->num_shadows == count,
          "the pair goes with its window despite changed program links");
    check(watched_frees == 1, "window close returns the full ClipRect block exactly once");
    saved = heap_next;
    heap_next = HEAP_END - M68K_SIZEOF_WINDOW_SHADOW;
    struct Image mark = { 0 };
    win.CheckMark = &mark;
    growth_forgotten = 0;
    check(!m68k_window_shadow(ctx, &win) && window_closes == 1 && growth_forgotten == 1 &&
          freed_check == &mark &&
          ctx->num_shadows == count && freed_at == HEAP_END - M68K_SIZEOF_WINDOW_SHADOW,
          "ordinary open closes the native window and drops its records if the pair will not fit");
    win.CheckMark = NULL;
    heap_next = saved;
    mw = m68k_window_shadow(ctx, &win);
    ml = m68k_read32(ctx, mw + M68K_WIN_WLAYER);
    mrp = m68k_read32(ctx, mw + M68K_WIN_RPORT);
    cpu.a[0] = mw;
    port_busy = TRUE;
    thunk_intuition_CloseWindow(ctx, &cpu);
    check(window_closes == 1 && shadow_lookup(ctx, mw) == &win && shadow_lookup(ctx, ml) == &layer &&
          resolve_rp(ctx, mrp) == &rp, "a refused CloseWindow keeps the window and its pair");
    port_busy = FALSE;
    thunk_intuition_CloseWindow(ctx, &cpu);
    check(mw && ml && mrp && window_closes == 2 && !shadow_lookup(ctx, mw) &&
          !shadow_lookup(ctx, ml) && !shadow_lookup(ctx, mrp) && ctx->num_shadows == count,
          "CloseWindow drops the window and both halves of the pair");

    UWORD twins = ctx->num_own_rps;
    draw(ctx, mrp, 1, 2);
    check(ctx->num_own_rps == twins + 1 && shadow_lookup(ctx, mrp) &&
          shadow_lookup(ctx, mrp) != &rp, "a late draw registers a twin in free memory");
    heap_next = saved;  /* Reissue the just freed window and pair blocks. */
    check(m68k_window_shadow(ctx, &win) == mw && ctx->num_own_rps == twins &&
          m68k_read32(ctx, mw + M68K_WIN_WLAYER) == ml &&
          m68k_read32(ctx, mw + M68K_WIN_RPORT) == mrp &&
          m68k_read32(ctx, ml + M68K_LAYER_RP) == mrp && resolve_rp(ctx, mrp) == &rp,
          "reopening at the same addresses evicts the twin before registering the pair");
    m68k_write32(ctx, COPY_RP, ml);
    check(resolve_rp(ctx, COPY_RP)->Layer == &layer, "a twin accepts a borrowed layer");
    thunk_intuition_FreeSysRequest_m(ctx, &cpu);
    check(freed_request == &win && !shadow_lookup(ctx, mw) && !shadow_lookup(ctx, ml) &&
          !shadow_lookup(ctx, mrp) && ctx->num_shadows == count,
          "FreeSysRequest releases its window pair");
    shadow_register(ctx, ml, &own_bitmap, shadow_find_layout("BitMap")->shadow_type);
    check(!resolve_rp(ctx, COPY_RP)->Layer, "a twin rejects a recycled non-layer address");
    shadow_remove(ctx, ml);
    shadow_register(ctx, ml, &layer, shadow_find_layout("Layer")->shadow_type);
    check(resolve_rp(ctx, COPY_RP)->Layer == &layer, "a twin accepts a generated layer");
    shadow_remove(ctx, ml);
    m68k_write32(ctx, COPY_RP, 0);
    resolve_rp(ctx, COPY_RP);
}

/* The window, layer and RastPort of a native window, each in memory of its
   own, so that the sanitizer sees a read after they are gone. */
struct native { struct Window *w; struct Layer *l; struct RastPort *rp; };
static void native_open(struct native *n)
{
    struct Layer *l = calloc(1, sizeof(*l));
    struct RastPort *rp = calloc(1, sizeof(*rp));
    if (!n->w) n->w = calloc(1, sizeof(*n->w));
    if (!n->w || !l || !rp) abort();
    *l = (struct Layer){ .Window = n->w, .LayerInfo = &screen.LayerInfo, .rp = rp };
    *rp = (struct RastPort){ .Layer = l, .BitMap = screen.RastPort.BitMap };
    *n->w = (struct Window){ .WLayer = l, .RPort = rp, .WScreen = &screen, .Width = 8, .Height = 8 };
    n->l = l;
    n->rp = rp;
}
static void native_close(struct native *n)
{
    free(n->w);
    free(n->l);
    free(n->rp);
    n->w = NULL;
}
struct copy { ULONG mw, ml, mrp; };
static struct copy copy_of(struct M68KEmuContext *ctx, ULONG mw)
{
    struct copy c = { mw, mw ? m68k_read32(ctx, mw + M68K_WIN_WLAYER) : 0,
                      mw ? m68k_read32(ctx, mw + M68K_WIN_RPORT) : 0 };
    return c;
}
/* The layer and port of a window can still be used through its copies. */
static BOOL pair_works(struct M68KEmuContext *ctx, struct copy c, const struct native *n)
{
    return c.ml && c.mrp && shadow_lookup(ctx, c.ml) == n->l && resolve_rp(ctx, c.mrp) == n->rp &&
           m68k_read32(ctx, c.ml + M68K_LAYER_RP) == c.mrp;
}
static void finish_object_dispose(struct M68KEmuContext *ctx, ULONG mo, const Object *o)
{
    if (shadow_lookup(ctx, mo) != o) abort();
    forget_object(ctx, mo);
}
/* Object 1 gets the method and its class closes window n in it, or keeps it. */
static struct native *class_native;
static void native_close(struct native *n);
static void class_native_close(void) { native_close(class_native); }
static IPTR class_method(struct M68KEmuContext *ctx, struct native *n, ULONG id, BOOL frees)
{
    shadow_register(ctx, 1, &object, 31);
    class_window = n->w;
    class_native = n;
    class_frees = frees ? class_native_close : NULL;
    IPTR r = class_close(ctx, 1, &object, id);
    class_window = NULL;
    class_frees = NULL;
    shadow_remove(ctx, 1);
    return r;
}
/* What a program dispatcher does that hands the method to its superclass:
   the call returns to the dispatcher, which still runs. */
static void super_method(struct M68KEmuContext *ctx, struct native *n, ULONG id, BOOL frees)
{
    struct WindowClose closed = { 0 };
    shadow_register(ctx, 1, &object, 31);
    class_window = n->w;
    class_native = n;
    class_frees = frees ? class_native_close : NULL;
    if (window_super_ready(ctx, 1, &object, id, &window_class, &closed))
    {
        DoMethod(&object, id);
        window_super_finish(ctx, 1, &object, id, &closed);
    }
    class_window = NULL;
    class_frees = NULL;
    shadow_remove(ctx, 1);
}
/* Drops the records of a window, and its pair even if a class close has
   taken the window from it. */
static void drop_copy(struct M68KEmuContext *ctx, struct copy c)
{
    if (shadow_lookup(ctx, c.mw)) shadow_remove(ctx, c.mw);
    for (UWORD i = 0; i < ctx->num_shadows; i++)
        if (ctx->shadow_map[i].type == M68K_SHADOW_LAYER && ctx->shadow_map[i].m68k_addr == c.ml)
            ctx->shadow_map[i].layer_owner = c.mw;
    m68k_layer_release(ctx, c.mw);
}
/* What a pair holds before its window goes. A program can read all of it
   later through the addresses it saved. */
struct saved_pair { UBYTE bytes[M68K_SIZEOF_LAYER_SHADOW + M68K_SIZEOF_RASTPORT]; const void *l, *rp; };
static struct saved_pair pair_save(struct M68KEmuContext *ctx, struct copy c)
{
    struct saved_pair s = { .l = shadow_lookup(ctx, c.ml), .rp = shadow_lookup(ctx, c.mrp) };
    memcpy(s.bytes, ctx->mem + c.ml, sizeof(s.bytes));
    pair_block = c.ml;
    pair_frees = 0;
    return s;
}
/* The block is allocated, its bytes are the same and both addresses resolve
   as before. The native layer and port can be gone, so nothing here may read
   them. */
static BOOL pair_kept(struct M68KEmuContext *ctx, struct copy c, const struct saved_pair *s)
{
    return s->l && s->rp && !pair_frees && shadow_lookup(ctx, c.ml) == s->l &&
           shadow_lookup(ctx, c.mrp) == s->rp &&
           !memcmp(s->bytes, ctx->mem + c.ml, sizeof(s->bytes));
}

/* Object 1 holds a window that its class can close in three methods, for a
   native caller or for a program dispatcher. The copy of a window that is
   gone goes, and its layer and port stay for who saved their addresses.
   While the class still names the window all of them stay. */
static void check_class_close(struct M68KEmuContext *ctx)
{
    static const ULONG closing[] = { WM_CLOSE, WM_ICONIFY, OM_DISPOSE };
    struct native a = { 0 }, b = { 0 };
    UWORD count = ctx->num_shadows;
    ULONG start = heap_next;
    native_open(&a);
    native_open(&b);
    struct copy ca = copy_of(ctx, attr_out(ctx, 1, WINDOW_Window, (IPTR)a.w));
    check(attr_out(ctx, 2, WINDOW_Window, (IPTR)a.w) == ca.mw && !attr_out(ctx, 1, WINDOW_Window, 0) &&
          shadow_lookup(ctx, ca.mw) == a.w, "both objects that name a window get its one copy");
    struct copy cb = copy_of(ctx, attr_out(ctx, 1, WINDOW_Window, (IPTR)b.w));
    check(cb.mw && cb.mw != ca.mw && shadow_lookup(ctx, ca.mw) == a.w && pair_works(ctx, ca, &a),
          "an unknown window in the answer leaves the first one its copies");

    freed_at = 0;
    keep_window = TRUE;
    for (int i = 0; i < 2; i++)
    {
        class_id = 0;
        class_method(ctx, &b, closing[i], TRUE);
        check(class_id == closing[i] && shadow_lookup(ctx, cb.mw) == b.w && pair_works(ctx, cb, &b),
              "a window that the class keeps open keeps its copies");
    }
    keep_window = FALSE;
    refuse_query = TRUE;
    for (int i = 0; i < 3; i++)
    {
        class_id = 0;
        check(!class_method(ctx, &b, closing[i], TRUE) && !class_id && shadow_lookup(ctx, cb.mw) == b.w &&
              pair_works(ctx, cb, &b), "a refused query closes nothing");
    }
    refuse_query = FALSE;
    check(!freed_at, "none of these frees a copy");
    for (int i = 0; i < 6; i++)
    {
        if (i)
        {
            native_open(&b);
            cb = copy_of(ctx, attr_out(ctx, 1, WINDOW_Window, (IPTR)b.w));
        }
        struct saved_pair sb = pair_save(ctx, cb);
        class_id = 0;
        if (i < 3) class_method(ctx, &b, closing[i], TRUE);
        else super_method(ctx, &b, closing[i - 3], TRUE);
        check(cb.ml && class_id == closing[i % 3] && !b.w && !shadow_lookup(ctx, cb.mw) && freed_at == cb.mw,
              "a window that its class closed takes its copy along");
        check(pair_kept(ctx, cb, &sb), "the layer and port that a dispatcher saved stay as they were");
        check(shadow_lookup(ctx, ca.mw) == a.w && pair_works(ctx, ca, &a), "another window keeps its own");
        drop_copy(ctx, cb);
    }
    drop_copy(ctx, ca);
    check(ctx->num_shadows == count, "no entry of either window is left");
    heap_next = start;
    native_close(&a);
}

/* Window a closes, and another one opens at its address. If its class closed
   it, the new window gets copies of its own. If nobody told the bridge, as
   when other native code closes it, both ways of naming the new one do what master does:
   an answer gives the old copy, and an open makes a second record, which a
   lookup by the native address does not find. That is master's defect. What
   the area adds must not make it worse: the old copies stay allocated, and
   nothing reads the closed window or its layer. */
static void check_address_reused(struct M68KEmuContext *ctx, BOOL seen, BOOL same_layer)
{
    struct native a = { 0 };
    UWORD count = ctx->num_shadows;
    native_open(&a);
    struct copy old = copy_of(ctx, attr_out(ctx, 1, WINDOW_Window, (IPTR)a.w));
    struct Layer *gone = a.l;
    struct RastPort *gone_rp = a.rp;
    struct saved_pair saved = pair_save(ctx, old);
    freed_at = 0;
    if (seen)
    {
        UWORD twins = ctx->num_own_rps;
        if (same_layer) super_method(ctx, &a, WM_CLOSE, FALSE);
        else class_method(ctx, &a, WM_CLOSE, FALSE);
        check(!shadow_lookup(ctx, old.mw) && freed_at == old.mw && pair_kept(ctx, old, &saved),
              "WM_CLOSE leaves the layer and port copies");
        check(resolve_rp(ctx, old.mrp) == gone_rp && ctx->num_own_rps == twins,
              "the saved port address is not taken for a port of the program");
        heap_again = old.mw;            /* the new window's copy goes there */
        heap_again_size = M68K_SIZEOF_WINDOW_SHADOW;
    }
    if (same_layer)
        *a.w = (struct Window){ .WLayer = gone, .RPort = gone_rp, .WScreen = &screen, .Width = 9 };
    else
    {
        native_open(&a);
        free(gone);
        free(gone_rp);
    }
    ULONG full = heap_next;
    if (!seen)
    {
        heap_next = HEAP_END;
        check(attr_out(ctx, 2, WINDOW_Window, (IPTR)a.w) == old.mw,
              "a window closed unseen: an answer gives the old copy, without memory");
        heap_next = full;
    }
    struct copy fresh = copy_of(ctx, seen ? attr_out(ctx, 2, WINDOW_Window, (IPTR)a.w)
                                          : m68k_window_shadow(ctx, a.w));
    check(fresh.mw && (fresh.mw == old.mw) == seen && fresh.ml != old.ml && pair_works(ctx, fresh, &a) &&
          m68k_layer_pair(ctx, a.l) == fresh.ml,
          "the new window has a copy, a layer and a port of its own");
    check(native_to_m68k(ctx, a.w, M68K_SHADOW_WINDOW) == (seen ? fresh.mw : old.mw),
          "a lookup by address finds the record that master finds");
    struct FakeCPU cpu = { .a = { 0, old.ml } };
    unsigned before = deletions;
    check(!thunk_layers_DeleteLayer_m(ctx, &cpu) && deletions == before,
          "DeleteLayer refuses the older pair as well");
    m68k_write32(ctx, COPY_RP, old.ml);
    check(resolve_rp(ctx, COPY_RP)->Layer == gone, "a copied port still finds the older pair's layer");
    m68k_write32(ctx, COPY_RP, 0);
    resolve_rp(ctx, COPY_RP);

    cpu.a[0] = fresh.mw;
    thunk_intuition_CloseWindow(ctx, &cpu);
    check(!shadow_lookup(ctx, fresh.mw) && !shadow_lookup(ctx, fresh.ml) && !shadow_lookup(ctx, fresh.mrp) &&
          pair_kept(ctx, old, &saved) && (seen || shadow_lookup(ctx, old.mw) == a.w),
          "closing it releases its own copies and leaves the older ones");
    if (seen)
    {
        /* The record of a screen's copy at the address of the old window's,
           and the release that closing the screen makes. */
        struct Screen other = { 0 };
        shadow_register(ctx, old.mw, &other, shadow_find_layout("Screen")->shadow_type);
        m68k_layer_release(ctx, old.mw);
        check(pair_kept(ctx, old, &saved), "the release for a screen there leaves the older pair alone");
        shadow_remove(ctx, old.mw);
    }
    drop_copy(ctx, old);
    check(ctx->num_shadows == count, "no entry of either window is left at that address");
    native_close(&a);
}

/* What the bridge writes for a refresh message is there when the class
   closes the window. The program saved the addresses of the layer and port.
   The conversion of the message itself is under test elsewhere. */
static void check_message_taken(struct M68KEmuContext *ctx)
{
    struct native a = { 0 };
    UWORD count = ctx->num_shadows;
    ULONG start = heap_next;
    native_open(&a);
    struct copy c = copy_of(ctx, attr_out(ctx, 1, WINDOW_Window, (IPTR)a.w));
    const struct IntuiMessage refresh = { IDCMP_REFRESHWINDOW, a.w };
    imsg_window_out(ctx, c.mw, &refresh);
    struct saved_pair s = pair_save(ctx, c);
    check((m68k_read16(ctx, c.ml + M68K_LAYER_FLAGS) & LAYERREFRESH) &&
          m68k_read16(ctx, c.ml + M68K_LAYER_BOUNDS + 4) == 7, "the message brings the damage flag and the box");
    super_method(ctx, &a, WM_CLOSE, FALSE);
    check(!shadow_lookup(ctx, c.mw) && pair_kept(ctx, c, &s) && resolve_rp(ctx, c.mrp) == a.rp,
          "what a message wrote before the class closed its window stays in the layer and port copies");
    drop_copy(ctx, c);
    check(ctx->num_shadows == count, "nothing of the window is left");
    heap_next = start;
    native_close(&a);
}

/* A lookup without a type has a bare address and no layer in hand. It gives the
   pair as long as nothing has retired it. */
static BOOL untyped(struct M68KEmuContext *ctx, const struct saved_pair *saved, ULONG ml, ULONG mrp)
{
    return native_to_m68k(ctx, (APTR)(IPTR)saved->l, 0) == ml && native_to_m68k(ctx, (APTR)(IPTR)saved->rp, 0) == mrp;
}

/* Another window opens where a closed one had its layer, its port or both,
   and the bridge meets it before the program asks for its copy. The old
   window was closed by its class, or unseen. */
static void check_native_reused(struct M68KEmuContext *ctx, BOOL seen, BOOL same_layer, BOOL same_port, ULONG ms)
{
    struct native a = { 0 }, b = { 0 };
    UWORD count = ctx->num_shadows;
    ULONG start = heap_next, owned;
    native_open(&a);
    struct copy old = copy_of(ctx, attr_out(ctx, 1, WINDOW_Window, (IPTR)a.w));
    struct saved_pair saved = pair_save(ctx, old);
    if (seen) super_method(ctx, &a, WM_CLOSE, FALSE);
    native_open(&b);
    if (same_layer) { free(b.l); b.l = a.l; } else free(a.l);
    if (same_port) { free(b.rp); b.rp = a.rp; } else free(a.rp);
    free(a.w);
    *b.l = (struct Layer){ .Window = b.w, .LayerInfo = &screen.LayerInfo, .rp = b.rp,
                           .bounds = { 40, 41, 50, 51 }, .Flags = 0x40, .Scroll_X = 3 };
    *b.rp = (struct RastPort){ .Layer = b.l, .BitMap = screen.RastPort.BitMap, .FgPen = 5 };
    b.w->WLayer = b.l;
    b.w->RPort = b.rp;
    /* Nothing has looked at the new layer yet. The older pair is retired if the
       bridge saw the close. If not, it is still the answer: a known limit. */
    check(untyped(ctx, &saved, seen ? 0 : old.ml, seen ? 0 : old.mrp) && pair_kept(ctx, old, &saved),
          "before any layer call a lookup without a type gives the older pair only after an unseen close");
    struct FakeCPU at = { .a = { ms + M68K_SCR_LAYERINFO } }, move = { .a = { 0, old.ml }, .d = { 1, 1 } };
    hit = b.l;
    check(!thunk_layers_WhichLayer_m(ctx, &at) && pair_kept(ctx, old, &saved),
          "a hit on a window without a copy does not give the older pair");
    hit = NULL;
    if (same_layer)
        check(thunk_layers_MoveLayer_m(ctx, &move) && b.l->bounds.MinX == 41 && pair_kept(ctx, old, &saved),
              "a layer call that reaches the new layer writes nothing into the older pair");
    m68k_layer_refresh(ctx, b.l);
    const struct ClipRect one = { .bounds = { 1, 2, 3, 4 } };
    layer_clips_out(ctx, b.l, &one);
    check(!m68k_layer_pair(ctx, b.l) && pair_kept(ctx, old, &saved), "a refresh leaves the older pair alone");
    ULONG mrp = m68k_method_rp(ctx, b.rp, &owned);
    check(mrp && mrp == owned && mrp != old.mrp && !m68k_read32(ctx, mrp + M68K_RP_LAYER) &&
          pair_kept(ctx, old, &saved), "a method gets a port of its own, not that of the older pair");
    if (owned) m68k_rp_remove(ctx, owned);
    /* The calls above met the older layer's address only if it is used again.
       With the port's alone nothing retires the older pair: a known limit. */
    BOOL retired = seen || same_layer;
    check(untyped(ctx, &saved, retired ? 0 : old.ml, retired ? 0 : old.mrp),
          "a retired pair is skipped without a type as well, one whose layer was not met is not");
    struct copy fresh = copy_of(ctx, attr_out(ctx, 2, WINDOW_Window, (IPTR)b.w));
    check(fresh.ml && fresh.ml != old.ml && pair_works(ctx, fresh, &b) && m68k_layer_pair(ctx, b.l) == fresh.ml &&
          m68k_method_rp(ctx, b.rp, &owned) == fresh.mrp && !owned && pair_kept(ctx, old, &saved),
          "the new window's own copy then answers for its layer and port");
    check(native_to_m68k(ctx, b.l, 0) == fresh.ml &&
          native_to_m68k(ctx, b.rp, 0) == (same_port && !retired ? old.mrp : fresh.mrp),
          "without a type the new copy answers too, but for a port whose older pair is not retired");
    drop_copy(ctx, fresh);
    drop_copy(ctx, old);
    check(ctx->num_shadows == count, "no record of either window is left there");
    heap_next = start;
    native_close(&b);
}

/* The layers next to a window's can close where nothing tells the bridge,
   so the program sees no link to them, as on master. */
static void check_layer_links(struct M68KEmuContext *ctx)
{
    struct native a = { 0 }, b = { 0 };
    native_open(&a);
    native_open(&b);
    a.l->back = b.l;
    b.l->front = a.l;
    struct copy cb = copy_of(ctx, m68k_window_shadow(ctx, b.w)), ca = copy_of(ctx, m68k_window_shadow(ctx, a.w));
    m68k_layer_refresh(ctx, b.l);
    check(ca.ml && cb.ml && !m68k_read32(ctx, ca.ml + LINK_FRONT) && !m68k_read32(ctx, ca.ml + LINK_BACK) &&
          !m68k_read32(ctx, cb.ml + LINK_FRONT) && !m68k_read32(ctx, cb.ml + LINK_BACK),
          "the links to the neighbours read zero");
    struct FakeCPU cpu = { .a = { ca.ml, cb.ml } };
    a.l->Flags = 0x1111;
    b.l->Flags = 0x2222;
    check(thunk_layers_MoveLayerInFrontOf_m(ctx, &cpu) && a.l->back == b.l &&
          m68k_read16(ctx, ca.ml + M68K_LAYER_FLAGS) == 0x1111 &&
          m68k_read16(ctx, cb.ml + M68K_LAYER_FLAGS) == 0x2222 &&
          !m68k_read32(ctx, ca.ml + LINK_BACK) && !m68k_read32(ctx, cb.ml + LINK_FRONT),
          "a relative move refreshes both pairs and still gives no link");
    drop_copy(ctx, ca);
    drop_copy(ctx, cb);
    native_close(&a);
    native_close(&b);
}

/* The layer of a child starts from the parent's layer: inside the borders of
   a GimmeZeroZero parent, which the child's own position leaves out. The
   copy keeps the bounds from the open, as the child's fields do not give
   them. */
static void check_child_box(struct M68KEmuContext *ctx)
{
    for (int gzz = 0; gzz < 4; gzz++)
    {
        struct native p = { 0 }, c = { 0 };
        WORD in_x = (gzz & 1) ? 3 : 0, in_y = (gzz & 1) ? 4 : 0;
        native_open(&p);
        native_open(&c);
        p.w->LeftEdge = 40;
        p.w->TopEdge = 30;
        c.w->parent = p.w;
        c.w->LeftEdge = 40 + 10;
        c.w->TopEdge = 30 + 11;
        if (gzz & 2)
        {
            c.w->Flags = WFLG_GIMMEZEROZERO;
            c.w->BorderLeft = 5;
            c.w->BorderTop = 6;
            c.w->GZZWidth = c.w->GZZHeight = 2;
        }
        WORD x = 40 + in_x + 10 + c.w->BorderLeft, y = 30 + in_y + 11 + c.w->BorderTop;
        WORD size = (gzz & 2) ? 2 : 8;
        c.l->bounds.MinX = x;
        c.l->bounds.MinY = y;
        c.l->bounds.MaxX = x + size - 1;
        c.l->bounds.MaxY = y + size - 1;
        c.l->Flags = 1;
        c.l->Scroll_X = c.l->Scroll_Y = 9;
        struct copy cc = copy_of(ctx, m68k_window_shadow(ctx, c.w));
        struct FakeCPU cpu = { .a = { cc.mw }, .d = { 5, 6 } };
        check(m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS) == x && m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 2) == y,
              "a child's copy starts with the bounds of its layer");
        thunk_intuition_MoveWindow_w(ctx, &cpu);
        thunk_intuition_SizeWindow_w(ctx, &cpu);
        c.l->bounds.MinX += 5;
        c.l->bounds.MaxY += 7;
        m68k_layer_refresh(ctx, c.l);
        check(m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS) == x && m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 2) == y &&
              m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 4) == x + size - 1 &&
              m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 6) == y + size - 1,
              "the layer copy of a child keeps the bounds from the open after a move, a resize and a refresh of the copy");
        check(!m68k_read16(ctx, cc.ml + M68K_LAYER_FLAGS) && !m68k_read16(ctx, cc.ml + M68K_LAYER_SCROLL_X) &&
              !m68k_read16(ctx, cc.ml + M68K_LAYER_SCROLL_Y) && links_zero(ctx, cc.ml),
              "the layer copy of a child shows no links, flags or scroll offsets");
        drop_copy(ctx, cc);
        native_close(&p);
        native_close(&c);
    }
}

/* A window moves, then has damage. The rectangles are in screen coordinates,
   which the old box of a child does not match: its copy shows none, and no
   flag that would announce them. */
static void check_child_refresh(struct M68KEmuContext *ctx)
{
    for (unsigned k = 0; k < 4; k++)
    {
        struct native p = { 0 }, c = { 0 };
        ULONG start = heap_next;
        BOOL child = k & 1, gt = k & 2;
        native_open(&p);
        native_open(&c);
        if (child) c.w->parent = p.w;
        struct copy cc = copy_of(ctx, m68k_window_shadow(ctx, c.w));
        struct ClipRect one = { .bounds = { 21, 2, 24, 5 } };
        struct FakeCPU cpu = { .a = { cc.mw }, .d = { 20, 0 } };
        thunk_intuition_MoveWindow_w(ctx, &cpu);
        c.l->bounds.MinX = 20;
        c.l->bounds.MaxX = 27;
        c.l->Flags = LAYERREFRESH;
        damage = &one;
        window_refresh_flags(ctx, cc.mw, c.w, IDCMP_REFRESHWINDOW);
        check(m68k_read16(ctx, cc.ml + M68K_LAYER_FLAGS) == (child ? 0 : LAYERREFRESH),
              "a refresh message sets no flag in the layer copy of a child");
        if (gt) CALL_GT_BeginRefresh(ctx, &cpu);
        else CALL_BeginRefresh(ctx, &cpu);
        ULONG list = m68k_read32(ctx, cc.ml + M68K_LAYER_CLIPRECT);
        check((m68k_read32(ctx, cc.mw + M68K_WIN_FLAGS) & WFLG_WINDOWREFRESH) &&
              m68k_read16(ctx, cc.ml + M68K_LAYER_FLAGS) == (child ? 0 : (LAYERREFRESH | LAYERUPDATING)) &&
              (!list) == child, "a refresh shows rectangles and flags, and none for a child that has moved");
        if (!child) check_clip(ctx, list, &one, 0);
        layer_clips_out(ctx, c.l, &one);
        m68k_layer_refresh(ctx, c.l);
        check((!m68k_read32(ctx, cc.ml + M68K_LAYER_CLIPRECT)) == child &&
              (!m68k_read16(ctx, cc.ml + M68K_LAYER_FLAGS)) == child, "BeginUpdate does the same");
        cpu.d[0] = TRUE;
        if (gt) CALL_GT_EndRefresh(ctx, &cpu);
        else CALL_EndRefresh(ctx, &cpu);
        check(!m68k_read32(ctx, cc.ml + M68K_LAYER_CLIPRECT) && !m68k_read16(ctx, cc.ml + M68K_LAYER_FLAGS) &&
              !(m68k_read32(ctx, cc.mw + M68K_WIN_FLAGS) & WFLG_WINDOWREFRESH), "the end of a refresh hides it all");
        damage = NULL;
        drop_copy(ctx, cc);
        heap_next = start;
        native_close(&p);
        native_close(&c);
    }
}

/* Records move to the slots of others, and slots and program addresses are
   used again. A window keeps its own answer about a parent through that. */
static void check_child_record(struct M68KEmuContext *ctx)
{
    struct native p = { 0 }, c = { 0 }, first = { 0 }, later = { 0 };
    UWORD count = ctx->num_shadows;
    native_open(&p);
    native_open(&c);
    native_open(&first);
    native_open(&later);
    c.w->parent = p.w;
    ULONG start = heap_next;
    struct copy cc = copy_of(ctx, m68k_window_shadow(ctx, c.w)), cf = copy_of(ctx, m68k_window_shadow(ctx, first.w));
    check(child_window_copy(ctx, cc.mw) && child_window_copy(ctx, cc.ml) &&
          !child_window_copy(ctx, cf.mw) && !child_window_copy(ctx, cf.ml),
          "a child window and its layer copy are noted as such, and no other");
    drop_copy(ctx, cc);
    check(!child_window_copy(ctx, cf.mw) && !child_window_copy(ctx, cf.ml),
          "a record that moves to the slot of a child keeps its own answer");
    heap_next = start;
    struct copy cl = copy_of(ctx, m68k_window_shadow(ctx, later.w));
    struct FakeCPU cpu = { .a = { cl.mw }, .d = { 5, 6 } };
    thunk_intuition_MoveWindow_w(ctx, &cpu);
    check(cl.mw == cc.mw && cl.ml == cc.ml && !child_window_copy(ctx, cl.mw) && !child_window_copy(ctx, cl.ml) &&
          m68k_read16(ctx, cl.ml + M68K_LAYER_BOUNDS) == 5 && m68k_read16(ctx, cl.ml + M68K_LAYER_BOUNDS + 2) == 6,
          "a window at the program address of a closed child follows its own box");
    drop_copy(ctx, cf);
    drop_copy(ctx, cl);
    heap_next = start;
    check(ctx->num_shadows == count, "no entry of these windows is left");
    native_close(&p);
    native_close(&c);
    native_close(&first);
    native_close(&later);
}

/* The user moves and resizes a window, and its parent with it: only messages
   tell the program. The layer of a window, a backdrop window too, starts from
   the screen. That of a child starts from the parent's layer, and its copy
   keeps the bounds from the open: here the parent moves between the reads of
   the child's position and of its layer, and then comes back. */
static void check_message_box(struct M68KEmuContext *ctx)
{
    static const ULONG classes[] = { IDCMP_NEWSIZE, IDCMP_CHANGEWINDOW, IDCMP_REFRESHWINDOW };
    enum { GZZ = 1, CHILD = 2, GZZ_PARENT = 4, BACKDROP = 8 };
    static const UBYTE kinds[] = { 0, GZZ, BACKDROP, BACKDROP | GZZ, CHILD, CHILD | GZZ,
                                   CHILD | GZZ_PARENT, CHILD | GZZ_PARENT | GZZ };
    for (unsigned k = 0; k < sizeof(kinds); k++)
    {
        struct native p = { 0 }, c = { 0 };
        BOOL gzz = kinds[k] & GZZ;
        WORD in_x = (kinds[k] & GZZ_PARENT) ? 3 : 0, in_y = (kinds[k] & GZZ_PARENT) ? 4 : 0;
        native_open(&p);
        native_open(&c);
        p.w->LeftEdge = 40;
        p.w->TopEdge = 30;
        c.w->LeftEdge = 50;
        c.w->TopEdge = 41;
        c.w->Flags = (gzz ? WFLG_GIMMEZEROZERO : 0) | ((kinds[k] & BACKDROP) ? WFLG_BACKDROP : 0);
        if (kinds[k] & CHILD) c.w->parent = p.w;
        if (gzz)
        {
            c.w->BorderLeft = 5;
            c.w->BorderTop = 6;
            c.w->GZZWidth = c.w->GZZHeight = 2;
        }
        WORD dx = in_x + c.w->BorderLeft, dy = in_y + c.w->BorderTop;
        c.l->bounds.MinX = 50 + dx;
        c.l->bounds.MinY = 41 + dy;
        c.l->bounds.MaxX = c.l->bounds.MinX + (gzz ? 2 : 8) - 1;
        c.l->bounds.MaxY = c.l->bounds.MinY + (gzz ? 2 : 8) - 1;
        BOOL child = kinds[k] & CHILD;
        if (child) c.w->LeftEdge += 20;
        struct copy cc = copy_of(ctx, m68k_window_shadow(ctx, c.w));
        if (child) c.w->LeftEdge -= 20;
        BOOL good = cc.ml != 0;
        for (WORD step = 0; step < 6 && good; step++)
        {
            const struct IntuiMessage msg = { classes[step % 3], c.w };
            if (step >= 3)              /* at the open first, then after a drag of both */
            {
                p.w->LeftEdge += 7;
                c.w->LeftEdge += 7;
                c.w->TopEdge -= 2;
                SizeWindow(c.w, 3, 1);
            }
            WORD n = (step < 3 || child) ? 0 : step - 2, x = 50 + dx + 7 * n, y = 41 + dy - 2 * n;
            imsg_window_out(ctx, cc.mw, &msg);
            good = m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS) == x &&
                   m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 2) == y &&
                   m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 4) == x + (gzz ? 2 : 8) + 3 * n - 1 &&
                   m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 6) == y + (gzz ? 2 : 8) + n - 1;
        }
        if (!good) fprintf(stderr, "window kind %u: ", kinds[k]);
        check(good, "a size, change or refresh message gives the layer box, and leaves a child's as at the open");
        drop_copy(ctx, cc);
        native_close(&p);
        native_close(&c);
    }
}

/* Another program's screen closed unseen, and a live Layer_Info is where the
   one inside that screen was. A class window whose layer uses it: the rest
   of the closed screen must not be read, whatever is there now. */
static void check_screen_gone(struct M68KEmuContext *ctx, ULONG ms)
{
    struct native a = { 0 };
    struct Screen *old = calloc(1, sizeof(*old));
    if (!old) abort();
    ULONG mold = shadow_create_by_name(ctx, "Screen", old);
    native_open(&a);
    old->RastPort.BitMap = a.rp->BitMap;
    a.l->SuperBitMap = a.rp->BitMap;
    a.l->LayerInfo = &old->LayerInfo;
    struct copy c = copy_of(ctx, attr_out(ctx, 1, WINDOW_Window, (IPTR)a.w));
    check(mold && mold != ms && m68k_read32(ctx, c.mrp + M68K_RP_BITMAP) == ms + M68K_SCR_BITMAP &&
          links_zero(ctx, c.ml),
          "a Layer_Info at the address of a closed screen's leads to no read of that screen");
    m68k_layer_refresh(ctx, a.l);
    check(m68k_read32(ctx, c.mrp + M68K_RP_BITMAP) == ms + M68K_SCR_BITMAP, "nor does a refresh of the layer");
    drop_copy(ctx, c);
    shadow_destroy(ctx, shadow_find_layout("Screen"), mold);
    native_close(&a);
    free(old);
}

/* A window opens at A, moves to B, is met there by a call that has its layer
   in hand, and moves back to A. The copy of a child shows A throughout. */
static void check_box_round_trip(struct M68KEmuContext *ctx, ULONG ms)
{
    for (unsigned k = 0; k < 8; k++)
    {
        struct native p = { 0 }, c = { 0 };
        BOOL child = k & 1, hits = k & 2, user = k & 4;
        native_open(&p);
        native_open(&c);
        if (child) c.w->parent = p.w;
        c.w->LeftEdge = c.l->bounds.MinX = 50;
        c.w->TopEdge = c.l->bounds.MinY = 41;
        c.l->bounds.MaxX = 57;
        c.l->bounds.MaxY = 48;
        struct copy cc = copy_of(ctx, m68k_window_shadow(ctx, c.w));
        BOOL good = cc.ml != 0;
        for (WORD x = 80; x >= 50 && good; x -= 30)
        {
            struct FakeCPU move = { .a = { cc.mw }, .d = { (ULONG)(x - c.w->LeftEdge) } };
            if (user)
            {
                const struct IntuiMessage msg = { IDCMP_CHANGEWINDOW, c.w };
                MoveWindow(c.w, x - c.w->LeftEdge, 0);
                imsg_window_out(ctx, cc.mw, &msg);
            }
            else
                thunk_intuition_MoveWindow_w(ctx, &move);
            c.l->bounds.MinX = x;
            c.l->bounds.MaxX = x + 7;
            WORD want = child ? 50 : x;
            good = m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS) == want;
            if (x == 50) break;
            struct FakeCPU call = { .a = { hits ? ms + M68K_SCR_LAYERINFO : 0, cc.ml } };
            hit = c.l;
            ULONG got = hits ? thunk_layers_WhichLayer_m(ctx, &call) : thunk_layers_MoveLayer_m(ctx, &call);
            good = good && (hits ? got == cc.ml : got != 0) &&
                   m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS) == want &&
                   m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 4) == want + 7;
        }
        if (!good) fprintf(stderr, "round trip %u: ", k);
        check(good && m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS) == 50 &&
              m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 2) == 41 &&
              m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 4) == 57 &&
              m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS + 6) == 48,
              "a window that moves away, is met by a layer call and comes back shows its box");
        hit = NULL;
        drop_copy(ctx, cc);
        native_close(&p);
        native_close(&c);
    }
}

static void check_child_border(struct M68KEmuContext *ctx, ULONG ms)
{
    struct native p = { 0 }, c = { 0 };
    ULONG start = heap_next;
    native_open(&p);
    native_open(&c);
    struct RastPort edge = { .BitMap = screen.RastPort.BitMap };
    struct Layer border = { .Window = c.w, .LayerInfo = &screen.LayerInfo, .rp = &edge,
                            .bounds = { 4, 5, 60, 70 }, .Flags = 1, .Scroll_X = 9 };
    edge.Layer = &border;
    c.w->parent = p.w;
    c.w->Flags = WFLG_GIMMEZEROZERO;
    c.w->BorderRPort = &edge;
    struct copy cc = copy_of(ctx, m68k_window_shadow(ctx, c.w));
    struct FakeCPU cpu = { .a = { ms + M68K_SCR_LAYERINFO } };
    hit = &border;
    ULONG mb = thunk_layers_WhichLayer_m(ctx, &cpu);
    check(mb && mb != cc.ml && links_zero(ctx, mb) &&
          !m68k_read32(ctx, mb + M68K_LAYER_RP) && !m68k_layer_pair(ctx, &border),
          "the border of a child gives a plain copy without a port");
    hit = NULL;
    shadow_remove(ctx, mb);
    drop_copy(ctx, cc);
    heap_next = start;
    native_close(&p);
    native_close(&c);
}

static void layer_at(struct Layer *l, WORD x, WORD y)
{
    l->bounds.MinX = x;
    l->bounds.MinY = y;
    l->bounds.MaxX = x + 7;
    l->bounds.MaxY = y + 7;
}

/* Every path that writes a layer copy, on a child whose layer has changed in
   all that they copy. The whole copy stays as it was made at the open: the
   bounds, its port and a free lock, and zero elsewhere. */
static void check_child_untouched(struct M68KEmuContext *ctx, ULONG ms)
{
    struct native p = { 0 }, c = { 0 }, other = { 0 };
    ULONG start = heap_next;
    native_open(&p);
    native_open(&c);
    native_open(&other);
    c.w->parent = p.w;
    layer_at(c.l, 10, 11);
    c.l->Flags = 1;
    c.l->Scroll_X = c.l->Scroll_Y = 3;
    c.l->SuperBitMap = screen.RastPort.BitMap;
    struct copy cc = copy_of(ctx, m68k_window_shadow(ctx, c.w)), co = copy_of(ctx, m68k_window_shadow(ctx, other.w));
    ULONG want = M68KEmu_HeapAlloc(ctx, M68K_SIZEOF_LAYER_SHADOW, MEMF_CLEAR);
    check(lock_free(ctx, cc.ml), "the layer copy of a child has a free lock");
    memcpy(ctx->mem + want + M68K_LAYER_LOCK, ctx->mem + cc.ml + M68K_LAYER_LOCK, LOCK_SIZE);
    m68k_write32(ctx, want + M68K_LAYER_RP, cc.mrp);
    for (int i = 0; i < 4; i++)
        m68k_write16(ctx, want + M68K_LAYER_BOUNDS + 2 * i, (UWORD)(i < 2 ? 10 + i : 15 + i));
    check(!memcmp(ctx->mem + cc.ml, ctx->mem + want, M68K_SIZEOF_LAYER_SHADOW),
          "the layer copy of a child has its bounds, port and lock, and nothing else");
    layer_at(c.l, 30, 31);
    c.l->Flags = 0x91;
    c.l->Scroll_X = c.l->Scroll_Y = 5;
    struct ClipRect one = { .bounds = { 21, 2, 24, 5 } };
    const struct IntuiMessage size = { IDCMP_NEWSIZE, c.w }, change = { IDCMP_CHANGEWINDOW, c.w },
                              refresh = { IDCMP_REFRESHWINDOW, c.w };
    c.l->ClipRect = damage = &one;
    struct FakeCPU cpu = { .a = { 0, cc.ml }, .d = { 4, 5 } }, both = { .a = { cc.ml, co.ml } },
                   at = { .a = { ms + M68K_SCR_LAYERINFO } }, win = { .a = { cc.mw }, .d = { 4, 5 } };
    hit = c.l;
    for (int i = 0; i < 16; i++)
    {
        switch (i)
        {
        case 0: thunk_layers_MoveLayer_m(ctx, &cpu); break;
        case 1: thunk_layers_MoveLayerInFrontOf_m(ctx, &both); break;
        case 2: thunk_layers_WhichLayer_m(ctx, &at); break;
        case 3: m68k_layer_refresh(ctx, c.l); break;
        case 4: m68k_layer_shadow(ctx, c.l, cc.mw); break;
        case 5: thunk_intuition_MoveWindow_w(ctx, &win); break;
        case 6: thunk_intuition_SizeWindow_w(ctx, &win); break;
        case 7: window_refresh_flags(ctx, cc.mw, c.w, IDCMP_REFRESHWINDOW); break;
        case 8: CALL_BeginRefresh(ctx, &win); break;
        case 9: layer_clips_out(ctx, c.l, &one); break;
        case 10: CALL_EndRefresh(ctx, &win); break;
        case 11: CALL_GT_BeginRefresh(ctx, &win); break;
        case 12: CALL_GT_EndRefresh(ctx, &win); break;
        case 13: imsg_window_out(ctx, cc.mw, &size); break;
        case 14: imsg_window_out(ctx, cc.mw, &change); break;
        case 15: imsg_window_out(ctx, cc.mw, &refresh); break;
        }
        BOOL same = !memcmp(ctx->mem + cc.ml, ctx->mem + want, M68K_SIZEOF_LAYER_SHADOW);
        if (!same) fprintf(stderr, "writer %d: ", i);
        check(same, "nothing writes the layer copy of a child after the open");
        memcpy(ctx->mem + cc.ml, ctx->mem + want, M68K_SIZEOF_LAYER_SHADOW);    /* each on its own */
    }
    damage = NULL;
    hit = NULL;
    c.l->SuperBitMap = NULL;
    drop_copy(ctx, cc);
    drop_copy(ctx, co);
    heap_next = start;
    native_close(&p);
    native_close(&c);
    native_close(&other);
}

/* A layer is scrolled, then moved. A point of its port is drawn at the bounds
   less the scroll offsets: a copy may not mix values of two moments. */
static void check_scrolled(struct M68KEmuContext *ctx)
{
    for (int child = 0; child < 2; child++)
    {
        struct native p = { 0 }, c = { 0 };
        ULONG start = heap_next;
        native_open(&p);
        native_open(&c);
        if (child) c.w->parent = p.w;
        c.l->bounds.MinX = 10;
        struct copy cc = copy_of(ctx, m68k_window_shadow(ctx, c.w));
        struct FakeCPU cpu = { .a = { 0, cc.ml }, .d = { 5, 0 } };
        c.l->Scroll_X = 5;
        thunk_layers_MoveLayer_m(ctx, &cpu);
        UWORD left = m68k_read16(ctx, cc.ml + M68K_LAYER_BOUNDS), scroll = m68k_read16(ctx, cc.ml + M68K_LAYER_SCROLL_X);
        check(left - scroll == 10 && scroll == (child ? 0 : 5), "the bounds and the scroll offset are of one moment");
        drop_copy(ctx, cc);
        heap_next = start;
        native_close(&p);
        native_close(&c);
    }
}

/* A pair can stay when the bridge does not see its window close. If it named
   the window, a program could go on from there to the copy of the screen,
   which is freed with the screen. So the pair gives no link out: not when it
   is made, not after any call that writes it, and not after the closes. */
static void check_no_links(struct M68KEmuContext *ctx, BOOL child, ULONG event)
{
    struct native p = { 0 }, a = { 0 }, o = { 0 };
    struct Screen *old = calloc(1, sizeof(*old));
    ULONG start = heap_next;
    UWORD count = ctx->num_shadows;
    if (!old) abort();
    native_open(&p);
    native_open(&a);
    native_open(&o);
    if (child) a.w->parent = p.w;
    old->RastPort.BitMap = a.rp->BitMap;
    a.w->WScreen = old;
    a.l->LayerInfo = &old->LayerInfo;
    a.l->SuperBitMap = a.rp->BitMap;
    a.l->front = o.l;
    ULONG bm = M68KEmu_HeapAlloc(ctx, 40, MEMF_CLEAR);
    shadow_register(ctx, bm, a.rp->BitMap, shadow_find_layout("BitMap")->shadow_type);
    ULONG ms = shadow_create_by_name(ctx, "Screen", old);
    struct copy ca = copy_of(ctx, attr_out(ctx, 1, WINDOW_Window, (IPTR)a.w)), co = copy_of(ctx, m68k_window_shadow(ctx, o.w));
    check(ms && co.ml && links_zero(ctx, ca.ml), "a new pair gives no link out");
    struct ClipRect one = { .bounds = { 1, 2, 3, 4 } };
    a.l->ClipRect = damage = &one;
    const struct IntuiMessage size = { IDCMP_NEWSIZE, a.w }, change = { IDCMP_CHANGEWINDOW, a.w },
                              refresh = { IDCMP_REFRESHWINDOW, a.w };
    struct Layer *l = a.l;
    ULONG ml = ca.ml;
    for (int i = 0; i < 16; i++)
    {
        {
            struct FakeCPU cpu = { .a = { 0, ml }, .d = { 4, 5 } }, both = { .a = { ml, co.ml } },
                           at = { .a = { ms + M68K_SCR_LAYERINFO } };
            struct FakeCPU win = { .a = { ca.mw }, .d = { 4, 5 } };
            switch (i)
            {
            case 0: m68k_layer_refresh(ctx, l); break;
            case 1: m68k_layer_shadow(ctx, l, ca.mw); break;
            case 2: thunk_intuition_MoveWindow_w(ctx, &win); break;
            case 3: thunk_intuition_SizeWindow_w(ctx, &win); break;
            case 4: thunk_layers_MoveLayer_m(ctx, &cpu); break;
            case 5: thunk_layers_MoveLayerInFrontOf_m(ctx, &both); break;
            case 6: hit = l; thunk_layers_WhichLayer_m(ctx, &at); break;
            case 7: window_refresh_flags(ctx, ca.mw, a.w, IDCMP_REFRESHWINDOW); break;
            case 8: CALL_BeginRefresh(ctx, &win); break;
            case 9: layer_clips_out(ctx, l, &one); break;
            case 10: CALL_EndRefresh(ctx, &win); break;
            case 11: CALL_GT_BeginRefresh(ctx, &win); break;
            case 12: CALL_GT_EndRefresh(ctx, &win); break;
            case 13: imsg_window_out(ctx, ca.mw, &size); break;
            case 14: imsg_window_out(ctx, ca.mw, &change); break;
            case 15: imsg_window_out(ctx, ca.mw, &refresh); break;
            }
        }
        BOOL zero = links_zero(ctx, ml);
        if (!zero) fprintf(stderr, "writer %d: ", i);
        check(zero, "no call that writes a pair gives it a link out");
    }
    hit = NULL;
    a.l->ClipRect = damage = NULL;
    if (event) class_method(ctx, &a, event, FALSE);
    check(shadow_lookup(ctx, ca.mw) == (event ? NULL : a.w) && pair_works(ctx, ca, &a),
          "a window closed by its class or unseen leaves the pair");
    screen_forget(ctx, old);
    check(!shadow_lookup(ctx, ms) && links_zero(ctx, ca.ml),
          "with the window and its screen closed the pair leads to neither");
    shadow_remove(ctx, bm);
    drop_copy(ctx, ca);
    drop_copy(ctx, co);
    check(ctx->num_shadows == count, "no record of either is left");
    heap_next = start;
    native_close(&p);
    native_close(&a);
    native_close(&o);
    free(old);
}

/* The lock of a pair is set up once. The program's tasks exclude each other
   with it, and nothing that refreshes the copy may let go of it. */
static void check_layer_lock(struct M68KEmuContext *ctx, ULONG ms)
{
    struct native a = { 0 };
    ULONG start = heap_next;
    native_open(&a);
    struct copy c = copy_of(ctx, m68k_window_shadow(ctx, a.w));
    ULONG lock = c.ml + M68K_LAYER_LOCK;
    struct ClipRect one = { .bounds = { 1, 2, 3, 4 } };
    struct FakeCPU at = { .a = { ms + M68K_SCR_LAYERINFO } }, win = { .a = { c.mw }, .d = { 4, 5 } };
    lock_waits = 0;
    check(lock_free(ctx, c.ml), "a new layer copy has a free lock");
    check(m68k_sem_obtain(ctx, lock, FALSE, FALSE) && !lock_waits &&
          m68k_read32(ctx, lock + SS_OWNER) == first_task.process, "the program obtains the lock without a wait");
    check(m68k_sem_obtain(ctx, lock, FALSE, FALSE) && m68k_read16(ctx, lock + SS_NESTCOUNT) == 2,
          "its owner obtains it again");
    running = &second_task;
    check(!m68k_sem_obtain(ctx, lock, FALSE, TRUE) && !m68k_sem_obtain(ctx, lock, TRUE, TRUE),
          "another task of the program does not get a held lock");

    UBYTE held[LOCK_SIZE];
    memcpy(held, ctx->mem + lock, sizeof(held));
    hit = a.l;
    a.l->ClipRect = damage = &one;
    for (int i = 0; i < 6; i++)
    {
        ULONG got = c.ml;
        switch (i)
        {
        case 0: m68k_layer_refresh(ctx, a.l); break;
        case 1: got = m68k_layer_shadow(ctx, a.l, c.mw); break;
        case 2: got = thunk_layers_WhichLayer_m(ctx, &at); break;
        case 3: thunk_intuition_MoveWindow_w(ctx, &win); break;
        case 4: CALL_BeginRefresh(ctx, &win); break;
        case 5: CALL_EndRefresh(ctx, &win); break;
        }
        check(got == c.ml && !memcmp(held, ctx->mem + lock, sizeof(held)), "a refresh of the copy leaves a held lock alone");
    }
    a.l->ClipRect = damage = NULL;

    running = &first_task;
    m68k_sem_release(ctx, lock);
    check(m68k_read32(ctx, lock + SS_OWNER) == first_task.process, "the lock stays held until its last release");
    m68k_sem_release(ctx, lock);
    check(lock_free(ctx, c.ml), "the last release frees the lock");

    ULONG found = thunk_layers_WhichLayer_m(ctx, &at) + M68K_LAYER_LOCK;
    check(m68k_sem_obtain(ctx, found, TRUE, FALSE) && !lock_waits, "a shared lock on what WhichLayer() returns needs no wait");
    running = &second_task;
    check(m68k_sem_obtain(ctx, lock, TRUE, TRUE) && !m68k_sem_obtain(ctx, lock, FALSE, TRUE),
          "a second task shares it and cannot take it alone");
    m68k_sem_release(ctx, lock);
    running = &first_task;
    m68k_sem_release(ctx, found);
    check(lock_free(ctx, c.ml), "both shared releases free the lock");

    /* A window that closes while the program holds the lock. */
    check(m68k_sem_obtain(ctx, lock, FALSE, TRUE), "an attempt takes the free lock");
    hit = NULL;
    drop_copy(ctx, c);
    heap_next = start;
    struct copy again = copy_of(ctx, m68k_window_shadow(ctx, a.w));
    check(again.ml == c.ml && lock_free(ctx, again.ml), "a new copy at the same address starts with a free lock");
    drop_copy(ctx, again);
    heap_next = start;
    native_close(&a);
}

static void check_window_hits(struct M68KEmuContext *ctx, ULONG ms)
{
    struct RastPort rp = { .BitMap = screen.RastPort.BitMap };
    struct Window win = { .WScreen = &screen, .RPort = &rp };
    struct Layer layer = { .Window = &win, .LayerInfo = &screen.LayerInfo, .rp = &rp };
    struct RastPort edge = { .BitMap = rp.BitMap };
    struct Layer border = { .Window = &win, .LayerInfo = &screen.LayerInfo, .rp = &edge };
    struct FakeCPU cpu = { .a = { ms + M68K_SCR_LAYERINFO } };
    win.WLayer = rp.Layer = hit = &layer;
    win.BorderRPort = &edge;
    win.Flags = WFLG_GIMMEZEROZERO;
    edge.Layer = &border;
    UWORD count = ctx->num_shadows;
    check(!thunk_layers_WhichLayer_m(ctx, &cpu) && ctx->num_shadows == count,
          "a hit in an untracked window creates no pair");
    ULONG mw = setup_window_shadow(ctx, &win);
    ULONG ml = m68k_read32(ctx, mw + M68K_WIN_WLAYER);
    ULONG mrp = m68k_read32(ctx, mw + M68K_WIN_RPORT);
    check(ml && mrp && thunk_layers_WhichLayer_m(ctx, &cpu) == ml &&
          links_zero(ctx, ml) &&
          m68k_read32(ctx, ml + M68K_LAYER_RP) == mrp && resolve_rp(ctx, mrp) == &rp,
          "WhichLayer reuses the window's layer and RastPort");
    /* A program tells whether the pointer is over its window by comparing a
       hit with Window.WLayer. The border and a requester must differ from it.
       They give no port, so there is none to draw through or to copy. */
    struct RastPort sheet = { .BitMap = rp.BitMap };
    struct Layer request = { .Window = &win, .LayerInfo = &screen.LayerInfo, .rp = &sheet };
    struct Layer *const others[] = { &border, &request };
    ULONG plain[2];
    sheet.Layer = &request;
    win.BorderRPort = NULL;     /* the window is not read: it could be closed */
    for (int i = 0; i < 2; i++)
    {
        hit = others[i];
        plain[i] = thunk_layers_WhichLayer_m(ctx, &cpu);
        check(plain[i] && plain[i] != m68k_read32(ctx, mw + M68K_WIN_WLAYER) &&
              thunk_layers_WhichLayer_m(ctx, &cpu) == plain[i] && shadow_lookup(ctx, plain[i]) == hit &&
              links_zero(ctx, plain[i]) && !m68k_read32(ctx, plain[i] + M68K_LAYER_RP) &&
              !m68k_layer_pair(ctx, hit) && !m68k_read32(ctx, mw + WIN_BORDERRPORT),
              "a border or a requester gives a plain copy that has no port");
        hit = &layer;
        check(thunk_layers_WhichLayer_m(ctx, &cpu) == m68k_read32(ctx, mw + M68K_WIN_WLAYER),
              "a hit on the window still gives the address in Window.WLayer");
    }
    UWORD mapped = ctx->num_shadows;
    struct Layer loose = { .LayerInfo = &screen.LayerInfo, .rp = &rp };
    hit = &loose;
    check(!thunk_layers_WhichLayer_m(ctx, &cpu) && ctx->num_shadows == mapped,
          "a hit without a window or a known owner creates no copy to go stale");
    m68k_layer_release(ctx, mw);
    shadow_destroy(ctx, shadow_find_layout("Window"), mw);
    shadow_remove(ctx, plain[0]);
    shadow_remove(ctx, plain[1]);
    check(ctx->num_shadows == count, "window destruction releases the pair");

    /* A layer of the program that names a window closed behind the bridge. */
    struct native gone = { 0 };
    native_open(&gone);
    struct copy old = copy_of(ctx, setup_window_shadow(ctx, gone.w));
    loose.Window = gone.w;
    native_close(&gone);
    ULONG named = thunk_layers_WhichLayer_m(ctx, &cpu);
    check(old.mw && named && named != old.ml && !m68k_read32(ctx, named + M68K_LAYER_RP),
          "a hit on a layer that names a closed window does not read that window");
    shadow_remove(ctx, named);
    drop_copy(ctx, old);
    hit = NULL;
}

static void show_title(struct M68KEmuContext *ctx, ULONG ms, ULONG show)
{
    struct FakeCPU cpu = { .a = { ms }, .d = { show } };
    thunk_intuition_ShowTitle_m(ctx, &cpu);
}

/* The Layer_Info in the Screen that OpenScreen() gives the program. It is
   set up once, in a block that held other bytes. */
static void check_screen_lock(struct M68KEmuContext *ctx, ULONG ms)
{
    ULONG li = ms + M68K_SCR_LAYERINFO, lock = ms + M68K_SCR_LAYERINFO_LOCK;
    struct native a = { 0 };
    ULONG start = heap_next, set = 0;
    UWORD flags = m68k_read16(ctx, ms + M68K_SCR_FLAGS);
    check(M68K_SCR_LAYERINFO_SIZE == shadow_find_layout("Layer_Info")->m68k_size, "all of the Layer_Info is covered");
    for (ULONG i = 0; i < M68K_SCR_LAYERINFO_SIZE; i++)
        if ((li + i < lock || li + i >= lock + LOCK_SIZE) && ctx->mem[li + i]) set++;
    check(!set, "the fields of the screen's Layer_Info read zero");
    check(sem_free(ctx, lock), "its lock is free");
    check(shadow_lookup(ctx, li) == &screen.LayerInfo && !shadow_lookup(ctx, lock),
          "a library call on its address reaches the native one");

    lock_waits = 0;
    check(m68k_sem_obtain(ctx, lock, FALSE, FALSE) && !lock_waits &&
          m68k_read32(ctx, lock + SS_OWNER) == first_task.process, "the program obtains that lock without a wait");
    running = &second_task;
    check(!m68k_sem_obtain(ctx, lock, TRUE, TRUE), "another task does not get it while it is held");
    running = &first_task;
    UBYTE held[M68K_SCR_LAYERINFO_SIZE];
    memcpy(held, ctx->mem + li, sizeof(held));
    native_open(&a);
    struct copy c = copy_of(ctx, m68k_window_shadow(ctx, a.w));
    struct FakeCPU at = { .a = { li } }, win = { .a = { c.mw }, .d = { 4, 5 } };
    for (int i = 0; i < 10; i++)
    {
        struct FakeCPU scr = { .a = { ms, ms } }, data = { .a = { 0x1600, ms }, .d = { M68K_SIZEOF_SCREEN, CUSTOMSCREEN } };
        switch (i)
        {
        case 0: m68k_screen_bar(ctx, &screen); break;
        case 1: shadow_create_by_name(ctx, "Screen", &screen); break;
        case 2: hit = a.l; thunk_layers_WhichLayer_m(ctx, &at); hit = NULL; break;
        case 3: thunk_intuition_MoveWindow_w(ctx, &win); break;
        case 4: thunk_intuition_SizeWindow_w(ctx, &win); break;
        case 5: thunk_intuition_GetScreenData_m(ctx, &data); break;
        case 6:
            public_screen = &screen;
            thunk_intuition_LockPubScreen_m(ctx, &scr);
            break;
        case 7:
            scr.a[0] = 0;
            thunk_intuition_UnlockPubScreen_m(ctx, &scr);
            public_screen = NULL;
            break;
        case 8: allow_close = FALSE; thunk_intuition_CloseScreen(ctx, &scr); break;
        case 9: show_title(ctx, ms, !(flags & SHOWTITLE)); break;
        }
        if (memcmp(held, ctx->mem + li, sizeof(held))) fprintf(stderr, "path %d: ", i);
        check(!memcmp(held, ctx->mem + li, sizeof(held)), "no call that touches the screen writes its Layer_Info");
    }
    m68k_write16(ctx, ms + M68K_SCR_FLAGS, flags);
    m68k_sem_release(ctx, lock);
    check(sem_free(ctx, lock), "the release frees the lock");
    drop_copy(ctx, c);
    native_close(&a);
    /* The generated copy that cases 1, 5 and 6 made goes as well. */
    ULONG alias = native_to_m68k(ctx, &screen, shadow_find_layout("Screen")->shadow_type);
    check(alias && alias != ms, "the calls used another copy of the screen");
    shadow_destroy(ctx, shadow_find_layout("Screen"), alias);
    /* The bar's pair can be a new one: it stays in the heap. */
    heap_next = start;
    m68k_screen_bar(ctx, &screen);
}

/* SHOWTITLE in the copy from OpenScreen(). The native flag lags behind. */
static void check_show_title(struct M68KEmuContext *ctx, ULONG ms)
{
    enum { OTHER = CUSTOMSCREEN | CUSTOMBITMAP };
    ULONG at = ms + M68K_SCR_FLAGS;
    UWORD saved = m68k_read16(ctx, at), native = screen.Flags;
    m68k_write16(ctx, at, OTHER);
    title_calls = 0;
    show_title(ctx, ms, TRUE);
    check(title_calls == 1 && title_shown == TRUE && m68k_read16(ctx, at) == (OTHER | SHOWTITLE),
          "ShowTitle(TRUE) sets SHOWTITLE in the program's Screen and no other flag");
    show_title(ctx, ms, 0x10000);
    check(title_calls == 2 && !title_shown && m68k_read16(ctx, at) == OTHER,
          "ShowTitle() takes a BOOL: only the low word of D0 counts");
    show_title(ctx, ms, 0x10);
    check(m68k_read16(ctx, at) == (OTHER | SHOWTITLE), "any BOOL that is not zero shows the title");

    /* A lock returns the generated copy with the native flag. */
    screen.Flags = SHOWTITLE;
    ULONG alias = shadow_create_by_name(ctx, "Screen", &screen);
    show_title(ctx, ms, FALSE);
    check(alias && alias != ms && shadow_create_by_name(ctx, "Screen", &screen) == alias &&
          m68k_read16(ctx, at) == OTHER, "a native flag that is still old does not come back");
    show_title(ctx, alias, TRUE);
    check(m68k_read16(ctx, at) == (OTHER | SHOWTITLE), "a call with the generated copy reaches the program's own");

    struct Layer *bar = screen.BarLayer;
    screen.BarLayer = NULL;
    show_title(ctx, ms, FALSE);
    check(title_calls == 6 && m68k_read16(ctx, at) == (OTHER | SHOWTITLE), "without a title bar the call changes nothing");
    screen.BarLayer = bar;
    screen.Flags = native;
    m68k_write16(ctx, at, saved);
}

/* A library call of the running task, as handleLineA() starts one. The
   dispatcher itself is under test in test_engine.cpp. */
static void any_call(struct M68KEmuContext *ctx)
{
    m68k_layer_answer_call(ctx, m68k_ts(ctx));
}
static void call_show_title(struct M68KEmuContext *ctx, ULONG ms, ULONG show)
{
    any_call(ctx);
    show_title(ctx, ms, show);
}
static void window_to_back(struct M68KEmuContext *ctx, ULONG mw)
{
    struct FakeCPU cpu = { .a = { mw } };
    any_call(ctx);
    thunk_intuition_WindowToBack_m(ctx, &cpu);
}
static void window_to_front(struct M68KEmuContext *ctx, ULONG mw)
{
    struct FakeCPU cpu = { .a = { mw } };
    any_call(ctx);
    thunk_intuition_WindowToFront_m(ctx, &cpu);
}
static ULONG front_of(struct M68KEmuContext *ctx, ULONG ml)
{
    return m68k_read32(ctx, ml + M68K_LAYER_FRONT);
}
/* A window that the program opened on the screen of native_open(). */
static struct copy program_opens(struct M68KEmuContext *ctx, struct native *n, ULONG flags)
{
    native_open(n);
    n->w->Flags = flags;
    struct copy c = copy_of(ctx, m68k_window_shadow(ctx, n->w));
    for (UWORD i = 0; i < ctx->num_shadows; i++)
        if (ctx->shadow_map[i].m68k_addr == c.mw)
            ctx->shadow_map[i].program_window = TRUE;
    return c;
}
static UWORD record_of(const struct M68KEmuContext *ctx, ULONG addr)
{
    for (UWORD i = 0; i < ctx->num_shadows; i++)
        if (ctx->shadow_map[i].m68k_addr == addr)
            return i;
    abort();
}

/* A depth call on a backdrop window answers with the bar or with zero, and
   the answer ends with the next library call of the task. */
static void check_depth_answer(struct M68KEmuContext *ctx, ULONG ms)
{
    struct native a = { 0 }, b = { 0 };
    ULONG start = heap_next, bar = m68k_read32(ctx, ms + M68K_SCR_BARLAYER);
    UWORD flags = m68k_read16(ctx, ms + M68K_SCR_FLAGS);
    struct copy c = program_opens(ctx, &a, WFLG_BACKDROP), d = program_opens(ctx, &b, WFLG_BACKDROP);
    show_title(ctx, ms, TRUE);
    check(bar && links_zero(ctx, c.ml), "opening the window and ShowTitle() give no answer");
    to_back = to_front = 0;
    window_to_back(ctx, c.mw);
    check(to_back == 1 && depth_window == a.w && front_of(ctx, c.ml) == bar, "WindowToBack() answers with the title bar");
    m68k_write32(ctx, c.ml + M68K_LAYER_FRONT, 0);
    check(links_zero(ctx, c.ml), "the answer is in front alone");
    m68k_write32(ctx, c.ml + M68K_LAYER_FRONT, bar);
    any_call(ctx);
    check(!front_of(ctx, c.ml), "the next library call ends the answer");
    window_to_front(ctx, c.mw);
    check(to_front == 1 && depth_window == a.w && front_of(ctx, c.ml) == bar, "WindowToFront() answers with the title bar");
    window_to_back(ctx, d.mw);
    check(!front_of(ctx, c.ml) && front_of(ctx, d.ml) == bar, "a depth call on a second window ends the first answer");
    any_call(ctx);
    check(!front_of(ctx, d.ml), "and its own ends with the call after it");

    call_show_title(ctx, ms, FALSE);
    window_to_back(ctx, c.mw);
    check(links_zero(ctx, c.ml), "with the title hidden WindowToBack() answers with zero");
    window_to_front(ctx, c.mw);
    check(links_zero(ctx, c.ml), "with the title hidden WindowToFront() answers with zero");
    call_show_title(ctx, ms, TRUE);
    /* The bridge knows what the window is. The program edits its copy. */
    m68k_write32(ctx, c.mw + M68K_WIN_FLAGS, 0);
    window_to_back(ctx, c.mw);
    check(front_of(ctx, c.ml) == bar, "WFLG_BACKDROP cleared in the copy changes nothing");
    any_call(ctx);
    drop_copy(ctx, c);
    drop_copy(ctx, d);
    native_close(&a);
    native_close(&b);
    heap_next = start;
    m68k_write16(ctx, ms + M68K_SCR_FLAGS, flags);
}

/* Every other window, and a screen without a pair for its bar. */
static void check_depth_none(struct M68KEmuContext *ctx, ULONG ms)
{
    static const char *const what[] = {
        "a window that is no backdrop window", "WFLG_BACKDROP that the program wrote",
        "a window of a class", "a child window", "a window whose native one is gone",
        "a screen that the program did not open", "a task without a state", "a bar without a pair",
    };
    struct native a = { 0 };
    ULONG start = heap_next;
    UWORD flags = m68k_read16(ctx, ms + M68K_SCR_FLAGS);
    show_title(ctx, ms, TRUE);
    for (unsigned i = 0; i < sizeof(what) / sizeof(what[0]); i++)
    {
        struct copy c = program_opens(ctx, &a, i < 2 ? 0 : WFLG_BACKDROP);
        UWORD win = record_of(ctx, c.mw), scr = record_of(ctx, ms);
        ULONG heap = heap_next;
        switch (i)
        {
        case 1: m68k_write32(ctx, c.mw + M68K_WIN_FLAGS, WFLG_BACKDROP); break;
        case 2: ctx->shadow_map[win].program_window = FALSE; break;
        case 3: ctx->shadow_map[win].child_window = TRUE; break;
        case 4: ctx->shadow_map[win].saved_addr_only = TRUE; break;
        case 5: ctx->shadow_map[scr].type = shadow_find_layout("Screen")->shadow_type; break;
        case 6: running = &bare_task; break;
        case 7:
            m68k_layer_release(ctx, ms);
            heap_next = HEAP_END;
            m68k_screen_bar(ctx, &screen);
            check(!m68k_read32(ctx, ms + M68K_SCR_BARLAYER), "no memory for the pair of the bar");
            heap_next = heap;
            break;
        }
        window_to_back(ctx, c.mw);
        BOOL zero = !front_of(ctx, c.ml) && !m68k_ts(ctx)->layer_answer;
        window_to_front(ctx, c.mw);
        zero = zero && !front_of(ctx, c.ml) && !m68k_ts(ctx)->layer_answer;
        if (!zero) fprintf(stderr, "%s: ", what[i]);
        check(zero, "no other depth call gives an answer");
        running = &first_task;
        any_call(ctx);
        ctx->shadow_map[scr].type = M68K_SHADOW_SCREEN;
        ctx->shadow_map[win].saved_addr_only = ctx->shadow_map[win].child_window = FALSE;
        drop_copy(ctx, c);
        native_close(&a);
        heap_next = start;
    }
    m68k_screen_bar(ctx, &screen);      /* its pair stays from here on */
    check(m68k_read32(ctx, ms + M68K_SCR_BARLAYER), "the bar has a pair again");
    m68k_write16(ctx, ms + M68K_SCR_FLAGS, flags);
}

/* The program's tasks run in turn, between any two of its instructions. */
static void check_depth_tasks(struct M68KEmuContext *ctx, ULONG ms)
{
    static struct Task *const others[] = { &second_task, &late_task };
    struct native a = { 0 }, b = { 0 };
    ULONG start = heap_next, bar = m68k_read32(ctx, ms + M68K_SCR_BARLAYER);
    UWORD flags = m68k_read16(ctx, ms + M68K_SCR_FLAGS);
    struct copy c = program_opens(ctx, &a, WFLG_BACKDROP), d = program_opens(ctx, &b, WFLG_BACKDROP);
    show_title(ctx, ms, TRUE);
    for (int i = 0; i < 2; i++)
    {
        window_to_back(ctx, c.mw);
        running = others[i];
        any_call(ctx);
        check(front_of(ctx, c.ml) == bar, "a call of another task leaves the answer");
        window_to_back(ctx, d.mw);
        running = &first_task;
        any_call(ctx);
        check(!front_of(ctx, c.ml) && front_of(ctx, d.ml) == bar, "each task ends its own answer");

        /* Both ask about one window. The later answer counts. */
        window_to_back(ctx, d.mw);
        running = others[i];
        any_call(ctx);
        check(front_of(ctx, d.ml) == bar, "a task whose answer was replaced does not end the new one");
        running = &first_task;
        any_call(ctx);
        check(!front_of(ctx, d.ml), "the task that asked last does");

        /* The other task hides the title while the first has not gone on. */
        window_to_back(ctx, c.mw);
        running = others[i];
        call_show_title(ctx, ms, FALSE);
        check(front_of(ctx, c.ml) == bar, "ShowTitle() of another task leaves the answer");
        window_to_front(ctx, c.mw);
        check(!front_of(ctx, c.ml), "an answer of zero replaces that of another task");
        call_show_title(ctx, ms, TRUE);
        window_to_back(ctx, c.mw);
        running = &first_task;
        any_call(ctx);
        check(front_of(ctx, c.ml) == bar, "and the first task has none to end");
        running = others[i];
        any_call(ctx);
        running = &first_task;
    }

    /* An interrupt borrows the task before it has read the answer. */
    window_to_back(ctx, c.mw);
    ctx->chipset = running;
    any_call(ctx);
    check(front_of(ctx, c.ml) == bar, "a call from an interrupt server leaves the answer");
    ctx->chipset = NULL;
    m68k_ts(ctx)->cause_depth = 1;
    any_call(ctx);
    check(front_of(ctx, c.ml) == bar, "a call from a software interrupt leaves the answer");
    window_to_back(ctx, d.mw);
    check(!front_of(ctx, c.ml) && front_of(ctx, d.ml) == bar, "a depth call from an interrupt replaces the task's answer");
    call_show_title(ctx, ms, FALSE);
    window_to_front(ctx, c.mw);
    check(!front_of(ctx, c.ml) && !front_of(ctx, d.ml), "also with an answer of zero");
    show_title(ctx, ms, TRUE);
    window_to_back(ctx, d.mw);
    m68k_ts(ctx)->cause_depth = 0;
    any_call(ctx);
    check(!front_of(ctx, c.ml) && !front_of(ctx, d.ml), "the task's own call ends it");
    drop_copy(ctx, c);
    drop_copy(ctx, d);
    native_close(&a);
    native_close(&b);
    heap_next = start;
    m68k_write16(ctx, ms + M68K_SCR_FLAGS, flags);
}

/* A pair goes while a task remembers it, or while a front leads to it. */
static void check_depth_released(struct M68KEmuContext *ctx, ULONG ms)
{
    static struct Task *const tasks[] = { &first_task, &late_task };
    struct native a = { 0 };
    ULONG start = heap_next;
    UWORD flags = m68k_read16(ctx, ms + M68K_SCR_FLAGS);
    show_title(ctx, ms, TRUE);
    for (int i = 0; i < 2; i++)
    {
        struct copy c = program_opens(ctx, &a, WFLG_BACKDROP);
        running = tasks[i];
        window_to_back(ctx, c.mw);
        drop_copy(ctx, c);
        m68k_write32(ctx, c.ml, 0x12345678);    /* the block has a new use */
        any_call(ctx);
        check(m68k_read32(ctx, c.ml) == 0x12345678, "a call after the pair is gone writes nothing there");
        running = &first_task;
        native_close(&a);
        heap_next = start;
    }
    for (int retired = 0; retired < 2; retired++)
    {
        struct copy c = program_opens(ctx, &a, WFLG_BACKDROP);
        ULONG bar = m68k_read32(ctx, ms + M68K_SCR_BARLAYER);
        window_to_back(ctx, c.mw);
        check(bar && front_of(ctx, c.ml) == bar, "the answer leads to the bar");
        ctx->shadow_map[record_of(ctx, c.ml)].saved_addr_only = retired;
        m68k_layer_release(ctx, ms);
        check(!shadow_lookup(ctx, bar) && !front_of(ctx, c.ml),
              retired ? "a pair kept after its window closed does not lead to a bar that is gone"
                      : "no front leads to a bar that is gone");
        any_call(ctx);
        ctx->shadow_map[record_of(ctx, c.ml)].saved_addr_only = FALSE;
        drop_copy(ctx, c);
        native_close(&a);
        heap_next = start;
        m68k_screen_bar(ctx, &screen);
        start = heap_next;
    }
    m68k_write16(ctx, ms + M68K_SCR_FLAGS, flags);
}

/* What a paint program does to show and hide the title over its backdrop
   windows A and C, with B in front of them if there is one. Each wait is a
   loop without a call, so a wrong answer would keep it there. */
enum title_end { RETURNS, GOES_ON, SPINS };
enum { STEPS = 100 };
static enum title_end title_function(struct M68KEmuContext *ctx, ULONG ms, ULONG a, ULONG b, ULONG c, BOOL show)
{
    ULONG al = m68k_read32(ctx, a + M68K_WIN_WLAYER), bl = b ? m68k_read32(ctx, b + M68K_WIN_WLAYER) : 0;
    ULONG cl = m68k_read32(ctx, c + M68K_WIN_WLAYER), front = front_of(ctx, cl);
    BOOL known = front == al || (bl && front == bl) || front == m68k_read32(ctx, ms + M68K_SCR_BARLAYER);
    unsigned steps = 0;
    call_show_title(ctx, ms, show);
    if (known == show)
        return RETURNS;
    ULONG old = front_of(ctx, cl);
    if (show)
        window_to_back(ctx, c);
    else
        window_to_front(ctx, c);
    while (front_of(ctx, cl) == old)
        if (++steps == STEPS) return SPINS;
    if (!bl || !show || !(old = front_of(ctx, bl)))
        return GOES_ON;
    do
    {
        window_to_front(ctx, b);
        if (++steps == STEPS) return SPINS;
    } while (front_of(ctx, bl) == old);
    return GOES_ON;
}

static void check_depth_loops(struct M68KEmuContext *ctx, ULONG ms)
{
    /* call: whether another library call lies between this step and the last */
    static const struct { BOOL restart, open_hidden, call, show; enum title_end end; const char *name; } row[] = {
        { TRUE, FALSE, TRUE, TRUE, GOES_ON, "start with the title shown" },
        { FALSE, FALSE, TRUE, FALSE, RETURNS, "hidden" },
        { FALSE, FALSE, TRUE, TRUE, GOES_ON, "shown again" },
        { FALSE, FALSE, TRUE, FALSE, RETURNS, "hidden again" },
        { FALSE, FALSE, FALSE, FALSE, RETURNS, "hidden twice without a call between" },
        { FALSE, FALSE, FALSE, TRUE, GOES_ON, "shown without a call after the hide" },
        { FALSE, FALSE, FALSE, TRUE, RETURNS, "shown twice without a call between" },
        { FALSE, FALSE, TRUE, TRUE, GOES_ON, "shown twice with a call between" },
        { TRUE, TRUE, TRUE, FALSE, RETURNS, "opened hidden, then hidden" },
        { TRUE, TRUE, TRUE, TRUE, GOES_ON, "opened hidden, then shown" },
        /* Known limit: the function goes on as front names the bar, and reads
           it again after ShowTitle(), which ended the answer: zero, then zero. */
        { TRUE, FALSE, TRUE, TRUE, GOES_ON, "shown before the limit" },
        { FALSE, FALSE, FALSE, FALSE, SPINS, "hidden while front still names the bar" },
    };
    struct native a = { 0 }, b = { 0 }, c = { 0 };
    UWORD flags = m68k_read16(ctx, ms + M68K_SCR_FLAGS);
    for (int with_b = 0; with_b < 2; with_b++)
    {
        ULONG start = heap_next;
        struct copy cc = program_opens(ctx, &c, WFLG_BACKDROP), ca = program_opens(ctx, &a, WFLG_BACKDROP);
        struct copy cb = with_b ? program_opens(ctx, &b, 0) : (struct copy){ 0 };
        for (unsigned i = 0; i < sizeof(row) / sizeof(row[0]); i++)
        {
            if (row[i].restart)
            {
                any_call(ctx);
                m68k_write16(ctx, ms + M68K_SCR_FLAGS, row[i].open_hidden ? CUSTOMSCREEN : CUSTOMSCREEN | SHOWTITLE);
            }
            if (row[i].call)
                any_call(ctx);
            enum title_end end = title_function(ctx, ms, ca.mw, cb.mw, cc.mw, row[i].show);
            if (end != row[i].end) fprintf(stderr, "%s%s: ", row[i].name, with_b ? ", with B" : "");
            check(end == row[i].end, "the title function ends as it should");
        }

        /* A wait for the answer to go, with the title hidden in between. */
        unsigned steps = 0;
        m68k_write16(ctx, ms + M68K_SCR_FLAGS, CUSTOMSCREEN | SHOWTITLE);
        window_to_back(ctx, cc.mw);
        call_show_title(ctx, ms, FALSE);
        while (front_of(ctx, cc.ml) && steps < STEPS) steps++;
        check(steps < STEPS, "a loop until front is zero ends after WindowToBack() and ShowTitle(FALSE)");

        /* A wait for a change over a hide. When the old value was read
           decides, and not whether another call came before ShowTitle(). */
        static const struct { BOOL call, early; } wait[] = { { FALSE, TRUE }, { FALSE, FALSE }, { TRUE, FALSE } };
        for (unsigned i = 0; i < sizeof(wait) / sizeof(wait[0]); i++)
        {
            call_show_title(ctx, ms, TRUE);
            window_to_back(ctx, cc.mw);
            ULONG old = front_of(ctx, cc.ml);
            if (wait[i].call)
                any_call(ctx);
            call_show_title(ctx, ms, FALSE);
            if (!wait[i].early)
                old = front_of(ctx, cc.ml);
            window_to_front(ctx, cc.mw);
            for (steps = 0; front_of(ctx, cc.ml) == old && steps < STEPS; ) steps++;
            check((steps < STEPS) == wait[i].early, wait[i].early
                  ? "a wait over a hide ends if front was read before ShowTitle()"
                  : "known limit: it does not end if front was read after ShowTitle()");
        }
        any_call(ctx);
        drop_copy(ctx, cc);
        drop_copy(ctx, ca);
        if (with_b) drop_copy(ctx, cb);
        native_close(&a);
        if (with_b) native_close(&b);
        native_close(&c);
        heap_next = start;
    }
    m68k_write16(ctx, ms + M68K_SCR_FLAGS, flags);
}

static void check_bar_hit(struct M68KEmuContext *ctx, ULONG ms, ULONG expected)
{
    struct FakeCPU cpu = { .a = { ms + M68K_SCR_LAYERINFO, expected } };
    UWORD count = ctx->num_shadows;
    hit = screen.BarLayer;
    check(thunk_layers_WhichLayer_m(ctx, &cpu) == expected && ctx->num_shadows == count,
          "a bar hit returns its live pair or zero without creating a plain copy");
    hit = NULL;
}

static void check_bar_layer(struct M68KEmuContext *ctx, ULONG ms)
{
    ULONG bar = m68k_read32(ctx, ms + M68K_SCR_BARLAYER);
    ULONG mrp = (bar && m68k_in_mem(ctx, bar, M68K_SIZEOF_LAYER_SHADOW))
        ? m68k_read32(ctx, bar + M68K_LAYER_RP) : 0;
    struct FakeCPU cpu = { .a = { 0, mrp }, .d = { 6 } };

    check(mrp && resolve_rp(ctx, mrp) == screen.BarLayer->rp &&
          m68k_read32(ctx, mrp + M68K_RP_BITMAP) == ms + M68K_SCR_BITMAP &&
          m68k_read32(ctx, bar + M68K_LAYER_INFO) == ms + M68K_SCR_LAYERINFO &&
          shadow_lookup(ctx, m68k_read32(ctx, bar + M68K_LAYER_INFO)) == &screen.LayerInfo,
          "BarLayer has a native RastPort, the screen's bitmap and the screen's Layer_Info");
    m68k_write32(ctx, bar + M68K_LAYER_INFO, 0);
    check(links_zero(ctx, bar), "BarLayer has no other link");
    m68k_write32(ctx, bar + M68K_LAYER_INFO, ms + M68K_SCR_LAYERINFO);
    check(lock_free(ctx, bar), "BarLayer has a free lock");
    if (mrp && shadow_lookup(ctx, mrp))
        thunk_gfx_SetAPen(ctx, &cpu);
    check(screen.BarLayer->rp->FgPen == 6, "SetAPen reaches the title bar");
    unsigned before = deletions;
    cpu.a[1] = bar;
    check(bar && !thunk_layers_DeleteLayer_m(ctx, &cpu) && deletions == before,
          "DeleteLayer refuses a borrowed bar");
    check_bar_hit(ctx, ms, bar);
    cpu = (struct FakeCPU){ .a = { 0x1600, ms }, .d = { M68K_SIZEOF_SCREEN, CUSTOMSCREEN } };
    check(thunk_intuition_GetScreenData_m(ctx, &cpu), "copy the open screen through GetScreenData");
    ULONG alias = native_to_m68k(ctx, &screen, shadow_find_layout("Screen")->shadow_type);
    check(alias && alias != ms && m68k_read32(ctx, alias + M68K_SCR_BARLAYER) == bar &&
          shadow_lookup(ctx, alias + M68K_SCR_LAYERINFO) == &screen.LayerInfo,
          "the generated screen copy shares the bar and registers its own LayerInfo");
    cpu.a[0] = ms;
    allow_close = FALSE;
    check(!thunk_intuition_CloseScreen(ctx, &cpu) && shadow_lookup(ctx, alias) == &screen &&
          shadow_lookup(ctx, mrp) == screen.BarLayer->rp, "refusal keeps the aliases drawable");
    allow_close = TRUE;
    check(thunk_intuition_CloseScreen(ctx, &cpu) && !shadow_lookup(ctx, ms) &&
          !shadow_lookup(ctx, alias) && !shadow_lookup(ctx, alias + M68K_SCR_LAYERINFO) &&
          !shadow_lookup(ctx, alias + M68K_SCR_VIEWPORT) &&
          !shadow_lookup(ctx, alias + M68K_SCR_RASTPORT), "successful close retires both aliases");
    check(bar && mrp && !shadow_lookup(ctx, bar) && !shadow_lookup(ctx, mrp) &&
          !shadow_lookup(ctx, ms + M68K_SCR_LAYERINFO) &&
          !shadow_lookup(ctx, ms + M68K_SCR_VIEWPORT) &&
          !shadow_lookup(ctx, ms + M68K_SCR_RASTPORT),
          "screen cleanup releases the title bar and embedded mappings");

    ms = shadow_create_by_name(ctx, "Screen", &screen);
    check(ms && !m68k_read32(ctx, ms + M68K_SCR_BARLAYER),
          "a foreign screen snapshot alone has no bar");
    check_bar_hit(ctx, ms, 0);
    public_screen = &screen;
    cpu = (struct FakeCPU){ 0 };
    ULONG saved_heap = heap_next;
    heap_next = HEAP_END;
    check(thunk_intuition_LockPubScreen_m(ctx, &cpu) == ms && visitors == 1 &&
          !m68k_read32(ctx, ms + M68K_SCR_BARLAYER), "a visitor can outlive a failed bar allocation");
    cpu.a[1] = ms;
    thunk_intuition_UnlockPubScreen_m(ctx, &cpu);
    heap_next = saved_heap;

    /* Each lock gets a different pair address from this heap. */
    ctx->mem[WIN_RP + 25] = 12;
    for (unsigned i = 0; i <= M68KEMU_RP_SEEN_MAX; i++)
    {
        check(thunk_intuition_LockPubScreen_m(ctx, &cpu) == ms &&
              m68k_read32(ctx, ms + M68K_SCR_BARLAYER), "short lock has a bar");
        thunk_intuition_UnlockPubScreen_m(ctx, &cpu);
    }
    check(!visitors && !m68k_read32(ctx, ms + M68K_SCR_BARLAYER) &&
          resolve_rp(ctx, WIN_RP)->FgPen == 12, "short locks preserve a pending pen edit");

    struct Window owned = { .WScreen = &screen };
    ULONG held = attr_out(ctx, 1, WINDOW_Window, (IPTR)&owned);
    check(held && m68k_read32(ctx, held + M68K_WIN_WSCREEN) == ms && !m68k_read32(ctx, ms + M68K_SCR_BARLAYER),
          "a window alone does not hold the bar of a foreign screen");
    /* A pair of a window that was once at the screen's address. */
    struct RastPort old_port = { 0 };
    struct Layer old_layer = { .rp = &old_port };
    ULONG old_window = shadow_register(ctx, 0x1700, &screen, M68K_SHADOW_WINDOW);
    ULONG old_pair = m68k_layer_shadow(ctx, &old_layer, old_window);
    check(thunk_intuition_LockPubScreen_m(ctx, &cpu) == ms && visitors == 1, "lock a foreign screen");
    bar = m68k_read32(ctx, ms + M68K_SCR_BARLAYER);
    mrp = m68k_read32(ctx, bar + M68K_LAYER_RP);
    check(bar && mrp && thunk_intuition_LockPubScreen_m(ctx, &cpu) == ms && visitors == 2,
          "nested visitors share the bar");
    check(links_zero(ctx, bar), "the bar of a screen the program did not open has no link");
    check_screen_layer(ctx, ms, "a layer on a locked public screen gets its native BitMap");
    check_bar_hit(ctx, ms, bar);
    cpu.a[1] = ms;
    thunk_intuition_UnlockPubScreen_m(ctx, &cpu);
    check(visitors == 1 && shadow_lookup(ctx, mrp) == screen.BarLayer->rp, "one visitor still holds the bar");
    check(old_pair && shadow_lookup(ctx, old_pair) == &old_layer,
          "the screen's bar leaves a pair of a window once at its address alone");
    shadow_remove(ctx, old_window);
    m68k_layer_release(ctx, old_window);
    struct Layer *saved = screen.BarLayer;
    struct RastPort replacement = { .BitMap = screen.RastPort.BitMap };
    struct Layer new_bar = { .rp = &replacement, .LayerInfo = &screen.LayerInfo };
    replacement.Layer = screen.BarLayer = &new_bar;
    shadow_create_by_name(ctx, "Screen", &screen);
    check(!shadow_lookup(ctx, bar) && !shadow_lookup(ctx, mrp), "replacing a bar retires the old pair");
    ULONG recycled = m68k_read32(ctx, ms + M68K_SCR_BARLAYER);
    ULONG port = m68k_read32(ctx, recycled + M68K_LAYER_RP);
    memcpy(ctx->mem + 0x1600, "workbench", 10);
    cpu.a[0] = 0x1600;
    cpu.a[1] = 0;
    thunk_intuition_UnlockPubScreen_m(ctx, &cpu);
    check(!visitors && !m68k_read32(ctx, ms + M68K_SCR_BARLAYER) && recycled &&
          !shadow_lookup(ctx, recycled) && !shadow_lookup(ctx, port) && shadow_lookup(ctx, held) == &owned,
          "a named unlock by the last visitor drops the bar while a window is still mapped");
    check_bar_hit(ctx, ms, 0);
    m68k_layer_release(ctx, held);
    shadow_destroy(ctx, shadow_find_layout("Window"), held);
    screen.BarLayer = saved;
    cpu = (struct FakeCPU){ 0 };
    check(thunk_intuition_LockPubScreen_m(ctx, &cpu) == ms, "acquire the new bar");
    bar = m68k_read32(ctx, ms + M68K_SCR_BARLAYER);
    mrp = m68k_read32(ctx, bar + M68K_LAYER_RP);
    check(bar && m68k_layer_pair(ctx, screen.BarLayer) == bar, "the title bar answers for its layer, which names no window");
    unsigned lookups = list_lookups;
    public_screens.wb.psn_Screen = NULL;
    check(!thunk_intuition_CloseWorkBench_m(ctx, &cpu) && !wb_closes && !list_locked &&
          shadow_lookup(ctx, mrp) == screen.BarLayer->rp,
          "a missing public node leaves Workbench and the live bar alone");
    struct Screen other = { 0 };
    public_screens.wb.psn_Screen = &other;
    check(!thunk_intuition_CloseWorkBench_m(ctx, &cpu) && !wb_closes && !list_locked &&
          list_lookups == lookups + 2 && shadow_lookup(ctx, ms) == &screen,
          "an inconsistent public screen lookup leaves Workbench alone");
    public_screens.wb.psn_Screen = &screen;
    allow_close = FALSE;
    check(ms && bar && mrp && !thunk_intuition_CloseWorkBench_m(ctx, &cpu) &&
          shadow_lookup(ctx, mrp) == screen.BarLayer->rp, "refused Workbench close keeps the bar");
    cpu.a[1] = ms;
    thunk_intuition_UnlockPubScreen_m(ctx, &cpu);
    check(!visitors && !shadow_lookup(ctx, bar) && !shadow_lookup(ctx, mrp),
          "final explicit unlock releases the pair");
    check_bar_hit(ctx, ms, 0);
    public_screen = NULL;
    ULONG front = shadow_create_by_name(ctx, "Screen", &other);
    m68k_write32(ctx, front, ms);
    ULONG embedded = ms + M68K_SCR_RASTPORT;
    check(resolve_rp(ctx, embedded) == &screen.RastPort, "use the embedded Workbench port");
    UWORD slot = 0;
    while (slot < M68KEMU_RP_SEEN_MAX && ctx->rp_seen[slot].mrp != embedded)
        slot++;
    check(slot < M68KEMU_RP_SEEN_MAX, "the embedded port has drawing history");
    allow_close = TRUE;
    check(thunk_intuition_CloseWorkBench_m(ctx, &cpu) && wb_closes == 2 &&
          !shadow_lookup(ctx, ms) && !shadow_lookup(ctx, ms + M68K_SCR_LAYERINFO) &&
          !shadow_lookup(ctx, bar) && !shadow_lookup(ctx, mrp), "Workbench close retires the bar");
    check(front && !m68k_read32(ctx, front), "Workbench close clears the last NextScreen link");
    check(slot < M68KEMU_RP_SEEN_MAX && !ctx->rp_seen[slot].mrp && !ctx->rp_seen[slot].rp,
          "Workbench close forgets the embedded port");
    cpu.a[1] = ms;
    thunk_intuition_UnlockPubScreen_m(ctx, &cpu); /* A stale address must not reach native code. */
    shadow_destroy(ctx, shadow_find_layout("Screen"), front);
}

/* The twin of the last call has a BitMap of its own with nothing in it. */
static BOOL empty_bitmap(struct M68KEmuContext *ctx, ULONG mrp)
{
    static const struct BitMap none;
    const struct M68KOwnRP *twin = shadow_lookup(ctx, mrp);

    return twin && drawn.BitMap == &twin->bm && !memcmp(&twin->bm, &none, sizeof(none));
}

/* A port whose BitMap field does not lead to a BitMap */
static void check_no_bitmap(struct M68KEmuContext *ctx)
{
    enum { PORT = 0x1400, LAYER = 0x1500, PLANAR = 0x1600, PLANE = 0x1700, NATIVE = 0x1800 };
    static struct BitMap driver_bitmap = { .BytesPerRow = 8, .Rows = 9, .Depth = 24 };
    struct BitMap planar = { .BytesPerRow = 2, .Rows = 4, .Depth = 1, .Planes = { ctx->mem + PLANE } };
    struct BitMap *const behind[] = { screen.RastPort.BitMap, &planar, &driver_bitmap };
    BPTR gone[1] = { BNULL }, *handles = ctx->handles;
    const ULONG count = ctx->num_handles;
    const ULONG unresolved[] = { 0, MEM_SIZE + 0x100, 0xFFFFFFF0, M68KEMU_HANDLE_BASE, M68KEMU_HANDLE_BASE + 4 };
    struct RastPort paint_port = { 0 };
    struct Layer l = { .rp = &paint_port, .LayerInfo = &screen.LayerInfo };
    UBYTE *g = ctx->mem + PORT;

    paint_port.Layer = &l;
    ctx->handles = gone;
    ctx->num_handles = 1;
    memset(g, 0, 100);
    g[24] = 0x0F;
    shadow_register(ctx, LAYER, &l, shadow_find_layout("Layer")->shadow_type);
    shadow_register(ctx, NATIVE, &driver_bitmap, shadow_find_layout("BitMap")->shadow_type);

    for (unsigned i = 0; i < sizeof(unresolved) / sizeof(unresolved[0]); i++)
    {
        m68k_write32(ctx, PORT, 0);
        m68k_write32(ctx, PORT + 4, unresolved[i]);
        draw(ctx, PORT, 1, 1);
        check(empty_bitmap(ctx, PORT) && !drawn.Layer, "no BitMap: a port without a Layer gets an empty BitMap");
        check(empty_bitmap(ctx, PORT) && !m68k_read32(ctx, PORT) && m68k_read32(ctx, PORT + 4) == unresolved[i],
              "no BitMap: the program's Layer and BitMap fields stay");

        m68k_write32(ctx, PORT, LAYER);
        for (unsigned b = 0; b < sizeof(behind) / sizeof(behind[0]); b++)
        {
            paint_port.BitMap = behind[b];
            draw(ctx, PORT, 2, 1);
            check(empty_bitmap(ctx, PORT) && drawn.Layer == &l && drawn.Mask == 0x0F,
                  "no BitMap: the Layer stays and the BitMap of its port is not used");
            check(empty_bitmap(ctx, PORT) && m68k_read32(ctx, PORT) == LAYER &&
                  m68k_read32(ctx, PORT + 4) == unresolved[i],
                  "no BitMap: the program's fields stay with a Layer too");
        }
    }

    put16(ctx->mem + PLANAR, 0, 2);
    put16(ctx->mem + PLANAR, 2, 4);
    ctx->mem[PLANAR + 5] = 1;
    m68k_write32(ctx, PLANAR + 8, PLANE);
    for (unsigned i = 0; i < 2; i++)
    {
        const struct M68KOwnRP *twin = shadow_lookup(ctx, PORT);

        m68k_write32(ctx, PORT, i ? LAYER : 0);
        m68k_write32(ctx, PORT + 4, PLANAR);
        draw(ctx, PORT, 3, 1);
        check(twin && drawn.BitMap == &twin->bm && twin->bm.Rows == 4 && twin->bm.Planes[0] == ctx->mem + PLANE,
              "no BitMap: the port draws into a planar BitMap it names later");
        m68k_write32(ctx, PORT + 4, 0);
        draw(ctx, PORT, 4, 1);
        check(empty_bitmap(ctx, PORT), "no BitMap: nothing is left of the planar BitMap");
        m68k_write32(ctx, PORT + 4, NATIVE);
        draw(ctx, PORT, 5, 1);
        check(drawn.BitMap == &driver_bitmap, "no BitMap: the port draws into a native BitMap it names later");
        m68k_write32(ctx, PORT + 4, 0);
        draw(ctx, PORT, 6, 1);
        check(empty_bitmap(ctx, PORT) && drawn.Layer == (i ? &l : NULL) && driver_bitmap.Rows == 9,
              "no BitMap: nothing is left of the native BitMap, which stays as it was");
    }

    m68k_own_rps_freed(ctx, PORT, PORT + 100);
    shadow_remove(ctx, LAYER);
    shadow_remove(ctx, NATIVE);
    ctx->handles = handles;
    ctx->num_handles = count;
}

/* ── Layers that the program makes ── */

/* LAYERS_NOBACKFILL */
static struct Hook *no_fill(void)
{
    const IPTR one = 1;
    return (struct Hook *)one;
}

typedef IPTR (*Vector)(struct M68KEmuContext *ctx, void *cpu);
struct Call { const char *name; Vector vector; int arg; };

/* Every call that takes a layer, with the address register it is in. */
static const struct Call layer_calls[] = {
    { "UpfrontLayer", layers_48, 1 }, { "BehindLayer", layers_54, 1 },
    { "MoveLayer", layers_60, 1 }, { "SizeLayer", layers_66, 1 },
    { "ScrollLayer", layers_72, 1 }, { "BeginUpdate", layers_78, 0 },
    { "EndUpdate", layers_84, 0 }, { "LockLayer", layers_96, 1 },
    { "UnlockLayer", layers_102, 0 }, { "MoveLayerInFrontOf", layers_168, 0 },
    { "MoveLayerInFrontOf", layers_168, 1 }, { "InstallClipRegion", layers_174, 0 },
    { "MoveSizeLayer", layers_180, 0 }, { "InstallLayerHook", layers_198, 0 },
    { "SortLayerCR", layers_210, 0 },
    { "ChangeLayerShape", layers_222, 0 }, { "ScaleLayer", layers_228, 0 },
    { "ChangeLayerVisibility", layers_246, 0 }, { "IsLayerVisible", layers_258, 0 },
    { "IsLayerHiddenBySibling", layers_264, 0 }, { "LockLayerRom", graphics_432, 5 },
    { "UnlockLayerRom", graphics_438, 5 }, { "SyncSBitMap", graphics_444, 0 },
    { "CopySBitMap", graphics_450, 0 }, { "AttemptLockLayerRom", graphics_654, 5 },
};
/* Every call that takes a list, in A0. */
static const struct Call list_calls[] = {
    { "LockLayers", layers_108, 0 }, { "UnlockLayers", layers_114, 0 },
    { "LockLayerInfo", layers_120, 0 }, { "WhichLayer", layers_132, 0 },
    { "UnlockLayerInfo", layers_138, 0 }, { "FattenLayerInfo", layers_156, 0 },
    { "ThinLayerInfo", layers_162, 0 }, { "InstallLayerInfoHook", layers_204, 0 },
    { "DisposeLayerInfo", layers_150, 0 },
};
static const Vector creators[] = { layers_36, layers_42, layers_186, layers_192, layers_234, layers_240 };
#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

enum { TAGS = 0x1300, NATIVE_BM = 0x1400, SUPER_BM = 0x1500, PLANAR_BM = 0x1600, PLANES = 0x1700,
       RAW_LIST = 0x1800, PORT_COPY = 0x1900, SMALL_BM = 0x1A00 };
static struct BitMap native_bm = { .BytesPerRow = 80, .Rows = 50, .Depth = 1 };
static struct BitMap native_super = { .BytesPerRow = 80, .Rows = 50, .Depth = 1 };

static void put_tag(struct M68KEmuContext *ctx, int n, ULONG tag, ULONG data)
{
    m68k_write32(ctx, TAGS + 8 * n, tag);
    m68k_write32(ctx, TAGS + 8 * n + 4, data);
}

/* One of the six creators. The first two have no hook argument. */
static ULONG create(struct M68KEmuContext *ctx, unsigned which, ULONG info, ULONG bm, ULONG super,
                    ULONG hook, ULONG flags, ULONG parent)
{
    struct FakeCPU cpu = { .a = { info, bm, which < 4 ? super : TAGS, hook }, .d = { 2, 5, 23, 39, flags } };

    put_tag(ctx, 0, LA_BackfillHook, hook);
    put_tag(ctx, 1, LA_SuperBitMap, super);
    put_tag(ctx, 2, LA_ChildOf, parent);
    put_tag(ctx, 3, TAG_DONE, 0);
    return creators[which](ctx, &cpu);
}

/* native_calls is then what this call made */
static IPTR watched(struct M68KEmuContext *ctx, Vector vector, struct FakeCPU *cpu)
{
    native_calls = 0;
    return vector(ctx, cpu);
}

static IPTR call_a0(struct M68KEmuContext *ctx, Vector vector, ULONG a0)
{
    struct FakeCPU cpu = { .a = { a0 } };
    return watched(ctx, vector, &cpu);
}

static IPTR delete_layer(struct M68KEmuContext *ctx, ULONG ml)
{
    struct FakeCPU cpu = { .a = { 0, ml } };
    return layers_90(ctx, &cpu);
}

static ULONG new_list(struct M68KEmuContext *ctx)
{
    own_list.BlankHook = LAYERS_BACKFILL;
    return m68k_native_out(ctx, &own_list);
}

static unsigned records(const struct M68KEmuContext *ctx)
{
    unsigned count = 0;

    for (const struct M68KProgramLayer *l = ctx->program_layers; l; l = l->next)
        count++;
    return count;
}

static unsigned pairs(const struct M68KEmuContext *ctx)
{
    unsigned count = 0;

    for (UWORD i = 0; i < ctx->num_shadows; i++)
        count += ctx->shadow_map[i].type == M68K_SHADOW_LAYER;
    return count;
}

/* The layer copy, its port and what a program reads there. */
static BOOL pair_ok(struct M68KEmuContext *ctx, ULONG ml, ULONG info, ULONG bm, ULONG super)
{
    const struct Layer *l = shadow_lookup(ctx, ml);
    ULONG mrp = m68k_read32(ctx, ml + M68K_LAYER_RP);

    if (!l || !m68k_layer_borrowed(ctx, ml) || m68k_layer_pair(ctx, l) != ml ||
        mrp != ml + M68K_SIZEOF_LAYER_SHADOW || resolve_rp(ctx, mrp) != l->rp)
        return FALSE;
    draw(ctx, mrp, 3, 4);
    return drawn.Layer == l && drawn.BitMap == l->rp->BitMap &&
           m68k_read32(ctx, mrp + M68K_RP_LAYER) == ml && m68k_read32(ctx, mrp + M68K_RP_BITMAP) == bm &&
           !m68k_read32(ctx, ml + LINK_FRONT) && !m68k_read32(ctx, ml + LINK_BACK) &&
           !m68k_read32(ctx, ml + M68K_LAYER_WINDOW) &&
           m68k_read32(ctx, ml + M68K_LAYER_INFO) == info &&
           m68k_read32(ctx, ml + M68K_LAYER_SUPERBITMAP) == super &&
           (WORD)m68k_read16(ctx, ml + M68K_LAYER_BOUNDS) == l->bounds.MinX &&
           (WORD)m68k_read16(ctx, ml + M68K_LAYER_BOUNDS + 6) == l->bounds.MaxY && lock_free(ctx, ml);
}

/* A layer whose Layer_Info is gone: each call on it does nothing. The live
   one is the other layer of a call that takes two. */
static void check_dead(struct M68KEmuContext *ctx, ULONG ml, ULONG live)
{
    const ULONG mrp = m68k_read32(ctx, ml + M68K_LAYER_RP);
    const unsigned gone = deletions;
    ULONG kept = 0;

    check(m68k_layer_borrowed(ctx, ml) && !m68k_to_host_or_shadow(ctx, ml),
          "the address of a layer left behind gives no native layer, not the bytes there");
    check(mrp == ml + M68K_SIZEOF_LAYER_SHADOW, "its copy still names the port");
    for (ULONG i = 0; i < M68K_LAYER_LOCK; i++)
        if (i < M68K_LAYER_RP || i >= M68K_LAYER_RP + 4)
            kept += ctx->mem[ml + i];
    check(!kept && !m68k_read32(ctx, mrp + M68K_RP_LAYER), "the copy and the port keep no other link");
    for (unsigned i = 0; i < COUNT(layer_calls); i++)
    {
        const struct Call *c = &layer_calls[i];
        struct FakeCPU cpu = { .a = { 0 } };

        cpu.a[c->arg] = ml;
        if (c->vector == layers_168)
            cpu.a[1 - c->arg] = live;
        const IPTR result = watched(ctx, c->vector, &cpu);
        if (result || native_calls)
            fprintf(stderr, "%s: ", c->name);
        check(!result && !native_calls, "no native call on a layer left behind");
    }
    check(!delete_layer(ctx, ml) && deletions == gone, "DeleteLayer refuses a layer left behind");
    draw(ctx, mrp, 7, 8);
    check(empty_bitmap(ctx, mrp) && !drawn.Layer, "its port draws nowhere");
    memcpy(ctx->mem + PORT_COPY, ctx->mem + mrp, M68K_SIZEOF_RASTPORT);
    m68k_write32(ctx, PORT_COPY + M68K_RP_LAYER, ml);
    m68k_write32(ctx, PORT_COPY + M68K_RP_BITMAP, NATIVE_BM);
    draw(ctx, PORT_COPY, 7, 8);
    check(drawn.BitMap == &native_bm && !drawn.Layer, "a port that names it draws without a layer");
    m68k_own_rps_freed(ctx, PORT_COPY, PORT_COPY + M68K_SIZEOF_RASTPORT);
}

/* The two addresses of a pair that nothing ends before the exit. */
static void drop_dead(struct M68KEmuContext *ctx, ULONG ml)
{
    m68k_own_rps_freed(ctx, ml, ml + M68K_SIZEOF_LAYER_SHADOW + M68K_SIZEOF_RASTPORT);
    shadow_remove(ctx, ml);
}

static void check_created(struct M68KEmuContext *ctx, ULONG info, ULONG bm, const struct BitMap *native)
{
    const UWORD entries = ctx->num_shadows;
    const int held = vectors_held;

    for (unsigned i = 0; i < COUNT(creators); i++)
    {
        ULONG ml = create(ctx, i, info, bm, 0, 0, 0, 0);
        const struct Layer *l = shadow_lookup(ctx, ml);
        struct FakeCPU at = { .a = { info } };

        check(ml && pair_ok(ctx, ml, info, bm, 0) && l->rp->BitMap == native && records(ctx) == 1,
              "a created layer has a port of its own");
        hit = (struct Layer *)l;
        check(layers_132(ctx, &at) == ml && ctx->num_shadows == entries + 2, "WhichLayer gives the address of the creator");
        hit = NULL;
        pair_block = ml;
        pair_frees = 0;
        check(delete_layer(ctx, ml) && !records(ctx) && !shadow_lookup(ctx, ml) &&
              !shadow_lookup(ctx, ml + M68K_SIZEOF_LAYER_SHADOW) && pair_frees == 1 &&
              ctx->num_shadows == entries && vectors_held == held, "DeleteLayer ends the layer and its port");
        unsigned before = deletions;
        check(!delete_layer(ctx, ml) && deletions == before, "a second DeleteLayer reaches no native call");

        if (bm != NATIVE_BM)
            continue;
        ml = create(ctx, i, info, bm, SUPER_BM, 0, LAYERSUPER, 0);
        l = shadow_lookup(ctx, ml);
        check(ml && pair_ok(ctx, ml, info, bm, SUPER_BM) && l->SuperBitMap == &native_super,
              "the copy names the second BitMap");
        delete_layer(ctx, ml);
        ml = create(ctx, i, info, bm, PLANAR_BM, 0, 0, 0);
        l = shadow_lookup(ctx, ml);
        check(ml && pair_ok(ctx, ml, info, bm, 0) && !l->SuperBitMap,
              "a second BitMap that native code did not get is not named");
        delete_layer(ctx, ml);
        check(ctx->num_shadows == entries && vectors_held == held, "nothing is left of these layers");
        no_vectors = TRUE;
        native_calls = 0;
        check(!create(ctx, i, info, bm, 0, 0, 0, 0) && !native_calls, "no layer without memory for its record");
        no_vectors = FALSE;
    }
}

/* The program deletes a layer that has a child, then goes on with it. */
static void check_kept(struct M68KEmuContext *ctx, ULONG info)
{
    const UWORD entries = ctx->num_shadows;
    const int held = vectors_held;
    ULONG parent = create(ctx, 4, info, NATIVE_BM, 0, 0, 0, 0);
    ULONG child = create(ctx, 5, info, NATIVE_BM, 0, 0, 0, parent);
    const struct Layer *l = shadow_lookup(ctx, parent);

    check(parent && child && parent != child && records(ctx) == 2, "a layer and its child");
    unsigned before = deletions;
    check(!delete_layer(ctx, parent) && deletions == before + 1, "layers refuses to delete a layer with a child");
    check(l && pair_ok(ctx, parent, info, NATIVE_BM, 0) && records(ctx) == 2, "the refused layer works as before");
    check(delete_layer(ctx, child) && delete_layer(ctx, parent) && !records(ctx) &&
          ctx->num_shadows == entries && vectors_held == held, "both go, the child first");
}

/* The screen of a layer closed where the bridge did not see it, and the next
   layer has the native address of that one. */
static void check_replaced(struct M68KEmuContext *ctx, ULONG info)
{
    const UWORD entries = ctx->num_shadows;
    ULONG ml = create(ctx, 3, info, NATIVE_BM, 0, 0, 0, 0);

    made[0].live = FALSE;
    ULONG next = create(ctx, 3, info, NATIVE_BM, 0, 0, 0, 0);
    check(ml && next && ml != next && shadow_lookup(ctx, next) == &made[0].l && records(ctx) == 2,
          "a new layer at the native address of an old one");
    unsigned before = deletions;
    check(!delete_layer(ctx, ml) && deletions == before && records(ctx) == 1,
          "DeleteLayer of the old one makes no native call and drops the record");
    check(pair_ok(ctx, next, info, NATIVE_BM, 0), "the new one works as before");
    check(!delete_layer(ctx, ml) && deletions == before, "nor does it the next time");
    check(delete_layer(ctx, next) && !records(ctx), "DeleteLayer ends the new one");
    shadow_remove(ctx, ml + M68K_SIZEOF_LAYER_SHADOW);
    drop_dead(ctx, ml);
    check(ctx->num_shadows == entries, "nothing is left of them");
}

/* Only on a list of the program's own from native code is a refused BitMap
   described in the log. */
static void check_refused(struct M68KEmuContext *ctx, unsigned which, ULONG info, ULONG flags)
{
    const UWORD entries = ctx->num_shadows;
    char line[256] = "";

    if (info >= M68KEMU_HANDLE_BASE)
        snprintf(line, sizeof(line), "layer with flags %08lx refused on list %08lx: second BitMap 00001500, "
                 "BitMap 00001600 has BytesPerRow 2, Rows 4, Flags 00, Depth 1, planes 00001700 00000000 "
                 "00000000 00000000 00000000 00000000 00000000 00000000", (unsigned long)flags, (unsigned long)info);
    refused_line[0] = 0;
    check(!create(ctx, which, info, PLANAR_BM, SUPER_BM, 0, flags, 0) && ctx->num_shadows == entries,
          "a BitMap of the program's own is refused");
    check(!strcmp(refused_line, line), "the log shows what was refused");
}

/* Without a backfill the program's bytes pass on as before, on the list of
   a screen too. Native code must not draw with them: no port. */
static void check_raw_bitmap(struct M68KEmuContext *ctx, ULONG info)
{
    for (unsigned i = 0; i < COUNT(creators); i++)
    {
        check_refused(ctx, i, info, 0x41);
        if (i < 2)
            continue;       /* no hook argument */
        ULONG ml = create(ctx, i, info, PLANAR_BM, 0, 1, 0, 0);
        const struct Layer *l = m68k_to_host_or_shadow(ctx, ml);

        check(ml && l && l->rp->BitMap == (struct BitMap *)(ctx->mem + PLANAR_BM) && !records(ctx) && !pairs(ctx) &&
              (i < 4 ? ml < M68KEMU_HANDLE_BASE && !m68k_read32(ctx, ml + M68K_LAYER_RP) : ml >= M68KEMU_HANDLE_BASE),
              "a layer over the program's bytes gets no port");
        unsigned before = deletions;
        check(delete_layer(ctx, ml) && deletions == before + 1, "DeleteLayer goes to native code for it");
        shadow_remove(ctx, ml);
        m68k_bptr_drop(ctx, ml);
    }
}

/* On the program's own Layer_Info its own BitMap has a native header, and
   the layer a port that draws into the program's planes. */
static void check_planar(struct M68KEmuContext *ctx)
{
    const UWORD entries = ctx->num_shadows;
    const int held = vectors_held;

    for (unsigned i = 0; i < COUNT(creators); i++)
    {
        ULONG info = new_list(ctx);
        check_refused(ctx, i, info, 0x44);      /* LAYERSUPER */
        ULONG ml = create(ctx, i, info, PLANAR_BM, 0, 0, 0, 0);
        const struct Layer *l = shadow_lookup(ctx, ml);

        check(ml && pair_ok(ctx, ml, info, PLANAR_BM, 0) && l->rp->BitMap->BytesPerRow == 2 &&
              l->rp->BitMap->Rows == 4 && l->rp->BitMap->Depth == 1 &&
              l->rp->BitMap->Planes[0] == ctx->mem + PLANES, "the port leads to the program's planes");
        check(delete_layer(ctx, ml) && !records(ctx) && ctx->num_shadows == entries, "DeleteLayer ends that layer");
        call_a0(ctx, layers_150, info);
        check(!ctx->program_lists && vectors_held == held, "nothing is left of the list");
    }

    /* A layer left behind keeps the header. */
    ULONG info = new_list(ctx);
    ULONG ml = create(ctx, 2, info, PLANAR_BM, 0, 0, 0, 0);
    struct BitMap *header = ctx->program_lists->header;

    call_a0(ctx, layers_150, info);
    check(vectors_held == held + 1 && made[0].rp.BitMap == header && header->Rows == 4, "the layer left has its header");
    draw(ctx, m68k_read32(ctx, ml + M68K_LAYER_RP), 7, 8);
    check(empty_bitmap(ctx, m68k_read32(ctx, ml + M68K_LAYER_RP)), "but its port draws nowhere");

    /* The next list has the native address of the old one, not its limits. */
    const int left = vectors_held;
    memcpy(ctx->mem + SMALL_BM, ctx->mem + PLANAR_BM, 40);
    put16(ctx->mem + SMALL_BM, 2, 3);
    info = new_list(ctx);
    ULONG next = create(ctx, 2, info, SMALL_BM, 0, 0, 0, 0);
    check(next && pair_ok(ctx, next, info, SMALL_BM, 0) && made[1].rp.BitMap != header &&
          made[1].rp.BitMap->Rows == 3 && header->Rows == 4 && records(ctx) == 1, "a new list takes a smaller BitMap");
    check(delete_layer(ctx, next), "DeleteLayer ends the layer on the new list");
    call_a0(ctx, layers_150, info);
    check(vectors_held == left && !ctx->program_lists, "only the header of the layer left stays");
    FreeVec(header);
    made[0].live = FALSE;
    drop_dead(ctx, ml);
}

static void check_raw_list(struct M68KEmuContext *ctx)
{
    const int held = vectors_held;

    memset(ctx->mem + RAW_LIST, 0, 102);
    check_raw_bitmap(ctx, RAW_LIST);
    for (unsigned i = 1; i < COUNT(creators); i++)
    {
        ULONG ml = create(ctx, i, RAW_LIST, NATIVE_BM, 0, 0, 0, 0);

        check(ml && !records(ctx) && !pairs(ctx) && (i < 4 || ml >= M68KEMU_HANDLE_BASE) &&
              m68k_to_host_or_shadow(ctx, ml) == &made[0].l, "a list of the program's own gives the plain copy or a handle");
        check(delete_layer(ctx, ml) && vectors_held == held, "and native code deletes the layer");
        shadow_remove(ctx, ml);
        m68k_bptr_drop(ctx, ml);
    }
}

/* No space for the copy, for the first record, for the second one. */
static void check_no_space(struct M68KEmuContext *ctx, ULONG info, const struct Hook *blank)
{
    const UWORD entries = ctx->num_shadows;
    const int held = vectors_held;

    for (unsigned i = 1; i < COUNT(creators); i++)
        for (int free_slots = 0; free_slots < 3; free_slots++)
        {
            const ULONG heap = heap_next;
            unsigned before = deletions;

            if (free_slots == 2)
                heap_next = HEAP_END;
            else
                while (ctx->num_shadows < M68KEMU_MAX_SHADOWS - free_slots)
                    shadow_register(ctx, 0xE0000000 + ctx->num_shadows, NULL, 0);
            deleted_hook = NULL;
            check(!create(ctx, i, info, NATIVE_BM, 0, 0, 0, 0) && deletions == before + 1 && !made[0].live &&
                  !records(ctx) && !pairs(ctx) && vectors_held == held, "a layer without space for its port goes again");
            check(deleted_hook == no_fill(), "deleting it fills nothing");
            if (info >= M68KEMU_HANDLE_BASE)
                check(deleted_list_hook == no_fill() && own_list.BlankHook == blank,
                      "the list has no backfill while the layer goes, and its own one after");
            ctx->num_shadows = entries;
            heap_next = heap;
        }
}

/* Another task waits for the Lock of a layer that is left behind. */
static ULONG hold_lock(struct M68KEmuContext *ctx, ULONG ml)
{
    ULONG lock = ml + M68K_LAYER_LOCK, queue = lock + SS_WAITQUEUE;
    ULONG request = M68KEmu_HeapAlloc(ctx, SR_SIZE, MEMF_CLEAR);

    running = &first_task;
    check(m68k_sem_obtain(ctx, lock, FALSE, FALSE), "the program holds the lock of its layer");
    /* what a task that waits leaves there */
    m68k_write32(ctx, request, queue + 4);
    m68k_write32(ctx, request + 4, queue);
    m68k_write32(ctx, request + SR_WAITER, second_task.process);
    m68k_write32(ctx, queue, request);
    m68k_write32(ctx, queue + 8, request);
    m68k_write16(ctx, lock + SS_QUEUECOUNT, 1);
    return lock;
}

static void hand_over(struct M68KEmuContext *ctx, ULONG ml, ULONG lock)
{
    m68k_sem_release(ctx, lock);
    check(m68k_read32(ctx, lock + SS_OWNER) == second_task.process, "the waiting task gets the lock");
    running = &second_task;
    m68k_sem_release(ctx, lock);
    check(lock_free(ctx, ml) && m68k_sem_obtain(ctx, lock, FALSE, TRUE), "and frees it for the next one");
    m68k_sem_release(ctx, lock);
    running = &first_task;
    check(lock_free(ctx, ml), "the lock works on in a layer left behind");
}

static void check_disposed(struct M68KEmuContext *ctx, ULONG ms)
{
    const int held = vectors_held;
    ULONG info = new_list(ctx);
    ULONG live = create(ctx, 2, ms + M68K_SCR_LAYERINFO, NATIVE_BM, 0, 0, 0, 0);
    ULONG ml = create(ctx, 2, info, NATIVE_BM, 0, 0, 0, 0);
    struct Layer *l = shadow_lookup(ctx, ml);

    check(live && ml && l, "a layer on a screen's list and one on the program's");
    l->Flags = LAYERUPDATING;
    for (unsigned i = 0; i < COUNT(layer_calls); i++)
    {
        const struct Call *c = &layer_calls[i];
        struct FakeCPU cpu = { .a = { 0 } };

        cpu.a[c->arg] = ml;
        if (c->vector == layers_168)
            cpu.a[1 - c->arg] = live;
        watched(ctx, c->vector, &cpu);
        check(native_calls, "a call on a live layer reaches native code");
        if (c->vector == layers_174)
            shadow_remove(ctx, ctx->shadow_map[ctx->num_shadows - 1].m68k_addr);
        m68k_bptr_drop(ctx, m68k_bptr_out(ctx, (BPTR)&native_calls));
    }

    ULONG lock = hold_lock(ctx, ml);
    unsigned before = deletions;
    disposals = 0;
    call_a0(ctx, layers_150, info);
    check(disposals == 1 && deletions == before, "DisposeLayerInfo deletes no layer itself");
    check(records(ctx) == 1 && !m68k_to_host_or_shadow(ctx, info), "the records and the handle of the list are gone");
    check(pair_ok(ctx, live, ms + M68K_SCR_LAYERINFO, NATIVE_BM, 0), "a layer on another list works as before");
    check_dead(ctx, ml, live);
    hand_over(ctx, ml, lock);

    for (unsigned i = 0; i < COUNT(list_calls); i++)
    {
        const IPTR result = call_a0(ctx, list_calls[i].vector, info);
        if (result || native_calls)
            fprintf(stderr, "%s: ", list_calls[i].name);
        check(!result && !native_calls, "no native call on a list that is gone");
    }
    for (unsigned i = 0; i < COUNT(creators); i++)
    {
        native_calls = 0;
        created = (struct Layer){ .Flags = 0 };
        check(!create(ctx, i, info, NATIVE_BM, 0, 0, 0, 0) && !native_calls && !created.LayerInfo,
              "no layer on a list that is gone");
    }

    /* The next list has the native address of the old one, and its first
       layer that of the old layer. */
    made[1].live = FALSE;
    ULONG again = new_list(ctx);
    ULONG next = create(ctx, 3, again, NATIVE_BM, 0, 0, 0, 0);
    check(next && next != ml && shadow_lookup(ctx, next) == l && pair_ok(ctx, next, again, NATIVE_BM, 0) &&
          records(ctx) == 2, "a new list at the same native address has only its own layer");
    check_dead(ctx, ml, live);
    for (unsigned i = 0; i < COUNT(list_calls); i++)
    {
        call_a0(ctx, list_calls[i].vector, again);
        check(native_calls, "a call on a live list reaches native code");
    }
    check(!m68k_to_host_or_shadow(ctx, next), "the last of these calls left that layer behind too");
    /* the child of a layer left behind takes the default place */
    made[1].live = FALSE;
    again = new_list(ctx);
    next = create(ctx, 4, again, NATIVE_BM, 0, 0, 0, ml);
    check(next && !made[1].parent, "a layer left behind counts as not given in a tag");
    check(delete_layer(ctx, next) && delete_layer(ctx, live), "delete the layers that are left");
    call_a0(ctx, layers_150, again);
    check(!records(ctx), "no record of a layer is left");
    for (UWORD i = 0; i < ctx->num_shadows; )
        if (ctx->shadow_map[i].type == M68K_SHADOW_LAYER)
        {
            drop_dead(ctx, ctx->shadow_map[i].m68k_addr);
            i = 0;
        }
        else
            i++;
    check(vectors_held == held, "nothing native is left of them");
}

/* Both calls that close a screen, refused and accepted. */
static void check_closed(struct M68KEmuContext *ctx, BOOL workbench)
{
    ULONG ms = shadow_create_by_name(ctx, "Screen", &screen);
    ULONG info = ms + M68K_SCR_LAYERINFO, own = new_list(ctx);
    ULONG ml = create(ctx, 3, info, ms + M68K_SCR_BITMAP, 0, 0, 0, 0);
    ULONG other = create(ctx, 3, own, NATIVE_BM, 0, 0, 0, 0);
    Vector close = workbench ? thunk_intuition_CloseWorkBench_m : thunk_intuition_CloseScreen;

    allow_close = FALSE;
    check(!call_a0(ctx, close, ms) && records(ctx) == 2 && pair_ok(ctx, ml, info, ms + M68K_SCR_BITMAP, 0),
          "a refused close leaves the layer as it was");
    ULONG lock = hold_lock(ctx, ml);
    unsigned before = deletions;
    allow_close = TRUE;
    check(call_a0(ctx, close, ms) && deletions == before && records(ctx) == 1, "the close deletes no layer itself");
    check_dead(ctx, ml, other);
    hand_over(ctx, ml, lock);
    check(pair_ok(ctx, other, own, NATIVE_BM, 0), "a layer on the program's list outlives the screen");
    made[0].live = FALSE;

    /* The next screen has the native address of the old one. */
    ms = shadow_create_by_name(ctx, "Screen", &screen);
    info = ms + M68K_SCR_LAYERINFO;
    ULONG next = create(ctx, 3, info, ms + M68K_SCR_BITMAP, 0, 0, 0, 0);
    check(next && records(ctx) == 2 && pair_ok(ctx, next, info, ms + M68K_SCR_BITMAP, 0) &&
          !m68k_to_host_or_shadow(ctx, ml), "a screen at the same native address has only its own layer");
    check(delete_layer(ctx, next) && delete_layer(ctx, other), "delete the layers that are left");
    call_a0(ctx, layers_150, own);
    call_a0(ctx, close, ms);
    check(!records(ctx), "no record of a layer is left");
    drop_dead(ctx, ml);
}

/* Its record is there before the checks that count. */
static ULONG used_list(struct M68KEmuContext *ctx)
{
    const ULONG info = new_list(ctx);

    check(delete_layer(ctx, create(ctx, 0, info, NATIVE_BM, 0, 0, 0, 0)), "a first layer on the new list");
    return info;
}

/* A context of its own: nothing of the other checks is in its memory. */
static void check_program_layers(void)
{
    static struct M68KEmuContext ctx;
    static BPTR handles[4];

    ctx.mem = calloc(1, MEM_SIZE);
    if (!ctx.mem) abort();
    ctx.mem_size = MEM_SIZE;
    ctx.handles = handles;
    ctx.num_handles = COUNT(handles);
    heap_next = HEAP_START;
    heap_again = 0;
    public_screens.wb.psn_Screen = &screen;
    shadow_register(&ctx, NATIVE_BM, &native_bm, shadow_find_layout("BitMap")->shadow_type);
    shadow_register(&ctx, SUPER_BM, &native_super, shadow_find_layout("BitMap")->shadow_type);
    put16(ctx.mem + PLANAR_BM, 0, 2);
    put16(ctx.mem + PLANAR_BM, 2, 4);
    ctx.mem[PLANAR_BM + 5] = 1;
    m68k_write32(&ctx, PLANAR_BM + 8, PLANES);

    ULONG ms = shadow_create_by_name(&ctx, "Screen", &screen);
    ULONG info = used_list(&ctx);
    const ULONG start = heap_next;
    check_created(&ctx, ms + M68K_SCR_LAYERINFO, ms + M68K_SCR_BITMAP, screen.RastPort.BitMap);
    heap_next = start;
    check_created(&ctx, ms + M68K_SCR_LAYERINFO, NATIVE_BM, &native_bm);
    heap_next = start;
    check_created(&ctx, info, NATIVE_BM, &native_bm);
    heap_next = start;
    check_kept(&ctx, info);
    check_replaced(&ctx, ms + M68K_SCR_LAYERINFO);
    check_raw_bitmap(&ctx, ms + M68K_SCR_LAYERINFO);
    call_a0(&ctx, layers_150, info);
    check_planar(&ctx);
    info = used_list(&ctx);
    check_raw_list(&ctx);
    check_no_space(&ctx, ms + M68K_SCR_LAYERINFO, NULL);
    check_no_space(&ctx, info, LAYERS_BACKFILL);
    own_list.BlankHook = no_fill();
    check_no_space(&ctx, info, no_fill());
    call_a0(&ctx, layers_150, info);
    heap_next = start;
    check_disposed(&ctx, ms);
    check(!delete_layer(&ctx, 0) && !delete_layer(&ctx, RAW_LIST), "DeleteLayer refuses what is no layer");
    allow_close = TRUE;
    call_a0(&ctx, thunk_intuition_CloseScreen, ms);
    heap_next = start;
    check_closed(&ctx, FALSE);
    heap_next = start;
    check_closed(&ctx, TRUE);
    for (UWORD i = 0; i < ctx.num_shadows; i++)
        if (ctx.shadow_map[i].type == SHADOW_OWNRP)
            free(ctx.shadow_map[i].native_ptr);
    free(ctx.mem);
}

int main(void)
{
    static struct M68KEmuContext ctx;
    struct RastPort win = {
        .Mask = 0xFF, .FgPen = 1, .AOlPen = -1, .DrawMode = JAM2, .LinePtrn = 0xFFFF,
        .Flags = RPF_REMAP, .PenWidth = 1, .PenHeight = 1,
    };
    struct RastPort *own;
    UBYTE *g;

    ctx.mem = calloc(1, MEM_SIZE);
    if (!ctx.mem)
        return 2;
    ctx.mem_size = MEM_SIZE;

    /* A window's RastPort: shadowed as setup_window_shadow() does it */
    g = ctx.mem + WIN_RP;
    shadow_register(&ctx, WIN_RP, &win, SHADOW_NATIVE_RP);
    rp_state_out(&ctx, WIN_RP, &win, FALSE);
    check(g[24] == 0xFF && get16(g, 34) == 0xFFFF && get16(g, 48) == 1,
          "window: the 68k copy shows the native Mask, LinePtrn and PenWidth");

    draw(&ctx, WIN_RP, 0, 0);
    check(draws == 1 && drawn.Mask == 0xFF && drawn.LinePtrn == 0xFFFF && drawn.FgPen == 1 &&
          drawn.AOlPen == -1 && drawn.PenWidth == 1 && drawn.Flags == RPF_REMAP,
          "window: unchanged 68k bytes leave the native RastPort as it was");

    set_open(g, 5);
    set_drpt(g, 0xF0F0);
    set_wrmsk(g, 0x03);
    write_fields(g);
    draw(&ctx, WIN_RP, 30, 40);
    check_fields("window");
    check(drawn.Flags & RPF_REMAP, "window: AROS's private Flags bits stay");
    check(g[24] == 0x03 && (get16(g, 32) & FRST_DOT) == 0 && g[30] == (UBYTE)((15 - 20) & 15),
          "window: after Draw the 68k copy shows the mask, FRST_DOT and the counter");

    /* Native calls change fields the 68k copy does not follow at once */
    native_call(&ctx, CALL_SETWRITEMASK, WIN_RP, 0x01);
    native_call(&ctx, CALL_SETOUTLINEPEN, WIN_RP, 7);
    win.PenWidth = 9;           /* native code, behind the program's back */
    win.Flags |= RPF_NO_PENS;
    draw(&ctx, WIN_RP, 31, 40);
    check(drawn.Mask == 0x01, "window: a stale 68k Mask does not undo SetWriteMask()");
    check(drawn.AOlPen == 7, "window: a stale 68k AOlPen does not undo SetOutlinePen()");
    check(drawn.PenWidth == 9, "window: a stale 68k PenWidth does not undo a native change");
    check(drawn.linpatcnt == (BYTE)((15 - 20) & 15) && !(drawn.Flags & FRST_DOT),
          "window: the line pattern goes on from the last Draw()");
    check(drawn.Flags & RPF_NO_PENS, "window: unchanged pens leave AROS's pen-less mode");
    check(g[24] == 0x01 && g[27] == 7, "window: the 68k copy catches up after Draw()");

    bndryoff(g);
    g[25] = 6;
    draw(&ctx, WIN_RP, 32, 40);
    check(!(drawn.Flags & AREAOUTLINE) && drawn.AOlPen == 7, "window: BNDRYOFF clears AREAOUTLINE only");
    check(drawn.FgPen == 6 && !(drawn.Flags & RPF_NO_PENS) && drawn.linpatcnt == (BYTE)((15 - 21) & 15),
          "window: a pen write uses the setter and keeps the line pattern counter");

    /* The program's own RastPort, after InitRastPort() (manual thunk) */
    shadow_register(&ctx, 0x40, &own_bitmap, shadow_find_layout("BitMap")->shadow_type);
    g = ctx.mem + OWN_RP;
    g[7] = 0x40;                /* BitMap */
    g[24] = 0xFF;
    g[25] = 0xFF;
    g[27] = 0xFF;
    g[28] = JAM2;
    put16(g, 34, 0xFFFF);
    put16(g, 48, 1);
    put16(g, 50, 1);
    set_open(g, 5);
    set_drpt(g, 0xF0F0);
    set_wrmsk(g, 0x03);
    write_fields(g);
    draw(&ctx, OWN_RP, 30, 40);
    own = (struct RastPort *)shadow_lookup(&ctx, OWN_RP);
    check(own && drawn.BitMap == &own_bitmap, "own: the native twin draws into the program's BitMap");
    check_fields("own");

    native_call(&ctx, CALL_SETWRITEMASK, OWN_RP, 0x01);
    draw(&ctx, OWN_RP, 31, 40);
    check(drawn.Mask == 0x01, "own: a stale 68k Mask does not undo SetWriteMask()");
    check(drawn.linpatcnt == (BYTE)((15 - 20) & 15) && !(drawn.Flags & FRST_DOT),
          "own: the line pattern goes on from the last Draw()");

    /* A copy of the window's RastPort with the program's own pattern */
    memcpy(ctx.mem + COPY_RP, ctx.mem + WIN_RP, 100);
    ctx.mem[COPY_RP + 7] = 0x40;
    set_drpt(ctx.mem + COPY_RP, 0x3333);
    draw(&ctx, COPY_RP, 50, 40);
    check(drawn.LinePtrn == 0x3333 && drawn.FgPen == 6 && drawn.Mask == 0x01 && (drawn.Flags & FRST_DOT),
          "copy: a new twin takes every field of the program's copy");

    /* A screen the program opens: its embedded RastPort starts from the
       native one, so a copy of it draws as the screen's own would */
    {
        const struct screen_req req = { .width = 16, .height = 4, .depth = 1 };
        ULONG ms, copy = COPY_RP + 0x100;

        struct RastPort title = { .BitMap = &own_bitmap };
        struct Layer bar = { .rp = &title, .LayerInfo = &screen.LayerInfo };
        title.Layer = &bar;
        screen.BarLayer = &bar;
        InitRastPort(&screen.RastPort);
        screen.RastPort.BitMap = &own_bitmap;
        screen.RastPort.FgPen = 1;
        screen.RastPort.Flags = FRST_DOT | RPF_REMAP;
        screen.RastPort.PenWidth = 1;
        screen.RastPort.PenHeight = 1;
        heap_next = HEAP_START;
        ms = open_screen(&ctx, &req, NULL);
        check(ms != 0, "screen: open_screen() gives a 68k Screen");
        if (ms)
        {
            ULONG mrp = ms + M68K_SCR_RASTPORT;

            g = ctx.mem + mrp;
            check(g[24] == 0xFF && get16(g, 34) == 0xFFFF && g[25] == 1 && g[27] == 0xFF &&
                  g[28] == JAM2 && get16(g, 32) == FRST_DOT && get16(g, 48) == 1 && get16(g, 50) == 1,
                  "screen: the 68k RastPort shows the native Mask, LinePtrn, pens, Flags and pen size");
            check(!m68k_read32(&ctx, mrp + 0) && !m68k_read32(&ctx, mrp + 8) &&
                  !m68k_read32(&ctx, mrp + 12) && !m68k_read32(&ctx, mrp + 16) &&
                  !m68k_read32(&ctx, mrp + 20) && g[29] == 0,
                  "screen: Layer, AreaPtrn, TmpRas, AreaInfo, GelsInfo and AreaPtSz are not stale bytes");

            memcpy(ctx.mem + copy, g, 100);
            ctx.mem[copy + 25] = 3;
            draw(&ctx, copy, 5, 0);
            check(drawn.Mask == 0xFF && drawn.LinePtrn == 0xFFFF && drawn.FgPen == 3 &&
                  drawn.AOlPen == -1 && drawn.DrawMode == JAM2 && drawn.PenWidth == 1 &&
                  drawn.PenHeight == 1 && (drawn.Flags & FRST_DOT) && drawn.BitMap == &own_bitmap,
                  "screen: a copy of the screen's RastPort draws with the native fields");

            /* the screen's own RastPort: unchanged bytes keep the native state */
            screen.RastPort.Mask = 0x0F;
            draw(&ctx, mrp, 6, 0);
            check(drawn.Mask == 0x0F && drawn.LinePtrn == 0xFFFF && (drawn.Flags & RPF_REMAP),
                  "screen: unchanged 68k bytes leave the screen's RastPort as it was");
            check_window_layer(&ctx, ms);
            check_layer_links(&ctx);
            for (int i = 0; i < 8; i++)
                check_native_reused(&ctx, i & 1, i & 2, i & 4, ms);
            check_child_box(&ctx);
            check_child_record(&ctx);
            check_child_refresh(&ctx);
            check_message_box(&ctx);
            check_screen_gone(&ctx, ms);
            check_class_close(&ctx);
            for (int i = 0; i < 4; i++)
                check_address_reused(&ctx, i & 1, i & 2);
            check_message_taken(&ctx);
            check_layer_reuse(&ctx);
            check_screen_layer(&ctx, ms, "a layer on a screen the program opened gets its native BitMap");
            check_box_round_trip(&ctx, ms);
            check_child_border(&ctx, ms);
            check_child_untouched(&ctx, ms);
            check_scrolled(&ctx);
            check_layer_lock(&ctx, ms);
            check_screen_lock(&ctx, ms);
            check_window_hits(&ctx, ms);
            check_show_title(&ctx, ms);
            check_depth_answer(&ctx, ms);
            check_depth_none(&ctx, ms);
            check_depth_tasks(&ctx, ms);
            check_depth_released(&ctx, ms);
            check_depth_loops(&ctx, ms);
            for (int i = 0; i < 4; i++)
                check_no_links(&ctx, i & 1, (i & 2) ? WM_ICONIFY : 0);
            check_bar_layer(&ctx, ms);
            check_no_bitmap(&ctx);
            check_program_layers();
        }
    }

    for (UWORD i = 0; i < ctx.num_shadows; i++)
        if (ctx.shadow_map[i].type == SHADOW_OWNRP)
            free(ctx.shadow_map[i].native_ptr);
    free(ctx.mem);
    printf("RastPort fields in: %u checks failed\n", failures);
    return failures ? 1 : 0;
}
