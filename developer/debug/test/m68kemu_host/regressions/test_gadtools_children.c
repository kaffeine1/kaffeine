/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.
*/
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
typedef void *APTR;
typedef UBYTE *STRPTR;
typedef int BOOL;
#define TRUE 1
#define FALSE 0

#include "children_layout.inc"

struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size, num_gadmap;
    BOOL low_guard, stubs_in_rom, trace_calls;
    struct { ULONG cia_trace; } chipset;
    UWORD num_shadows;
    struct { ULONG m68k_addr; void *native_ptr; UWORD type; BOOL program_window, saved_addr_only; } shadow_map[1];
    GADMAP_DECL
};

enum { WINDOW = 0x400, ROOT = 0x500, SLIDER = 0x540, VIEW = 0x580, A = 0x600, B = 0x640,
       PICTURE = 0x680, POINTS = 0x6c0 };
static UBYTE memory[2048];
static struct M68KEmuContext ctx = { .mem = memory, .mem_size = sizeof(memory) };
static struct Window { struct Gadget *FirstGadget; } window;
static ULONG a[3], d[6];
#define THUNK_A(i) a[i]
#define THUNK_D(i) d[i]

static void check(BOOL ok, const char *what)
{
    if (!ok)
    {
        fprintf(stderr, "FAIL: %s\n", what);
        exit(EXIT_FAILURE);
    }
}

static APTR shadow_lookup(const struct M68KEmuContext *c, ULONG addr)
{
    return addr == WINDOW ? &window : NULL;
}

static struct Requester *requester_of_call(const struct M68KEmuContext *c, ULONG addr)
{
    return NULL;
}

/* Each block carries its size, which the free has to give again. */
union block { size_t size; long double align; };
static unsigned blocks;

static APTR alloc_mem(size_t size)
{
    union block *b = calloc(1, sizeof(*b) + size);
    if (!b) abort();
    b->size = size;
    blocks++;
    return b + 1;
}

static void free_mem(APTR p, size_t size)
{
    union block *b = (union block *)p - 1;
    check(b->size == size, "a block is freed with the size it was allocated with");
    blocks--;
    free(b);
}

#define AllocMem(size, flags) alloc_mem(size)
#define FreeMem(p, size) free_mem(p, size)
#define AROS_WORD2BE(w) (w)
#define bug(...) abort()
#define m68k_low_write_trap(...) abort()
#define translate_intuitext(...) abort()
#define free_intuitext_chain(...) abort()
#define M68KEmu_HeapAlloc(...) (abort(), 0UL)
#define gt_strinfo_sync_one(...) abort()
#define gt_labels_drop(...) ((void)0)
#define gt_disp_drop(...) ((void)0)
#define gadgets_sync_back(...) ((void)0)
#define m68k_windowptr_in shadow_lookup
#define requester_add_glist(...) (abort(), (IPTR)-1)

static unsigned mirrors_freed, nodes_freed;
static const struct Gadget *released[8];

static void M68KEmu_HeapFree(const struct M68KEmuContext *c, ULONG addr, ULONG size)
{
    check(size == M68K_SIZEOF_GADGET, "mirror size");
    mirrors_freed++;
}

static void FreeGadgets(const struct Gadget *g)
{
    nodes_freed = 0;
    while (g && nodes_freed < sizeof(released) / sizeof(released[0]))
    {
        released[nodes_freed++] = g;
        g = g->NextGadget;
    }
    check(!g, "free terminates");
}

/* Script the link changed by Intuition and record the actual arguments.
   The fixture supplies the native position independently of the bridge. */
static struct Gadget **slot, *remaining;
static const struct Gadget *called;
static LONG count, position;
static UWORD native_position;

static UWORD AddGList(const struct Window *w, struct Gadget *g, LONG pos, LONG n,
                      const struct Requester *r)
{
    called = g;
    count = n;
    position = pos;
    *slot = g;
    return native_position;
}

static UWORD RemoveGList(const struct Window *w, const struct Gadget *g, LONG n)
{
    called = g;
    count = n;
    *slot = remaining;
    return native_position;
}

#define AddGadget(w, g, pos) AddGList(w, g, pos, 1, NULL)
#define RemoveGadget(w, g) RemoveGList(w, g, 1)
/* No object is in the lists here. */
#define m68k_gadget_object(ctx, mg) ((struct Gadget *)NULL)
void m68k_gadget_detach(struct M68KEmuContext *ctx, ULONG mo, APTR object);

static void RefreshGList(const struct Gadget *g, const struct Window *w,
                         const struct Requester *r, LONG n)
{
    called = g;
    count = n;
}

#define NewModifyProp(g, w, r, flags, hp, vp, hb, vb, n) RefreshGList(g, w, r, n)

#include "children_thunks.inc"

static void create_slider(struct Gadget *root, struct Gadget *level, struct Gadget *slider)
{
    check(gt_mirror(&ctx, root, 0, GENERIC_KIND, ROOT) == ROOT, "context mirror");
    root->NextGadget = level;
    level->NextGadget = slider;
    check(gt_mirror(&ctx, slider, ROOT, SLIDER_KIND, SLIDER) == SLIDER, "slider mirror");
    check(m68k_read32(&ctx, ROOT) == SLIDER && !gadget_m68k(&ctx, level),
          "only the slider has a mirror after the context");
}

static void handover(void)
{
    struct Gadget root = {0}, level = {0}, slider = {0};
    create_slider(&root, &level, &slider);
    check(gadgets_from_m68k(&ctx, ROOT, -1) == &root && root.NextGadget == &level &&
          level.NextGadget == &slider && !slider.NextGadget, "window retains level text");
    a[0] = ROOT;
    thunk_gadtools_FreeGadgets_g(&ctx, NULL);
    check(nodes_freed == 3 && released[0] == &root && released[1] == &level &&
          released[2] == &slider && mirrors_freed == 2 && !ctx.num_gadmap,
          "native free reaches level text and both mirrors are released");
}

static void one_gadget(BOOL single)
{
    struct Gadget root = {0}, level = {0}, slider = {0};
    create_slider(&root, &level, &slider);
    slot = &window.FirstGadget;
    native_position = 0;
    remaining = NULL;
    a[0] = WINDOW;
    a[1] = SLIDER;
    d[0] = 0;
    d[1] = 1;
    if (single) thunk_intuition_AddGadget_t(&ctx, NULL);
    else thunk_intuition_AddGList_t(&ctx, NULL);
    check(called == &level && count == 2 && position == 0 && level.NextGadget == &slider &&
          m68k_read32(&ctx, WINDOW + M68K_WIN_FIRSTGADGET) == SLIDER,
          "add one includes the prefix and writes the visible head");

    a[0] = SLIDER;
    a[1] = WINDOW;
    d[0] = 1;
    called = NULL;
    thunk_intuition_RefreshGList_t(&ctx, NULL);
    check(called == &level && count == 2, "refresh one includes level text");
    thunk_intuition_RefreshGadgets_t(&ctx, NULL);
    check(called == &level && count == -1, "refresh through end starts at level text");

    a[0] = WINDOW;
    a[1] = SLIDER;
    if (single) thunk_intuition_RemoveGadget_t(&ctx, NULL);
    else thunk_intuition_RemoveGList_t(&ctx, NULL);
    check(called == &level && count == 2 && !window.FirstGadget, "remove one includes level text");
    a[0] = ROOT;
    thunk_gadtools_FreeGadgets_g(&ctx, NULL);
    check(nodes_freed == 3 && released[1] == &level && !ctx.num_gadmap, "free after remove");
}

/* The code under test rewrites the links through the gadget map. */
static int list_ends(const struct Gadget *g)
{
    return !g->NextGadget;
}

static void mixed(void)
{
    struct Gadget root = {0}, level = {0}, slider = {0}, view = {0};
    struct Gadget prop = { .NextGadget = &view }, dec = { .NextGadget = &prop };
    struct Gadget inc = { .NextGadget = &dec };
    struct Gadget *left, *right;
    m68k_write16(&ctx, A + M68K_GAD_TYPE, GTYP_PROPGADGET);
    m68k_write16(&ctx, B + M68K_GAD_TYPE, GTYP_BOOLGADGET);
    m68k_write32(&ctx, A, B);
    left = gadgets_from_m68k(&ctx, A, -1);
    right = gadget_native(&ctx, B);
    check(left && right && left->NextGadget == right && !right->NextGadget, "plain list");
    m68k_write32(&ctx, B, A);
    check(gadgets_from_m68k(&ctx, A, 3) == left && left->NextGadget == right &&
          !right->NextGadget, "a repeated address cannot create a native cycle");
    m68k_write32(&ctx, B, 0);
    m68k_write32(&ctx, A, 0);
    check(gadgets_from_m68k(&ctx, A, -1) == left && !left->NextGadget, "shortened plain list");

    create_slider(&root, &level, &slider);
    slider.NextGadget = &inc;
    check(gt_mirror(&ctx, &view, SLIDER, LISTVIEW_KIND, VIEW) == VIEW, "listview mirror");
    m68k_write32(&ctx, ROOT, VIEW);
    m68k_write32(&ctx, VIEW, A);
    m68k_write32(&ctx, A, SLIDER);
    m68k_write32(&ctx, SLIDER, 0);
    check(gadgets_from_m68k(&ctx, ROOT, -1) == &root && root.NextGadget == &inc &&
          inc.NextGadget == &dec && dec.NextGadget == &prop && prop.NextGadget == &view &&
          view.NextGadget == left && left->NextGadget == &level && level.NextGadget == &slider &&
          list_ends(&slider), "reordered mixed list moves both prefixes");
    m68k_write32(&ctx, ROOT, A);
    slot = &window.FirstGadget;
    native_position = 0;
    a[0] = WINDOW;
    a[1] = ROOT;
    d[0] = (ULONG)-1;
    d[1] = 3;
    thunk_intuition_AddGList_t(&ctx, NULL);
    check(called == &root && count == 4 && position == -1 && root.NextGadget == left &&
          left->NextGadget == &level && list_ends(&slider), "omitted listview takes its children");

    a[0] = A;
    a[1] = WINDOW;
    d[5] = 2;
    thunk_intuition_NewModifyProp_t(&ctx, NULL);
    check(called == left && count == 3, "prop refresh spans the following slider");
    slot = &slider.NextGadget;
    native_position = 4;
    a[0] = WINDOW;
    a[1] = B;
    d[0] = 3;
    check(thunk_intuition_AddGadget_t(&ctx, NULL) == 3 && position == 4 && called == right &&
          count == 1 && m68k_read32(&ctx, SLIDER) == B, "add after slider translates both positions");
    remaining = NULL;
    count = 0;
    check(thunk_intuition_RemoveGadget_t(&ctx, NULL) == 3 && count == 1 &&
          !slider.NextGadget && !gadget_native(&ctx, B),
          "remove returns program position and releases plain copy");

    m68k_write32(&ctx, VIEW, 0);
    a[1] = VIEW;
    d[1] = 1;
    check(thunk_intuition_AddGList_t(&ctx, NULL) == 3 && position == 4 && called == &inc &&
          count == 4 && m68k_read32(&ctx, SLIDER) == VIEW, "add listview with arrows and prop");
    slot = &window.FirstGadget;
    remaining = &inc;
    native_position = 0;
    a[1] = ROOT;
    d[0] = 3;
    thunk_intuition_RemoveGList_t(&ctx, NULL);
    check(count == 4 && called == &root && !gadget_native(&ctx, A) &&
          root.NextGadget == &level && !slider.NextGadget, "mixed removal stops before listview");
    a[0] = ROOT;
    thunk_gadtools_FreeGadgets_g(&ctx, NULL);
    check(nodes_freed == 3 && released[1] == &level && ctx.num_gadmap == 1,
          "free skips released classic copy and leaves attached listview");
    window.FirstGadget = NULL;
    a[0] = VIEW;
    thunk_gadtools_FreeGadgets_g(&ctx, NULL);
    check(nodes_freed == 4 && released[0] == &inc && released[3] == &view && !ctx.num_gadmap,
          "free from a listview mirror includes its prefix");
}

/* The copy of a classic gadget with a picture and a select picture, both
   borders or both images, is released by the two removal calls. */
static void pictures(BOOL single, BOOL image)
{
    const unsigned before = blocks;
    const struct Gadget *g;

    memset(memory + A, 0, M68K_SIZEOF_GADGET);
    memset(memory + PICTURE, 0, 0x60);
    m68k_write16(&ctx, A + M68K_GAD_TYPE, GTYP_BOOLGADGET);
    m68k_write16(&ctx, A + M68K_GAD_FLAGS, GFLG_GADGHIMAGE | (image ? GFLG_GADGIMAGE : 0));
    m68k_write32(&ctx, A + M68K_GAD_RENDER, PICTURE);
    m68k_write32(&ctx, A + M68K_GAD_SELRENDER, PICTURE);
    if (image)
    {
        m68k_write16(&ctx, PICTURE + 4, 16);
        m68k_write16(&ctx, PICTURE + 6, 2);
        m68k_write16(&ctx, PICTURE + 8, 1);
        m68k_write32(&ctx, PICTURE + 10, POINTS);
    }
    else
    {
        memory[PICTURE + 7] = 2;
        m68k_write32(&ctx, PICTURE + 8, POINTS);
    }
    slot = &window.FirstGadget;
    remaining = NULL;
    native_position = 0;
    a[0] = WINDOW;
    a[1] = A;
    d[0] = 0;
    d[1] = 1;
    thunk_intuition_AddGList_t(&ctx, NULL);
    g = gadget_native(&ctx, A);
    check(g && g->GadgetRender && g->SelectRender && blocks == before + 5, "both pictures are copied");
    d[0] = 1;
    if (single) thunk_intuition_RemoveGadget_t(&ctx, NULL);
    else thunk_intuition_RemoveGList_t(&ctx, NULL);
    check(blocks == before && !gadget_native(&ctx, A), "removal frees both pictures");
}

int main(void)
{
    handover();
    one_gadget(FALSE);
    one_gadget(TRUE);
    mixed();
    for (int i = 0; i < 4; i++)
        pictures(i & 1, i >> 1);
    puts("GadTools child lists passed");
    return EXIT_SUCCESS;
}
