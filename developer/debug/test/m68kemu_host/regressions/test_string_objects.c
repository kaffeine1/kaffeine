/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    The StringInfo that a program finds behind the stand-in of a string
    gadget object: its creation, the copy of one object and of those in a
    window's list, and the return of WM_HANDLEINPUT. The classes, objects and
    windows are models. Native texts have blocks of exactly their size, and
    what is gone is really freed, except where the bridge may still read the
    object itself, so that the sanitizer sees any other access.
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
typedef void *APTR;
typedef UBYTE *STRPTR;
typedef int BOOL;
#define TRUE 1
#define FALSE 0

#include "strings_layout.inc"

struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size;
    BOOL low_guard, stubs_in_rom, trace_calls, shadow_full_logged;
    char program_name[16];
    UWORD num_shadows;
    struct { ULONG m68k_addr; void *native_ptr; UWORD type; BOOL saved_addr_only; } shadow_map[M68KEMU_MAX_SHADOWS];
    struct M68KBoopsiObj bobjs[M68KEMU_MAX_BOBJS];
    UWORD strinfo_top;
};

typedef struct IClass { struct IClass *cl_Super; const char *cl_ID; } Class;
typedef void Object;
/* As in the native system, the class lies before the object, and the
   StringInfo of strgclass in the object's own memory. */
struct string_object { Class *cl; struct Gadget g; struct StringInfo si; };
struct Window { struct Gadget *FirstGadget; };
struct window_object { Class *cl; struct Window *window; };
#define OCLASS(o) (((Class **)(o))[-1])
typedef struct { ULONG MethodID; } *Msg;
struct opGet { ULONG MethodID, opg_AttrID; IPTR *opg_Storage; };
struct M68KClassRec { ULONG body; };

static UBYTE memory[0x100000];
static struct M68KEmuContext ctx;
static ULONG heap, heap_limit, last_size;
static unsigned checks;

static void check(BOOL ok, const char *what)
{
    checks++;
    if (ok) return;
    fprintf(stderr, "FAIL: %s\n", what);
    exit(EXIT_FAILURE);
}

/* Blocks lie one behind the other, with a gap of 0xee, and hold rubbish
   unless they are asked for cleared. */
static ULONG M68KEmu_HeapAlloc(struct M68KEmuContext *c, ULONG size, ULONG flags)
{
    ULONG addr = heap;

    if (size > heap_limit) return 0;
    last_size = size;
    heap += (size + 15) & ~7u;
    if (heap > sizeof(memory)) abort();
    memset(memory + addr, (flags & MEMF_CLEAR) ? 0 : 0xcc, size);
    memset(memory + addr + size, 0xee, heap - addr - size);
    return addr;
}
#define M68KEmu_HeapFree(...) abort()
#define m68k_low_write_trap(...) abort()
#define m68k_log(...) abort()
#define bug(...) abort()

static void *zeroed(size_t size)
{
    void *p = calloc(1, size);
    if (!p) abort();
    return p;
}

static Class rootclass = { NULL, "rootclass" }, gadgetclass = { &rootclass, "gadgetclass" };
static Class buttongclass = { &gadgetclass, "buttongclass" }, strgclass = { &gadgetclass, "strgclass" };
static Class string_gadget = { &strgclass, "string.gadget" }, own_string = { &string_gadget, NULL };
static Class window_class = { &rootclass, "window.class" }, own_window = { &window_class, NULL };

/* A class of the program has 8 bytes of its own behind the body. */
static struct M68KClassRec own_record = { O_BODY + 8 };
static struct M68KClassRec *class_rec(const struct M68KEmuContext *c, const Class *cl)
{
    return cl == &own_string ? &own_record : NULL;
}
#define m68k_class_of(ctx, cl) 0x100

/* WM_HANDLEINPUT handles what the user did before it returns. */
static void (*input)(void);
static unsigned asked;
static IPTR DoMethod(Object *o, ULONG method, WORD *code)
{
    check(method == WM_HANDLEINPUT, "the program's method is the one sent");
    if (input) input();
    *code = 7;
    return 0x20001;
}

/* window.class answers for its own window, whatever a class above it does. */
static IPTR CoerceMethodA(const Class *cl, Object *o, Msg msg)
{
    const struct opGet *get = (const struct opGet *)msg;

    asked++;
    check(cl == &window_class && get->MethodID == OM_GET && get->opg_AttrID == WINDOW_Window,
          "window.class itself is asked for its window");
    *get->opg_Storage = (IPTR)((struct window_object *)((Class **)o - 1))->window;
    return TRUE;
}

/* another file of the bridge has the one the other calls */
void m68k_string_object_out(struct M68KEmuContext *ctx, const struct M68KBoopsiObj *b);

#include "strings_bridge.inc"

/* ---- the program ---- */
static void reset(void)
{
    memset(&ctx, 0, sizeof(ctx));
    memset(memory, 0, sizeof(memory));
    ctx.mem = memory;
    ctx.mem_size = sizeof(memory);
    heap = 0x8000;
    heap_limit = sizeof(memory);
    input = NULL;
    asked = 0;
}

static STRPTR text_block(const char *text, size_t size)
{
    STRPTR p = zeroed(size);
    memcpy(p, text, strnlen(text, size - 1));
    return p;
}

static struct string_object *string_new(Class *cl, const char *text, WORD maxc)
{
    struct string_object *s = zeroed(sizeof(*s));

    s->cl = cl;
    s->si.Buffer = text_block(text, maxc);
    s->si.UndoBuffer = text_block("undo", maxc);
    s->si.MaxChars = maxc;
    s->g.SpecialInfo = &s->si;
    return s;
}

static void type(struct string_object *s, const char *text)
{
    memcpy(s->si.Buffer, text, strnlen(text, s->si.MaxChars - 1) + 1);
    s->si.NumChars = (WORD)strnlen(text, s->si.MaxChars - 1);
}

static ULONG word(ULONG a) { return memory[a] << 8 | memory[a + 1]; }
static ULONG info_of(ULONG mo) { return m68k_read32(&ctx, mo + G_SPECIALINFO); }
static ULONG buffer_of(ULONG mo) { return m68k_read32(&ctx, info_of(mo) + M68K_SI_BUFFER); }
static ULONG undo_of(ULONG mo) { return m68k_read32(&ctx, info_of(mo) + M68K_SI_UNDOBUFFER); }
static BOOL reads(ULONG a, const char *text) { return a && !strncmp((const char *)memory + a, text, 256); }
static struct M68KBoopsiObj *record_of(ULONG mo)
{
    for (int i = 0; i < M68KEMU_MAX_BOBJS; i++)
        if (ctx.bobjs[i].m68k == mo) return &ctx.bobjs[i];
    return NULL;
}
static ULONG shown(struct string_object *s) { return m68k_object_of(&ctx, &s->g); }

static void creation(void)
{
    reset();
    struct string_object *s = string_new(&string_gadget, "abc", 31);
    ULONG mo = shown(s), si = info_of(mo);

    check(mo && si == mo + O_BODY && last_size == O_HEADER + O_BODY + M68K_SIZEOF_STRINGINFO + 64,
          "the StringInfo and two even texts follow the body");
    check(buffer_of(mo) == si + M68K_SIZEOF_STRINGINFO && undo_of(mo) == buffer_of(mo) + 32,
          "Buffer and UndoBuffer name the copies");
    check(reads(buffer_of(mo), "abc") && reads(undo_of(mo), "undo"), "the copies hold the initial texts");
    check(word(si + M68K_SI_MAXCHARS) == 31 && !m68k_read32(&ctx, si + 24) && !m68k_read32(&ctx, si + 32),
          "MaxChars is shown, Extension and AltKeyMap are 0");
    check(shown(s) == mo && info_of(mo) == si, "the addresses stay with the object");

    s->si = (struct StringInfo){ .Buffer = s->si.Buffer, .UndoBuffer = s->si.UndoBuffer, .MaxChars = 31,
                                 .BufferPos = 1, .DispPos = 2, .UndoPos = 3, .NumChars = 4, .DispCount = 5,
                                 .CLeft = 6, .CTop = 7, .LongInt = -8, .Extension = (APTR)&s->si };
    m68k_write32(&ctx, mo + G_SPECIALINFO, 0x1234);
    m68k_string_object_out(&ctx, record_of(mo));
    check(info_of(mo) == 0x1234, "what the program stores in SpecialInfo later stays");
    check(word(si + M68K_SI_BUFFERPOS) == 1 && word(si + M68K_SI_DISPPOS) == 2 && word(si + M68K_SI_UNDOPOS) == 3 &&
          word(si + M68K_SI_NUMCHARS) == 4 && word(si + M68K_SI_DISPCOUNT) == 5 && word(si + M68K_SI_CLEFT) == 6 &&
          word(si + M68K_SI_CTOP) == 7 && m68k_read32(&ctx, si + M68K_SI_LONGINT) == (ULONG)-8 &&
          !m68k_read32(&ctx, si + 24), "every number is copied, no native pointer");

    s = string_new(&own_string, "mine", 8);
    mo = shown(s);
    check(info_of(mo) == mo + own_record.body && reads(buffer_of(mo), "mine"),
          "the data of a program's class keeps its place before the copy");
    s = zeroed(sizeof(*s));
    s->cl = &buttongclass;
    mo = shown(s);
    check(mo && !info_of(mo) && last_size == O_HEADER + O_BODY, "a button has no StringInfo");
    s = zeroed(sizeof(*s));
    s->cl = &strgclass;
    mo = shown(s);
    check(mo && !info_of(mo) && last_size == O_HEADER + O_BODY, "nor has a string object that has none itself");
}

static void creation_without_room(void)
{
    struct string_object *s = string_new(&strgclass, "abc", 32);

    reset();
    heap_limit = O_HEADER + O_BODY;
    ULONG mo = shown(s);
    check(mo && !info_of(mo) && record_of(mo) && !record_of(mo)->strinfo,
          "an object is shown without a StringInfo if memory is short");
    reset();
    for (int i = 0; i < M68KEMU_MAX_BOBJS; i++) ctx.bobjs[i].m68k = 4;
    mo = shown(s);
    check(mo && !info_of(mo) && last_size == O_HEADER + O_BODY, "and if there is no record for it");
    struct Window w = { &s->g };
    m68k_string_objects_out(&ctx, &w);
    check(!info_of(mo), "a window with such an object is passed over");
}

/* The program's own buffers, no buffer, and a size that changes. */
static void buffers(void)
{
    enum { BUFFER = 0x2000, UNDO = 0x2100 };

    for (WORD maxc = -1; maxc <= 16; maxc += maxc < 0 ? 1 : 16)
    {
        reset();
        struct string_object *s = string_new(&strgclass, "", 1);
        s->si.Buffer = memory + BUFFER;
        s->si.UndoBuffer = memory + UNDO;
        s->si.MaxChars = maxc;
        memcpy(memory + BUFFER, "own", sizeof("own"));
        ULONG mo = shown(s);
        check(buffer_of(mo) == BUFFER && undo_of(mo) == UNDO && word(info_of(mo) + M68K_SI_MAXCHARS) == (UWORD)maxc,
              "the program's own buffers are named, with the native MaxChars");
        const ULONG first = info_of(mo) + M68K_SIZEOF_STRINGINFO, size = maxc > 0 ? 16 : 2;
        check(reads(BUFFER, "own") && !memory[first], "and nothing is copied");
        s->si.Buffer = s->si.UndoBuffer = NULL;
        m68k_string_object_out(&ctx, record_of(mo));
        check(buffer_of(mo) == first && undo_of(mo) == first + size && reads(first, "") && reads(first + size, "") &&
              last_size == O_HEADER + O_BODY + M68K_SIZEOF_STRINGINFO + 2 * size && memory[heap - 1] == 0xee,
              "without them there is room for an empty text in each copy");
    }

    reset();
    struct string_object *s = string_new(&strgclass, "abc", 8);
    ULONG mo = shown(s), si = info_of(mo), text = buffer_of(mo), undo = undo_of(mo);
    struct M68KBoopsiObj *b = record_of(mo);
    STRPTR buffer = s->si.Buffer;

    s->si.Buffer = memory + BUFFER;
    s->si.MaxChars = 20;
    m68k_string_object_out(&ctx, b);
    check(buffer_of(mo) == BUFFER && undo_of(mo) == undo && word(si + M68K_SI_MAXCHARS) == 20,
          "a buffer the program sets later is named too");
    s->si.Buffer = NULL;
    m68k_string_object_out(&ctx, b);
    check(buffer_of(mo) == text && reads(text, "") && reads(undo, "undo") && word(si + M68K_SI_MAXCHARS) == 8,
          "no Buffer is an empty text in the copy");
    s->si.Buffer = buffer;
    s->si.UndoBuffer = NULL;
    m68k_string_object_out(&ctx, b);
    check(reads(text, "abc") && undo_of(mo) == undo && reads(undo, ""), "no UndoBuffer is one too");

    /* Neither end of the copy depends on the native text or MaxChars. */
    memcpy(buffer, "1234567", 8);
    m68k_string_object_out(&ctx, b);
    check(reads(text, "1234567"), "a text of the full size is copied");
    memset(buffer, 'x', 8);
    s->si.MaxChars = 1000;
    m68k_string_object_out(&ctx, b);
    check(reads(text, "xxxxxxx") && reads(undo, "") && word(si + M68K_SI_MAXCHARS) == 8,
          "a larger MaxChars reads and writes no more than the first size");
    s->si.MaxChars = 4;
    m68k_string_object_out(&ctx, b);
    check(reads(text, "xxx") && word(si + M68K_SI_MAXCHARS) == 8, "a smaller one ends the text sooner");
    s->si.MaxChars = 0;
    m68k_string_object_out(&ctx, b);
    check(reads(text, ""), "and none leaves an empty text");
    check(memory[heap - 1] == 0xee, "nothing is written behind the block");
}

static UBYTE saved[O_HEADER + O_BODY + M68K_SIZEOF_STRINGINFO + 32];
static void save(ULONG mo) { memcpy(saved, memory + mo - O_HEADER, sizeof(saved)); }
static BOOL unchanged(ULONG mo) { return !memcmp(saved, memory + mo - O_HEADER, sizeof(saved)); }

/* A freed object that is still in the list. Its own memory stays readable;
   one part of it was used again. */
static void freed_in_list(void)
{
    enum { CLASS, INFO, BOTH, BUFFER, UNDO, CASES };
    static const char *const what[CASES] = {
        "an entry of another class is left alone", "an entry with another SpecialInfo is left alone",
        "an entry with both is left alone", "an entry with another Buffer is left alone",
        "an entry with another UndoBuffer is left alone" };

    for (int i = 0; i < CASES; i++)
    {
        reset();
        struct string_object *dead = string_new(&string_gadget, "old", 16), *live = string_new(&string_gadget, "", 16);
        ULONG mdead = shown(dead), mlive = shown(live);
        struct Window w = { &dead->g };
        STRPTR other = text_block("other", 16);

        dead->g.NextGadget = &live->g;
        save(mdead);
        type(dead, "new");
        type(live, "typed");
        if (i == CLASS || i == BOTH) dead->cl = &buttongclass;
        if (i == INFO || i == BOTH) dead->g.SpecialInfo = (APTR)&w;
        if (i == BUFFER) dead->si.Buffer = other;
        if (i == UNDO) dead->si.UndoBuffer = other;
        if (i == BOTH)
        {
            free(dead->si.Buffer);
            free(dead->si.UndoBuffer);
        }
        m68k_string_objects_out(&ctx, &w);
        check(unchanged(mdead), what[i]);
        check(reads(buffer_of(mlive), "typed"), "and the string behind it is still copied");
    }

    reset();
    struct string_object *dead = string_new(&strgclass, "old", 16), *live = string_new(&strgclass, "", 16);
    ULONG mdead = shown(dead), mlive = shown(live);
    struct Window w = { &live->g };

    save(mdead);
    type(live, "typed");
    free(dead->si.Buffer);
    free(dead->si.UndoBuffer);
    free(dead);
    m68k_string_objects_out(&ctx, &w);
    check(unchanged(mdead) && reads(buffer_of(mlive), "typed"),
          "a freed object that is in no list is not looked at");
    m68k_string_objects_out(&ctx, NULL);
}

/* Entries of the table behind the last one that had a copy are not searched,
   and without such an entry no list is read. */
static void top_entry(void)
{
    reset();
    struct Gadget *gone = zeroed(sizeof(*gone));
    struct Window w = { gone };
    struct string_object *button = zeroed(sizeof(*button));

    free(gone);
    button->cl = &buttongclass;
    ULONG mbutton = shown(button);
    m68k_string_objects_out(&ctx, &w);
    check(!ctx.strinfo_top, "without a string gadget no list is read");

    struct string_object *s = string_new(&strgclass, "", 16);
    ULONG mo = shown(s);
    w.FirstGadget = &s->g;
    type(s, "typed");
    m68k_string_objects_out(&ctx, &w);
    check(ctx.strinfo_top == 2 && reads(buffer_of(mo), "typed"), "the last entry with a copy is found");

    /* A new string gadget takes the first entry again. */
    shadow_remove(&ctx, mbutton);
    record_of(mbutton)->m68k = 0;
    shown(string_new(&strgclass, "", 16));
    type(s, "again");
    m68k_string_objects_out(&ctx, &w);
    check(ctx.strinfo_top == 2 && reads(buffer_of(mo), "again"), "also after an earlier entry is used again");
}

static void long_lists(void)
{
    reset();
    struct string_object *in = string_new(&strgclass, "", 16), *out = string_new(&strgclass, "before", 16);
    ULONG min = shown(in), mout = shown(out);
    struct Gadget plain = { .NextGadget = &in->g };
    struct Window w = { &plain };

    in->g.NextGadget = &plain;
    type(in, "typed");
    type(out, "after");
    m68k_string_objects_out(&ctx, &w);
    check(reads(buffer_of(min), "typed"), "an object in a ring is copied");
    check(reads(buffer_of(mout), "before"), "the walk of a ring ends, and an object outside it is not copied");

    struct Gadget *many = zeroed(M68K_GADGET_WALK * sizeof(*many));
    for (int i = 0; i < M68K_GADGET_WALK - 1; i++) many[i].NextGadget = &many[i + 1];
    many[M68K_GADGET_WALK - 2].NextGadget = &in->g;
    in->g.NextGadget = &out->g;
    w.FirstGadget = many;
    type(in, "last");
    m68k_string_objects_out(&ctx, &w);
    check(reads(buffer_of(min), "last"), "the last gadget within the bound is copied");
    check(reads(buffer_of(mout), "before"), "the first one behind it is not");
    free(many);
}

/* The return of WM_HANDLEINPUT */
static struct string_object *edited;
static struct window_object *window_object;
static ULONG window_standin;
static void edit(void) { type(edited, "typed"); }
static void edit_and_close(void) { edit(); window_object->window = NULL; }
static void edit_and_dispose(void)
{
    edit();
    shadow_remove(&ctx, window_standin);
    free(window_object->window);
    free(window_object);
}

static void handle_input(Class *cl, void (*event)(void), const char *expected, unsigned questions, const char *what)
{
    enum { MESSAGE = 0x2000, CODE = 0x2010 };
    reset();
    struct Gadget button = { .GadgetID = 1 };

    edited = string_new(&string_gadget, "before", 16);
    ULONG mo = shown(edited);
    window_object = zeroed(sizeof(*window_object));
    window_object->cl = cl;
    window_object->window = zeroed(sizeof(struct Window));
    window_object->window->FirstGadget = &button;
    button.NextGadget = &edited->g;
    window_standin = shadow_register(&ctx, 0x3000, &window_object->window, SHADOW_BOBJ);
    m68k_write32(&ctx, MESSAGE, WM_HANDLEINPUT);
    m68k_write32(&ctx, MESSAGE + 4, CODE);
    input = event;
    /* The program has no copy of this window. */
    check(input_method(&ctx, window_standin, &window_object->window, MESSAGE) == 0x20001 && word(CODE) == 7,
          "WM_HANDLEINPUT returns its result and code");
    check(reads(buffer_of(mo), expected) && asked == questions, what);
}

int main(void)
{
    creation();
    creation_without_room();
    buffers();
    freed_in_list();
    top_entry();
    long_lists();
    handle_input(&window_class, edit, "typed", 1, "Buffer holds the typed text when WM_HANDLEINPUT returns");
    handle_input(&own_window, edit, "typed", 1, "also for a window class of the program");
    handle_input(&window_class, edit_and_close, "before", 1, "a window closed meanwhile is not looked at");
    handle_input(&window_class, edit_and_dispose, "before", 0, "nor is an object disposed meanwhile");
    handle_input(&buttongclass, edit, "before", 0, "nor one that is no window");
    printf("m68kemu string objects: %u checks, 0 failed\n", checks);
    return 0;
}
