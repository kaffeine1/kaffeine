/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Gadget objects in the lists of a program's windows: the open, the list
    calls, the messages, FreeGadgets and disposal. The native side is a
    double with real linked lists of heap blocks, so that a link into freed
    memory shows under the sanitizer.
*/
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t UBYTE;
typedef int8_t BYTE;
typedef uint16_t UWORD;
typedef int16_t WORD;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uintptr_t IPTR;
typedef intptr_t SIPTR;
typedef void *APTR;
typedef UBYTE *STRPTR;
typedef const char *CONST_STRPTR;
typedef int BOOL;
#define TRUE 1
#define FALSE 0

#include "objects_layout.inc"

struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size, num_gadmap;
    BOOL low_guard, stubs_in_rom, trace_calls, shadow_full_logged;
    struct { ULONG cia_trace; } chipset;
    UWORD num_shadows;
    struct { ULONG m68k_addr; void *native_ptr; UWORD type; BOOL program_window, saved_addr_only; } shadow_map[M68KEMU_MAX_SHADOWS];
    GADMAP_DECL
};

typedef struct IClass { struct IClass *cl_Super; const char *cl_ID; } Class;
typedef void Object;
struct object { Class *cl; struct ExtGadget g; };
#define OCLASS(o) (((struct object *)((UBYTE *)(o) - offsetof(struct object, g)))->cl)

struct TagItem { ULONG ti_Tag; IPTR ti_Data; };
struct TextAttr { UWORD ta_YSize; };
struct Screen { int WBorLeft, WBorTop, WBorRight, WBorBottom, BarHeight; struct TextAttr *Font; };
struct Window
{
    struct Gadget *FirstGadget;
    struct Screen *WScreen;
    int BorderLeft, BorderTop, BorderRight, BorderBottom, Width, Height;
};
struct IntuiMessage { struct Window *IDCMPWindow; APTR IAddress; ULONG Class; };

static UBYTE memory[0x20000];
static struct M68KEmuContext ctx;
static ULONG a[4], d[6], heap;
static const char *scene;
#define THUNK_A(i) a[i]
#define THUNK_D(i) d[i]

static void check(BOOL ok, const char *what)
{
    if (!ok)
    {
        fprintf(stderr, "FAIL: %s: %s\n", scene, what);
        exit(EXIT_FAILURE);
    }
}

static ULONG M68KEmu_HeapAlloc(struct M68KEmuContext *c, ULONG size, ULONG flags)
{
    ULONG addr = heap;
    heap += (size + 15) & ~7u;
    if (heap > sizeof(memory)) abort();
    memset(memory + addr, 0, size);
    return addr;
}
static void *zeroed(size_t size)
{
    void *p = calloc(1, size);
    if (!p) abort();
    return p;
}

/* Freed memory of the program holds no usable link. */
static void M68KEmu_HeapFree(struct M68KEmuContext *c, ULONG addr, ULONG size)
{
    memset(memory + addr, 0xdd, size);
}

#define AllocMem(size, flags) zeroed(size)
#define FreeMem(p, size) free(p)
#define FreeVec(p) free(p)
#define AROS_WORD2BE(w) (w)
#define bug(...) abort()
#define m68k_log(...) abort()
#define m68k_low_write_trap(...) abort()
#define translate_intuitext(...) abort()
#define free_intuitext_chain(...) abort()
#define image_from_m68k(...) (abort(), NULL)
#define border_from_m68k(...) (abort(), NULL)
#define image_free(...) abort()
#define border_free(...) abort()
#define gt_strinfo_sync_one(...) abort()
#define gt_labels_drop(...) ((void)0)
#define gt_disp_drop(...) ((void)0)
#define m68k_to_host(ctx, m) ((APTR)((ctx)->mem + (m)))
#define requester_of_call(...) NULL
#define requester_add_glist(...) (abort(), (IPTR)-1)
#define classic_grow(...) ((void)0)
#define grow_note(...) ((void)0)
#define m68k_windowptr_in(ctx, mw) ((struct Window *)shadow_lookup(ctx, mw))

/* Intuition's lists. A removal leaves the last removed link as it was. */
static unsigned adds, removals, freed_gadgets;

static UWORD AddGList(struct Window *w, struct Gadget *g, LONG pos, LONG n, APTR req)
{
    struct Gadget **slot = &w->FirstGadget, *last = g;
    UWORD at = 0;

    adds++;
    for (unsigned i = 0; last->NextGadget && --n; last = last->NextGadget)
        check(++i < sizeof(memory), "Intuition gets a list with an end");
    for (; *slot && at != (UWORD)pos; at++) slot = &(*slot)->NextGadget;
    last->NextGadget = *slot;
    *slot = g;
    return at;
}

static UWORD RemoveGList(struct Window *w, struct Gadget *g, LONG n)
{
    struct Gadget **slot = &w->FirstGadget, *last = g;
    UWORD at = 0;

    for (; *slot != g; at++, slot = &(*slot)->NextGadget)
        if (!*slot) return (UWORD)-1;
    removals++;
    while (last->NextGadget && --n) last = last->NextGadget;
    *slot = last->NextGadget;
    return at;
}
#define AddGadget(w, g, pos) AddGList(w, g, pos, 1, NULL)
#define RemoveGadget(w, g) RemoveGList(w, g, 1)

static const struct Gadget *refreshed;
static LONG refresh_count;
static void RefreshGList(const struct Gadget *g, const struct Window *w, APTR r, LONG n)
{
    refreshed = g;
    refresh_count = n;
}

/* Both calls change the flag, as gadgetclass does on GA_Disabled. */
#define OnGadget(g, w, r) ((g)->Flags &= ~GFLG_DISABLED)
#define OffGadget(g, w, r) ((g)->Flags |= GFLG_DISABLED)
#define gadgets_sync_back(...) ((void)0)

static void FreeGadgets(struct Gadget *g)
{
    while (g)
    {
        struct Gadget *next = g->NextGadget;
        freed_gadgets++;
        free(g);
        g = next;
    }
}

static struct TagItem *FindTagItem(ULONG tag, struct TagItem *t)
{
    for (; t->ti_Tag != TAG_DONE; t++)
    {
        if (t->ti_Tag == TAG_MORE && !(t = (struct TagItem *)t->ti_Data)) break;
        if (t->ti_Tag == tag) return t;
    }
    return NULL;
}

/* A window gets the winning gadgets behind one gadget of the system's. */
static struct Gadget *system_gadget;
static struct Window *OpenWindowTagList(APTR nw, struct TagItem *tags)
{
    struct Window *w = zeroed(sizeof(*w));
    struct TagItem *t = tags ? FindTagItem(WA_Gadgets, tags) : NULL;

    system_gadget = w->FirstGadget = zeroed(sizeof(struct Gadget));
    if (t) w->FirstGadget->NextGadget = (struct Gadget *)t->ti_Data;
    return w;
}

static ULONG m68k_window_shadow(struct M68KEmuContext *c, struct Window *w);
static struct TagItem *window_tags_from_m68k(struct M68KEmuContext *c, ULONG tags);
void m68k_gadget_detach(struct M68KEmuContext *ctx, ULONG mo, APTR object);
static ULONG gadget_index(const struct M68KEmuContext *ctx, const struct Gadget *g);
static const Class *class_rec(const struct M68KEmuContext *c, const Class *cl);

#include "objects_thunks.inc"

static ULONG m68k_window_shadow(struct M68KEmuContext *c, struct Window *w)
{
    ULONG mw = M68KEmu_HeapAlloc(c, 136, 0);
    shadow_register(c, mw, w, M68K_SHADOW_WINDOW);
    return mw;
}

/* a tag list whose only tag may be WA_Gadgets */
static struct TagItem *window_tags_from_m68k(struct M68KEmuContext *c, ULONG tags)
{
    struct TagItem *t;
    if (!tags) return NULL;
    t = zeroed(2 * sizeof(*t));
    t->ti_Tag = m68k_read32(c, tags);
    if (t->ti_Tag == WA_Gadgets) t->ti_Data = (IPTR)gadgets_from_m68k(c, m68k_read32(c, tags + 4), -1);
    return t;
}

/* ---- the program ---- */
static Class rootclass = { NULL, "rootclass" }, gadgetclass = { &rootclass, "gadgetclass" };
static Class buttongclass = { &gadgetclass, "buttongclass" }, icclass = { &rootclass, "icclass" };
static Class own_class = { &buttongclass, NULL };

/* the record of a class the program made */
static const Class *class_rec(const struct M68KEmuContext *c, const Class *cl) { return cl == &own_class ? cl : NULL; }

static ULONG next(ULONG mg) { return m68k_read32(&ctx, mg); }
static void link_to(ULONG mg, ULONG to) { m68k_write32(&ctx, mg, to); }
static ULONG first(ULONG mw) { return next(mw + M68K_WIN_FIRSTGADGET); }
static struct Window *window(ULONG mw) { return shadow_lookup(&ctx, mw); }

static struct Gadget *native(ULONG mg)
{
    struct Gadget *g = shadow_typed(&ctx, mg, SHADOW_BOBJ);
    return g ? g : gadget_native(&ctx, mg);
}

/* NewObjectA() with the splice of gadgetclass; 0 when the bridge refuses */
static ULONG object(Class *cl, ULONG previous)
{
    ULONG tags = M68KEmu_HeapAlloc(&ctx, 16, 0), mo;
    struct TagItem t[2] = { { previous ? GA_Previous : TAG_IGNORE, previous }, { TAG_DONE, 0 } };
    struct GadgetHead head;
    struct object *o;

    m68k_write32(&ctx, tags, t[0].ti_Tag);
    m68k_write32(&ctx, tags + 4, previous);
    if (!previous_in(&ctx, tags, t, &head)) return 0;
    o = zeroed(sizeof(*o));
    o->cl = cl;
    if (previous)
    {
        struct ExtGadget *p = (struct ExtGadget *)t[0].ti_Data;
        o->g.NextGadget = p->NextGadget;
        p->NextGadget = &o->g;
    }
    mo = M68KEmu_HeapAlloc(&ctx, M68K_SIZEOF_GADGET, 0);
    shadow_register(&ctx, mo, &o->g, SHADOW_BOBJ);
    previous_out(&ctx, &head, mo, (Object *)&o->g);
    return mo;
}

static void drop(ULONG mo)
{
    shadow_remove(&ctx, mo);
    M68KEmu_HeapFree(&ctx, mo, M68K_SIZEOF_GADGET);
}

static void dispose(ULONG mo)
{
    struct Gadget *g = native(mo);
    m68k_gadget_detach(&ctx, mo, g);
    free((UBYTE *)g - offsetof(struct object, g));
    drop(mo);
}

static ULONG classic(void)
{
    ULONG mg = M68KEmu_HeapAlloc(&ctx, M68K_SIZEOF_GADGET, 0);
    m68k_write16(&ctx, mg + M68K_GAD_TYPE, GTYP_BOOLGADGET);
    return mg;
}

/* CreateGadgetA(), with a text gadget before the gadget itself if asked */
static ULONG gadtools(ULONG previous, ULONG kind, BOOL child)
{
    struct Gadget *g = zeroed(sizeof(*g)), *c = child ? zeroed(sizeof(*c)) : NULL, *p = native(previous);
    if (c) c->NextGadget = g;
    if (p) p->NextGadget = c ? c : g;
    return gt_mirror(&ctx, g, previous, kind, M68KEmu_HeapAlloc(&ctx, M68K_SIZEOF_GADGET, 0));
}

static ULONG open_window(ULONG fields, ULONG tagged)
{
    ULONG nw = fields ? M68KEmu_HeapAlloc(&ctx, 48, 0) : 0, tags = M68KEmu_HeapAlloc(&ctx, 16, 0);
    if (fields) m68k_write32(&ctx, nw + M68K_NW_FIRSTGADGET, fields);
    if (tagged)
    {
        m68k_write32(&ctx, tags, WA_Gadgets);
        m68k_write32(&ctx, tags + 4, tagged);
    }
    a[0] = nw;
    a[1] = tags;
    return (ULONG)(fields && !tagged ? thunk_intuition_OpenWindow(&ctx, NULL) :
                                       thunk_intuition_OpenWindowTagList(&ctx, NULL));
}

/* The native gadgets stay as the window left them. */
static void close_window(ULONG mw)
{
    struct Window *w = window(mw);
    for (struct Gadget *g = w->FirstGadget, *n; g; g = n)
    {
        n = g->NextGadget;
        if (gadget_index(&ctx, g) == ctx.num_gadmap && !gadget_object_m68k(&ctx, g) &&
            (g == w->FirstGadget)) free(g);
        else break;
    }
    free(w);
    shadow_remove(&ctx, mw);
    M68KEmu_HeapFree(&ctx, mw, 136);
}

static WORD add_list(ULONG mw, ULONG mg, WORD pos, WORD n)
{
    a[0] = mw; a[1] = mg; a[2] = 0;
    d[0] = (UWORD)pos; d[1] = (UWORD)n;
    return (WORD)thunk_intuition_AddGList_t(&ctx, NULL);
}
static WORD add(ULONG mw, ULONG mg, WORD pos)
{
    a[0] = mw; a[1] = mg; d[0] = (UWORD)pos;
    return (WORD)thunk_intuition_AddGadget_t(&ctx, NULL);
}
static WORD remove_list(ULONG mw, ULONG mg, WORD n)
{
    a[0] = mw; a[1] = mg; d[0] = (UWORD)n;
    return (WORD)thunk_intuition_RemoveGList_t(&ctx, NULL);
}
static WORD remove_one(ULONG mw, ULONG mg)
{
    a[0] = mw; a[1] = mg;
    return (WORD)thunk_intuition_RemoveGadget_t(&ctx, NULL);
}
static void free_gadgets(ULONG mg) { a[0] = mg; thunk_gadtools_FreeGadgets_g(&ctx, NULL); }

static ULONG message_of(ULONG class, ULONG mw, struct Window *w, APTR gadget)
{
    struct IntuiMessage im = { w, gadget, class };
    return message_gadget_m68k(&ctx, &im, mw);
}
static ULONG message(ULONG mw, struct Window *w, APTR gadget) { return message_of(IDCMP_GADGETUP, mw, w, gadget); }

/* the flags the program reads after a message of its first window */
static UWORD flags_after(ULONG class, ULONG mw, ULONG mg)
{
    check(message_of(class, mw, window(mw), native(mg)) == mg, "the message names the gadget");
    return m68k_read16(&ctx, mg + M68K_GAD_FLAGS);
}

/* the gadgets behind the system's own, by the program's addresses */
static BOOL window_is(ULONG mw, unsigned n, const ULONG *mg)
{
    struct Gadget *g = window(mw)->FirstGadget->NextGadget;
    for (unsigned i = 0; i < n; i++, g = g->NextGadget)
        if (!g || g != native(mg[i])) return FALSE;
    return !g;
}
static BOOL links_are(ULONG link, unsigned n, const ULONG *mg)
{
    for (unsigned i = 0; i < n; link = mg[i++])
        if (next(link) != mg[i]) return FALSE;
    return !next(link);
}
#define LIST(...) sizeof((ULONG[]){ __VA_ARGS__ }) / sizeof(ULONG), (ULONG[]){ __VA_ARGS__ }

static BOOL refreshes(ULONG mw, ULONG mg, WORD n)
{
    a[0] = mg; a[1] = mw; a[2] = 0; d[0] = (UWORD)n;
    refreshed = NULL;
    if (n == -1) thunk_intuition_RefreshGadgets_t(&ctx, NULL);
    else thunk_intuition_RefreshGList_t(&ctx, NULL);
    return refreshed == native(mg) && refresh_count == n;
}

static void begin(const char *name)
{
    scene = name;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mem = memory;
    ctx.mem_size = sizeof(memory);
    heap = M68KEMU_HEAP_BASE;
    adds = removals = freed_gadgets = 0;
}

static void click_states(void)
{
    const UWORD all = GFLG_SELECTED | GFLG_DISABLED;
    ULONG o1, o2, mw;

    begin("the state of a toggle-select gadget");
    o1 = object(&buttongclass, 0); o2 = object(&buttongclass, 0);
    link_to(o1, o2);
    mw = open_window(0, o1);
    native(o1)->Activation = native(o2)->Activation = GACT_TOGGLESELECT;
    m68k_write16(&ctx, o1 + M68K_GAD_FLAGS, GFLG_RELWIDTH);
    m68k_write16(&ctx, o2 + M68K_GAD_FLAGS, GFLG_RELWIDTH);
    native(o1)->Flags = native(o2)->Flags = all | GFLG_RELHEIGHT;
    check(flags_after(IDCMP_GADGETDOWN, mw, o1) == (all | GFLG_RELWIDTH), "comes with the press");
    check(m68k_read16(&ctx, o2 + M68K_GAD_FLAGS) == GFLG_RELWIDTH, "and goes to no other gadget");
    native(o1)->Flags = 0;
    check(flags_after(IDCMP_GADGETDOWN, mw, o1) == GFLG_RELWIDTH, "a second press takes it back");
    native(o1)->Flags = all;
    check(flags_after(IDCMP_GADGETUP, mw, o1) == (all | GFLG_RELWIDTH), "or it comes with the release");
    native(o1)->Flags = 0;
    check(flags_after(IDCMP_GADGETUP, mw, o1) == GFLG_RELWIDTH, "in both directions");
    native(o1)->Flags = all;
    check(flags_after(IDCMP_MOUSEMOVE, mw, o1) == (GFLG_DISABLED | GFLG_RELWIDTH), "other messages leave it");
    m68k_write32(&ctx, o1 + M68K_GAD_NEXT, 0);
    check(!message(mw, window(mw), native(o2)) && m68k_read16(&ctx, o2 + M68K_GAD_FLAGS) == GFLG_RELWIDTH,
          "a gadget the program's list does not name keeps its own");

    /* while (gadget->Flags & GFLG_SELECTED); must come to an end. */
    begin("the state of a button");
    o1 = object(&buttongclass, 0);
    mw = open_window(0, o1);
    native(o1)->Flags = GFLG_SELECTED | GFLG_RELHEIGHT;
    check(!flags_after(IDCMP_GADGETDOWN, mw, o1), "a press does not show it as selected");
    native(o1)->Flags = all;
    check(flags_after(IDCMP_GADGETDOWN, mw, o1) == GFLG_DISABLED, "only as disabled");
    m68k_write16(&ctx, o1 + M68K_GAD_FLAGS, all | GFLG_RELWIDTH);
    native(o1)->Flags = 0;
    check(flags_after(IDCMP_GADGETDOWN, mw, o1) == (GFLG_SELECTED | GFLG_RELWIDTH), "nor does it clear what is there");
    /* released and held again before the program takes the first message */
    native(o1)->Flags = GFLG_SELECTED;
    check(flags_after(IDCMP_GADGETUP, mw, o1) == GFLG_RELWIDTH, "a release does, also when it is held again");
    check(flags_after(IDCMP_GADGETDOWN, mw, o1) == GFLG_RELWIDTH, "and the next press leaves it so");

    begin("the state of an object of the program's class");
    o1 = object(&own_class, 0);
    mw = open_window(0, o1);
    for (unsigned i = 0; i < 2; i++)
    {
        const UWORD own = i ? GFLG_RELWIDTH : all | GFLG_RELWIDTH;

        native(o1)->Flags = i ? all : 0;
        m68k_write16(&ctx, o1 + M68K_GAD_FLAGS, own);
        check(flags_after(IDCMP_GADGETDOWN, mw, o1) == own && flags_after(IDCMP_GADGETUP, mw, o1) == own,
              "is what its class wrote");
    }
    native(o1)->Activation = GACT_TOGGLESELECT;
    for (unsigned i = 0; i < 4; i++)
    {
        const ULONG class = (i & 2) ? IDCMP_GADGETUP : IDCMP_GADGETDOWN;
        const UWORD own = (i & 1) ? GFLG_RELWIDTH : all | GFLG_RELWIDTH;

        native(o1)->Flags = (i & 1) ? all : 0;
        m68k_write16(&ctx, o1 + M68K_GAD_FLAGS, own);
        check(flags_after(class, mw, o1) == (own ^ GFLG_SELECTED), "but a toggle comes from its superclass");
    }
}

static void opening(void)
{
    ULONG o1, o2, c, mw;

    for (int form = 0; form < 2; form++)
    {
        begin(form ? "open with a NewWindow" : "open with tags");
        o1 = object(&buttongclass, 0); c = classic(); o2 = object(&own_class, 0);
        link_to(o1, c); link_to(c, o2);
        mw = form ? open_window(o1, 0) : open_window(0, o1);
        check(window_is(mw, LIST(o1, c, o2)), "the window gets the objects themselves");
        check(first(mw) == o1 && links_are(mw + M68K_WIN_FIRSTGADGET, LIST(o1, c, o2)),
              "the program finds its list in the window");
        check(message(mw, window(mw), native(o1)) == o1 && message(mw, window(mw), native(o2)) == o2 &&
              message(mw, window(mw), native(c)) == c, "messages name the program's gadgets");
        check(!message(mw, window(mw), system_gadget) && !message(mw, window(mw), NULL) &&
              !message(mw, window(mw), window(mw)), "and nothing else");
    }

    click_states();

    begin("open with more classic gadgets than the map holds");
    ULONG many[300];
    for (unsigned i = 0; i < 300; i++)
    {
        many[i] = classic();
        if (i) link_to(many[i - 1], many[i]);
    }
    mw = open_window(0, many[0]);
    check(ctx.num_gadmap == M68KEMU_MAX_GADGETS && links_are(mw + M68K_WIN_FIRSTGADGET, 300, many),
          "the program's links are not cut");

    begin("open with both lists");
    o1 = object(&buttongclass, 0); o2 = object(&buttongclass, 0); c = classic();
    link_to(o1, c); link_to(o2, 0);
    mw = open_window(o1, o2);
    check(window_is(mw, LIST(o2)) && first(mw) == o2, "the tag wins");
    check(!native(o1)->NextGadget && !ctx.num_gadmap && next(o1) == c, "the other list is left alone");

    begin("open with GadTools gadgets");
    ULONG root = gadtools(0, GENERIC_KIND, FALSE), slider = gadtools(root, SLIDER_KIND, TRUE);
    o1 = object(&buttongclass, slider);
    mw = open_window(0, slider);
    check(o1 && first(mw) == slider && next(slider) == o1, "a group is shown by its own gadget");
    check(native(slider)->NextGadget == native(o1), "with the object behind it");

    begin("open without gadgets");
    mw = open_window(0, 0);
    check(mw && !first(mw), "an empty list");
}

static void lists(void)
{
    ULONG o1, o2, o3, c, mw, other;

    begin("list calls");
    o1 = object(&buttongclass, 0); o2 = object(&buttongclass, 0); o3 = object(&buttongclass, 0); c = classic();
    mw = open_window(0, 0);
    link_to(o1, c); link_to(c, o2);
    check(add_list(mw, o1, -1, -1) == 1 && window_is(mw, LIST(o1, c, o2)) &&
          links_are(mw + M68K_WIN_FIRSTGADGET, LIST(o1, c, o2)), "AddGList adds objects and copies in order");
    check(add(mw, o3, 1) == 1 && window_is(mw, LIST(o3, o1, c, o2)) &&
          links_are(mw + M68K_WIN_FIRSTGADGET, LIST(o3, o1, c, o2)), "AddGadget puts an object in front");
    check(refreshes(mw, c, 2) && refreshes(mw, c, -1), "a copy is refreshed with what follows");
    adds = 0;
    check(add(mw, o1, 0) == -1 && add_list(mw, o2, 0, 1) == -1 && !adds &&
          window_is(mw, LIST(o3, o1, c, o2)), "an object in a window is not added again");

    check(remove_list(mw, o1, 2) == 2 && window_is(mw, LIST(o3, o2)) &&
          links_are(mw + M68K_WIN_FIRSTGADGET, LIST(o3, o2)), "RemoveGList takes an object and a copy");
    check(!native(o1)->NextGadget && !ctx.num_gadmap, "the object does not lead to the freed copy");
    check(message(mw, window(mw), native(o1)) == o1, "a queued message still names the removed object");
    removals = 0;
    check(remove_one(mw, o1) == -1 && remove_list(mw, o1, 1) == -1 && !removals,
          "an object outside the window is not removed");

    other = open_window(0, 0);
    link_to(o1, c); link_to(c, o3);
    check(add_list(other, o1, -1, -1) == 1 && window_is(other, LIST(o1, c)) && window_is(mw, LIST(o3, o2)),
          "a list ends at an object that is still in another window");
    check(links_are(other + M68K_WIN_FIRSTGADGET, LIST(o1, c)), "and so do the program's links");
    removals = 0;
    check(remove_one(mw, o1) == -1 && !removals && window_is(other, LIST(o1, c)),
          "an object of another window is not removed");
    check(remove_one(mw, o3) == 1 && remove_one(mw, o2) == 1 && !first(mw), "RemoveGadget empties the list");
    link_to(o2, o3); link_to(o3, o3);
    check(add_list(mw, o2, -1, -1) == 1 && window_is(mw, LIST(o2, o3)), "a ring is added once");

    begin("objects of other classes");
    o1 = object(&icclass, 0);
    check(!m68k_gadget_object(&ctx, o1), "an object that is no gadget is not linked");
    o2 = object(&own_class, 0);
    check(m68k_gadget_object(&ctx, o2) == native(o2), "a class without a name is looked through");
}

static void calls(void)
{
    ULONG o1, o2, c, mw, other;

    begin("calls on an object in a window");
    o1 = object(&buttongclass, 0); o2 = object(&buttongclass, 0); c = classic();
    link_to(o1, c);
    mw = open_window(0, o1);
    other = open_window(0, 0);
    check(refreshes(mw, o1, 1) && refreshes(mw, o1, 2) && refreshes(mw, o1, -1), "it is refreshed itself");
    check(!refreshes(other, o1, 1) && !refreshes(other, o1, -1) && !refreshed, "but not through another window");
    check(!refreshes(mw, o2, 1) && !refreshed, "nor when it is in none");

    m68k_write16(&ctx, o1 + M68K_GAD_FLAGS, GFLG_RELWIDTH);
    a[0] = o1; a[1] = mw; a[2] = 0;
    thunk_intuition_OffGadget_t(&ctx, NULL);
    check((native(o1)->Flags & GFLG_DISABLED) &&
          m68k_read16(&ctx, o1 + M68K_GAD_FLAGS) == (GFLG_DISABLED | GFLG_RELWIDTH),
          "OffGadget disables it and the program sees that");
    thunk_intuition_OnGadget_t(&ctx, NULL);
    check(!(native(o1)->Flags & GFLG_DISABLED) && m68k_read16(&ctx, o1 + M68K_GAD_FLAGS) == GFLG_RELWIDTH,
          "and OnGadget enables it");
    a[1] = other;
    thunk_intuition_OffGadget_t(&ctx, NULL);
    check(!(native(o1)->Flags & GFLG_DISABLED), "not through another window");
    a[0] = c; a[1] = mw;
    thunk_intuition_OffGadget_t(&ctx, NULL);
    check(gadget_native(&ctx, c)->Flags & GFLG_DISABLED, "a copy as before");
}

static void addresses(void)
{
    ULONG o1, o2, mw;

    begin("addresses in messages");
    o1 = object(&buttongclass, 0); o2 = object(&buttongclass, 0);
    mw = open_window(0, o1);
    struct Gadget *g = native(o2);
    check(message(mw, window(mw), g) == o2, "an object that is in no window keeps its address");
    check(!message(0, window(mw), g), "without a window copy there is none");
    /* o2 died without the bridge and a system gadget took its memory */
    g->NextGadget = window(mw)->FirstGadget;
    window(mw)->FirstGadget = g;
    check(!message(mw, window(mw), g), "a system gadget is not taken for an object that was there");
    check(message(mw, window(mw), native(o1)) == o1, "beside an object of the window");
    check(add(mw, classic(), -1) == 3 && next(o1) && first(mw) == o1, "nor linked into the program's list");

    /* the same object copied for a requester */
    struct Gadget *copy = gadget_copy(&ctx, o1);
    check(message(mw, window(mw), copy) == o1 && message(mw, window(mw), native(o1)) == o1,
          "a requester's copy has the address too");
    g = shadow_typed(&ctx, o1, SHADOW_BOBJ);
    check(message(mw, window(mw), g) == o1, "beside the object in the window");
    check(remove_one(mw, o1) == 2 && !window_has_gadget(window(mw), g), "removal takes the object, not the copy");
    check(gadget_native(&ctx, o1) == copy, "and the copy stays");
}

static void disposal(void)
{
    ULONG o1, o2, o3, c, mw, other;

    begin("disposal");
    o1 = object(&buttongclass, 0); o2 = object(&own_class, 0); o3 = object(&buttongclass, 0); c = classic();
    link_to(o1, c); link_to(c, o2);
    mw = open_window(0, o1);
    other = open_window(0, o3);
    dispose(o2);
    check(removals == 1 && window_is(mw, LIST(o1, c)) && links_are(mw + M68K_WIN_FIRSTGADGET, LIST(o1, c)),
          "an object leaves its window first");
    dispose(o3);
    check(removals == 2 && !window(other)->FirstGadget->NextGadget && !first(other), "from the window it is in");
    dispose(o1);
    check(window_is(mw, LIST(c)) && first(mw) == c, "and from the head");
    removals = 0;
    o1 = object(&buttongclass, 0);
    dispose(o1);
    check(!removals, "an object in no window needs no removal");

    begin("disposal in a window of a class");
    o1 = object(&buttongclass, 0);
    mw = open_window(0, o1);
    ctx.shadow_map[1].program_window = FALSE;
    check(ctx.shadow_map[1].m68k_addr == mw, "the window's record");
    m68k_gadget_detach(&ctx, o1, native(o1));
    check(!removals && window_is(mw, LIST(o1)), "the class removes its own gadgets");

    begin("disposal of an object the program's list does not name");
    o1 = object(&buttongclass, 0); o2 = object(&buttongclass, 0);
    open_window(0, o1);
    native(o1)->NextGadget = native(o2);
    m68k_gadget_detach(&ctx, o2, native(o2));
    m68k_gadget_detach(&ctx, 0, native(o1));
    m68k_gadget_detach(&ctx, o1, native(o2));
    check(!removals, "nothing is removed");

    begin("disposal after the close");
    o1 = object(&buttongclass, 0); o2 = object(&buttongclass, 0);
    link_to(o1, o2);
    mw = open_window(0, o1);
    close_window(mw);
    dispose(o2);
    check(!removals, "no window is looked at");
    mw = open_window(0, 0);
    check(remove_list(mw, o1, 2) == -1, "nor the old neighbour when the object is not in the window");
    link_to(o1, 0);
    mw = open_window(0, o1);
    check(window_is(mw, LIST(o1)), "and the object goes into a new one without its old neighbour");
}

static void freeing(void)
{
    ULONG root, b1, b2, o, c, mw;

    begin("FreeGadgets after a disposed object");
    root = gadtools(0, GENERIC_KIND, FALSE); b1 = gadtools(root, SLIDER_KIND, TRUE);
    o = object(&buttongclass, b1); b2 = gadtools(o, BUTTON_KIND, FALSE);
    check(links_are(root, LIST(b1, o, b2)), "the program's list");
    mw = open_window(0, root);
    check(window_is(mw, 0, NULL) == FALSE && first(mw) == root, "in the window");
    close_window(mw);
    link_to(b1, b2);
    dispose(o);
    free_gadgets(root);
    check(freed_gadgets == 4 && !ctx.num_gadmap, "the program's links are followed, not the native ones");

    begin("FreeGadgets with an object in the list");
    root = gadtools(0, GENERIC_KIND, FALSE); b1 = gadtools(root, BUTTON_KIND, FALSE);
    o = object(&buttongclass, b1); b2 = gadtools(o, BUTTON_KIND, FALSE);
    c = classic(); link_to(b2, c);
    mw = open_window(0, root);
    close_window(mw);
    free_gadgets(root);
    check(freed_gadgets == 3 && ctx.num_gadmap == 1 && native(o) && gadget_native(&ctx, c),
          "the object and the classic gadget are not GadTools'");
    dispose(o);

    begin("FreeGadgets after a refused close");
    root = gadtools(0, GENERIC_KIND, FALSE); b1 = gadtools(root, BUTTON_KIND, FALSE);
    o = object(&buttongclass, b1);
    mw = open_window(0, root);
    dispose(o);
    check(!native(b1)->NextGadget && links_are(mw + M68K_WIN_FIRSTGADGET, LIST(root, b1)),
          "disposal unlinks the object in the open window");
    free_gadgets(root);
    check(freed_gadgets == 2 && !ctx.num_gadmap, "each gadget is freed once");

    begin("FreeGadgets with a ring");
    root = gadtools(0, GENERIC_KIND, FALSE); b1 = gadtools(root, BUTTON_KIND, FALSE);
    b2 = gadtools(b1, BUTTON_KIND, FALSE);
    native(b2)->NextGadget = native(root);
    link_to(b2, root);
    free_gadgets(root);
    check(freed_gadgets == 3 && !ctx.num_gadmap, "each gadget is freed once");

    begin("FreeGadgets after a removal");
    root = gadtools(0, GENERIC_KIND, FALSE); b1 = gadtools(root, SLIDER_KIND, TRUE); b2 = gadtools(b1, BUTTON_KIND, FALSE);
    c = classic(); link_to(b2, c);
    o = gadtools(0, BUTTON_KIND, FALSE); link_to(c, o);
    mw = open_window(0, root);
    check(remove_list(mw, root, 3) == 1 && window_is(mw, LIST(c, o)), "the gadgets leave the window");
    free_gadgets(root);
    check(freed_gadgets == 4 && window_is(mw, LIST(c, o)), "the list ends where the removal cut it");

    begin("FreeGadgets of something else");
    o = object(&buttongclass, 0);
    free_gadgets(o); free_gadgets(classic()); free_gadgets(0);
    check(!freed_gadgets, "nothing is freed");
}

static void previous(void)
{
    ULONG root, b1, b2, o1, o2, o3, mw, tail = 0;

    begin("GA_Previous");
    o1 = object(&buttongclass, 0);
    o3 = object(&buttongclass, o1);
    o2 = object(&buttongclass, o1);
    check(links_are(o1, LIST(o2, o3)) && native(o1)->NextGadget == native(o2) &&
          native(o2)->NextGadget == native(o3), "an object goes between two objects");
    tail = classic(); link_to(o3, tail);
    o2 = object(&buttongclass, o3);
    check(links_are(o3, LIST(o2, tail)), "or before a classic gadget the program has linked");
    mw = open_window(0, o3);
    o1 = object(&buttongclass, o3);
    check(message(mw, window(mw), native(o1)) == o1 && first(mw) == o3, "or behind an object in a window");

    begin("GA_Previous with GadTools gadgets");
    root = gadtools(0, GENERIC_KIND, FALSE); b1 = gadtools(root, BUTTON_KIND, FALSE);
    o1 = object(&buttongclass, b1);
    check(o1 && next(b1) == o1, "an object goes behind the last one");
    b2 = gadtools(o1, SLIDER_KIND, TRUE);
    check(next(o1) == b2 && native(o1)->NextGadget == gadget_first(&ctx, native(b2)),
          "a gadget goes behind the object with its text");
    check(!object(&buttongclass, root), "an object does not go behind a gadget with a successor");
    mw = open_window(0, root);
    check(first(mw) == root && links_are(root, LIST(b1, o1, b2)), "the window shows the list");

    /* The 68k class at the end of the chain has forwarded OM_NEW itself. */
    struct GadgetHead head;
    begin("a splice that is already there");
    o1 = object(&buttongclass, 0); o2 = object(&buttongclass, o1);
    head.addr = o1; head.native = (struct ExtGadget *)native(o1);
    previous_out(&ctx, &head, o2, (Object *)native(o2));
    check(links_are(o1, LIST(o2)), "is not made twice");
}

int main(void)
{
    opening();
    lists();
    calls();
    addresses();
    disposal();
    freeing();
    previous();
    puts("Gadget objects passed");
    return EXIT_SUCCESS;
}
