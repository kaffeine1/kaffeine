/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.
*/
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t UBYTE;
typedef uint16_t UWORD;
typedef int16_t WORD;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uintptr_t IPTR;
typedef intptr_t SIPTR;
typedef void *APTR;
typedef UBYTE *STRPTR;
typedef int BOOL;
#define TRUE 1
#define FALSE 0

#include "lists_layout.inc"

struct Window { struct Gadget *FirstGadget; };
struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size, num_gadmap;
    BOOL low_guard, stubs_in_rom, trace_calls, shadow_full_logged;
    UWORD num_shadows, num_requesters, num_ended_requesters;
    struct { ULONG m68k_addr; void *native_ptr; UWORD type; BOOL program_window, saved_addr_only; } shadow_map[M68KEMU_MAX_SHADOWS];
    GADMAP_DECL
};

enum { GENERATED_WINDOW = 136, WINDOW = 0x400, OTHER = 0x480, REQ = 0x500, SLIDER = 0x580,
       A = 0x600, B = 0x640, C = 0x680, D = 0x6c0, SI = 0x700, BUF = 0x740, PI = 0x780 };
static UBYTE memory[2048];
static struct M68KEmuContext ctx = { .mem = memory, .mem_size = sizeof(memory) };
static struct Window window = {0};
static ULONG a[3], d[2];
static unsigned failures, adds;
#define THUNK_A(i) a[i]
#define THUNK_D(i) d[i]
#define AllocMem(size, flags) calloc(1, (size))
#define FreeMem(p, size) free(p)
#define bug(...) abort()
#define m68k_log(...) abort()
#define m68k_low_write_trap(...) abort()
#define image_from_m68k(...) (abort(), NULL)
#define border_from_m68k(...) (abort(), NULL)
#define image_free(...) abort()
#define border_free(p) free(p)
#define translate_intuitext(...) abort()
#define free_intuitext_chain(...) abort()

static void check(BOOL ok, const char *what)
{
    if (!ok)
    {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

/* Supply the native link and result for each call independently of the
   arguments recorded here. A missing requester must not corrupt the setup. */
static struct Gadget **slot;
static const struct Requester *target;
static LONG position, count;
static UWORD result;

static UWORD AddGList(const struct Window *w, struct Gadget *g, LONG pos, LONG n,
                      const struct Requester *req)
{
    adds++;
    target = req;
    position = pos;
    count = n;
    if (result != (UWORD)-1)
    {
        g->NextGadget = *slot;
        *slot = g;
    }
    return result;
}

/* The type of a Window record made by a generated call. */
struct M68KStructLayout { UWORD shadow_type; };
static const struct M68KStructLayout *shadow_find_layout(const char *name)
{
    static const struct M68KStructLayout layout = { GENERATED_WINDOW };
    return &layout;
}
#define AddGadget(w, g, pos) AddGList(w, g, pos, 1, NULL)
static UWORD RemoveGadget(const struct Window *w, const struct Gadget *g) { abort(); }
/* No object is in the lists here. */
#define m68k_gadget_object(ctx, mg) ((struct Gadget *)NULL)
void m68k_gadget_detach(struct M68KEmuContext *ctx, ULONG mo, APTR object);

#include "lists_thunks.inc"

static IPTR add(ULONG mr, ULONG mg, WORD pos)
{
    a[0] = WINDOW;
    a[1] = mg;
    a[2] = mr;
    d[0] = (UWORD)pos;
    d[1] = 1;
    return thunk_intuition_AddGList_t(&ctx, NULL);
}

static void requester_list(void)
{
    struct Gadget slider = {0}, level = { .NextGadget = &slider };
    window.FirstGadget = &level;
    ctx.gadmap[0].native = &slider;
    ctx.gadmap[0].first = &level;
    ctx.gadmap[0].children = 1;
    ctx.gadmap[0].gt = 1;
    ctx.gadmap[0].m68k = SLIDER;
    ctx.num_gadmap = 1;
    /* A window sync would replace the sentinel and expand position one. */
    m68k_write32(&ctx, WINDOW + M68K_WIN_FIRSTGADGET, 0x1234);
    m68k_write32(&ctx, REQ + M68K_REQ_GADGET, A);
    m68k_write16(&ctx, A + M68K_GAD_TYPE, GTYP_BOOLGADGET);
    struct Requester *req = requester_create(&ctx, REQ, WINDOW, &window);
    if (!req || !req->ReqGadget || requester_of_call(&ctx, REQ) != req) abort();
    req->Flags |= REQACTIVE;
    struct M68KClassicRequester *twin = requester_twin(&ctx, REQ);
    m68k_write16(&ctx, B + M68K_GAD_TYPE, GTYP_BOOLGADGET | GTYP_REQGADGET);
    m68k_write32(&ctx, B, A);
    slot = &req->ReqGadget->NextGadget;
    result = (UWORD)-1;
    check((UWORD)add(REQ, B, 1) == result && adds == 1 && !*slot &&
          !gadget_native(&ctx, B) && twin->num_gadgets == 1 && m68k_read32(&ctx, B) == A,
          "failed insertion releases the new copy and preserves the old list");
    result = 1;
    IPTR r = add(REQ, B, 1);
    check(target == req && count == 1 && position == 1 && r == 1,
          "A2 and both positions use the requester");
    check(*slot && ((*slot)->GadgetType & GTYP_REQGADGET) &&
          m68k_read32(&ctx, A) == B && !m68k_read32(&ctx, B),
          "counted insertion updates the predecessor and terminator");

    m68k_write16(&ctx, C + M68K_GAD_TYPE, GTYP_PROPGADGET | GTYP_REQGADGET);
    m68k_write32(&ctx, C + M68K_GAD_SPECIAL, PI);
    slot = &req->ReqGadget;
    result = 0;
    check(add(REQ, C, 0) == 0 && target == req && *slot == gadget_native(&ctx, C) &&
          m68k_read32(&ctx, REQ + M68K_REQ_GADGET) == C && m68k_read32(&ctx, C) == A,
          "head insertion updates ReqGadget and NextGadget");
    check(window.FirstGadget == gadget_first(&ctx, &slider) && level.NextGadget == &slider &&
          m68k_read32(&ctx, WINDOW + M68K_WIN_FIRSTGADGET) == 0x1234,
          "the window and its mirror stay untouched");
    check(twin->num_gadgets == 3, "the requester owns all three copies");
    adds = 0;
    m68k_write16(&ctx, D + M68K_GAD_TYPE, GTYP_BOOLGADGET | GTYP_REQGADGET);
    check((UWORD)add(REQ, C, 0) == (UWORD)-1 && !adds, "a mapped gadget is refused");
    m68k_write32(&ctx, A + M68K_GAD_TEXT, SI);
    check((UWORD)add(REQ, D, 0) == (UWORD)-1 && !adds && twin->num_gadgets == 3,
          "a requester with replaced texts is refused");
    m68k_write32(&ctx, A + M68K_GAD_TEXT, 0);
    req->Flags &= ~REQACTIVE;
    requester_end_state(&ctx, REQ, twin);
    check((UWORD)add(REQ, D, 0) == (UWORD)-1 && !adds && !gadget_native(&ctx, D),
          "an ended requester is refused");
    check(requester_show_again(&ctx, REQ, WINDOW, &window, twin) == req,
          "the retained twin accepts its updated list");
    requesters_close_window(&ctx, WINDOW);
    check(ctx.num_gadmap == 1 && !ctx.num_requesters, "only the slider remains");
    ctx.num_gadmap = 0;
    window.FirstGadget = NULL;
}

static void window_list(void)
{
    memset(memory, 0, sizeof(memory));
    slot = &window.FirstGadget;
    result = 0;
    for (unsigned i = 0; i < 2; i++)
    {
        m68k_write16(&ctx, A + M68K_GAD_TYPE, GTYP_BOOLGADGET);
        check(add(i ? OTHER : 0, A, 0) == 0 && !target &&
              m68k_read32(&ctx, WINDOW + M68K_WIN_FIRSTGADGET) == A,
              "null or unknown A2 selects the window");
        gadget_unmap(&ctx, window.FirstGadget);
        window.FirstGadget = NULL;
    }
}

static void window_argument(void)
{
    static struct Window other;
    memset(memory, 0, sizeof(memory));
    m68k_write16(&ctx, A + M68K_GAD_TYPE, GTYP_BOOLGADGET);
    slot = &other.FirstGadget;
    result = 0;
    for (unsigned i = 0; i < 2; i++)
    {
        IPTR (*call)(struct M68KEmuContext *, void *) =
            i ? thunk_intuition_AddGadget_t : thunk_intuition_AddGList_t;
        a[0] = OTHER;
        a[1] = A;
        a[2] = 0;
        d[0] = 0;
        d[1] = 1;
        adds = 0;
        shadow_register(&ctx, OTHER, &other, M68K_SHADOW_SCREEN);
        check((UWORD)call(&ctx, NULL) == (UWORD)-1 && !adds && !ctx.num_gadmap &&
              !m68k_read32(&ctx, OTHER + M68K_WIN_FIRSTGADGET),
              i ? "AddGadget refuses an A0 that is no window" : "AddGList refuses an A0 that is no window");
        while (ctx.num_gadmap) gadget_unmap(&ctx, ctx.gadmap[0].native);
        other.FirstGadget = NULL;
        m68k_write32(&ctx, OTHER + M68K_WIN_FIRSTGADGET, 0);
        shadow_remove(&ctx, OTHER);
        shadow_register(&ctx, OTHER, &other, GENERATED_WINDOW);
        adds = 0;
        check(!call(&ctx, NULL) && adds == 1 && m68k_read32(&ctx, OTHER + M68K_WIN_FIRSTGADGET) == A,
              "a window record of a generated call is a window");
        while (ctx.num_gadmap) gadget_unmap(&ctx, ctx.gadmap[0].native);
        other.FirstGadget = NULL;
        m68k_write32(&ctx, OTHER + M68K_WIN_FIRSTGADGET, 0);
        shadow_remove(&ctx, OTHER);
    }
}

/* The twin comes straight from requester_create() and is not active. No
   Request() or SetDMRequest() is called here. */
static void two_windows(void)
{
    static struct Window other;
    memset(memory, 0, sizeof(memory));
    shadow_register(&ctx, OTHER, &other, M68K_SHADOW_WINDOW);
    m68k_write32(&ctx, REQ + M68K_REQ_GADGET, A);
    m68k_write16(&ctx, A + M68K_GAD_TYPE, GTYP_BOOLGADGET);
    m68k_write16(&ctx, B + M68K_GAD_TYPE, GTYP_BOOLGADGET | GTYP_REQGADGET);
    struct Requester *req = requester_create(&ctx, REQ, WINDOW, &window);
    if (!req || (req->Flags & REQACTIVE)) abort();

    slot = &other.FirstGadget;
    result = 0;
    adds = 0;
    a[0] = OTHER;
    a[1] = B;
    a[2] = REQ;
    d[0] = 0;
    d[1] = 1;
    check((UWORD)thunk_intuition_AddGList_t(&ctx, NULL) == (UWORD)-1 && !adds && !gadget_native(&ctx, B) &&
          !m68k_read32(&ctx, OTHER + M68K_WIN_FIRSTGADGET) &&
          m68k_read32(&ctx, REQ + M68K_REQ_GADGET) == A,
          "a requester of another window is refused");
    if (gadget_native(&ctx, B)) gadget_unmap(&ctx, gadget_native(&ctx, B));
    m68k_write32(&ctx, B, 0);

    slot = &req->ReqGadget;
    check(!add(REQ, B, 0) && target == req && m68k_read32(&ctx, REQ + M68K_REQ_GADGET) == B &&
          m68k_read32(&ctx, B) == A && !m68k_read32(&ctx, WINDOW + M68K_WIN_FIRSTGADGET),
          "an inactive requester takes the gadget");
    requesters_close_window(&ctx, WINDOW);
    check(!ctx.num_gadmap && !ctx.num_requesters, "the requester's copies are gone");
    shadow_remove(&ctx, OTHER);
}

int main(void)
{
    shadow_register(&ctx, WINDOW, &window, M68K_SHADOW_WINDOW);
    if (requester_window(&ctx, WINDOW) != &window) abort();
    requester_list();
    if (failures) return EXIT_FAILURE;
    window_list();
    window_argument();
    if (failures) return EXIT_FAILURE;
    two_windows();
    if (failures) return EXIT_FAILURE;
    puts("Classic gadget lists passed");
    return EXIT_SUCCESS;
}
