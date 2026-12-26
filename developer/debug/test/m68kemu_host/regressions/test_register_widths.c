/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Byte and word arguments in 68k registers. A compiled program loads them
    with MOVE.B or MOVE.W, so the rest of the register holds an old value.
    The thunks are the ones the library tables name; the native calls record
    what they get, with the argument types of the AROS prototypes.
*/
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t UBYTE;
typedef int8_t BYTE;
typedef uint16_t UWORD;
typedef int16_t WORD;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uintptr_t IPTR;
typedef int16_t BOOL;
typedef void *APTR;
typedef char *STRPTR;
typedef const char *CONST_STRPTR;
#define TRUE 1
#define FALSE 0
#define bug printf

struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size;
    BOOL trace_calls;
    ULONG num_shadows;
    struct { UWORD type; BOOL saved_addr_only; const void *native_ptr; } shadow_map[1];
};
struct M68KThunkEntry
{
    ULONG lvo;
    IPTR (*thunk)(struct M68KEmuContext *, void *);
};
struct Cpu { ULONG d[8], a[8]; };
static ULONG M68KEmu_GetD(void *cpu, int n) { return ((struct Cpu *)cpu)->d[n]; }
static ULONG M68KEmu_GetA(void *cpu, int n) { return ((struct Cpu *)cpu)->a[n]; }

enum { MEM_SIZE = 0x1000, SCREEN = 0x100, BUFFER = 0x400, WINDOW = 0x800, GADGETS = 0x900, REQUESTER = 0x980, LAYER = 0xA00 };
static UBYTE memory[MEM_SIZE];
static unsigned checks, failures;

static void check(BOOL ok, const char *what)
{
    checks++;
    if (!ok)
    {
        failures++;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

struct Screen { int unused; };
static struct Screen workbench;
static unsigned screens_locked;
struct Gadget;
struct Window { struct Gadget *FirstGadget; };
struct Requester { int unused; };
struct Gadget { UWORD GadgetType; };
static struct Window window;
static struct Requester requester;
struct Layer { struct Window *Window; };
static struct Layer layer;
static struct Gadget gadget;
static LONG converted, listed, placed;
static unsigned native_calls;

static void *shadow_lookup(struct M68KEmuContext *ctx, ULONG addr)
{
    (void)ctx;
    return addr == WINDOW ? &window : NULL;
}

static ULONG shadow_create_by_name(struct M68KEmuContext *ctx, const char *name, const void *native)
{
    (void)ctx;
    return !strcmp(name, "Screen") && native == &workbench ? SCREEN : 0;
}

static struct Screen *LockPubScreen(CONST_STRPTR name)
{
    check(!strcmp(name, "Workbench"), "the Workbench screen is asked for by name");
    screens_locked++;
    return &workbench;
}

static void UnlockPubScreen(CONST_STRPTR name, const struct Screen *screen)
{
    (void)name;
    if (screen == &workbench)
        screens_locked--;
}

/* The helpers of the gadget thunks, which take the count as it was read */
static struct Window *gadget_window(struct M68KEmuContext *ctx, ULONG addr)
{
    return shadow_lookup(ctx, addr);
}

static struct Gadget *called_gadget(struct M68KEmuContext *ctx, const struct Window *w, ULONG addr)
{
    (void)ctx;
    (void)w;
    return addr == GADGETS ? &gadget : NULL;
}

static struct Gadget *gt_gadget_native(struct M68KEmuContext *ctx, ULONG addr)
{
    (void)ctx;
    (void)addr;
    return NULL;
}

static void gt_generic_in(struct M68KEmuContext *ctx, ULONG addr)
{
    (void)ctx;
    (void)addr;
}

static struct Gadget *gadgets_from_m68k(struct M68KEmuContext *ctx, ULONG addr, LONG n)
{
    converted = n;
    return called_gadget(ctx, NULL, addr);
}

static struct Gadget *gadget_first(const struct M68KEmuContext *ctx, struct Gadget *g)
{
    (void)ctx;
    return g;
}

static LONG gadget_units(const struct M68KEmuContext *ctx, const struct Gadget *g, LONG n, BOOL to_native)
{
    (void)ctx;
    (void)g;
    (void)to_native;
    return n;
}

static void window_gadgets_sync(struct M68KEmuContext *ctx, ULONG addr, const struct Window *w, ULONG first, LONG n)
{
    (void)ctx;
    (void)addr;
    (void)w;
    (void)first;
    (void)n;
}

static struct Requester *requester_of_call(struct M68KEmuContext *ctx, ULONG addr)
{
    (void)ctx;
    return addr == REQUESTER ? &requester : NULL;
}

static IPTR requester_add_glist(struct M68KEmuContext *ctx, const struct Window *w, const struct Requester *r,
                                ULONG m, ULONG first, LONG position, LONG n)
{
    (void)ctx;
    (void)w;
    (void)m;
    (void)first;
    check(r == &requester, "AddGList names the requester");
    placed = position;
    listed = n;
    return 0;
}

static IPTR remove_gadgets(struct M68KEmuContext *ctx, ULONG w, ULONG first, LONG n, BOOL single)
{
    (void)ctx;
    (void)w;
    (void)first;
    (void)single;
    listed = n;
    return 0;
}

static UWORD AddGList(struct Window *w, struct Gadget *first, LONG position, LONG n, struct Requester *r)
{
    (void)w;
    (void)first;
    (void)r;
    placed = position;
    listed = n;
    return 0;
}

static void RefreshGList(struct Gadget *first, struct Window *w, struct Requester *r, LONG n)
{
    (void)first;
    (void)w;
    (void)r;
    listed = n;
    native_calls++;
}

static LONG freed;
static void FreeSignal(LONG signal)
{
    freed = signal;
}

static ULONG character;
static UBYTE ToUpper(ULONG c)
{
    character = c;
    return c == 'a' ? 'A' : c == 0xE4 ? 0xC4 : 0;
}

static UBYTE ToLower(ULONG c)
{
    character = c;
    return c == 'A' ? 'a' : c == 0xC4 ? 0xE4 : 0;
}

static struct { CONST_STRPTR name; STRPTR buf; ULONG separator; LONG position, size; } split;
static LONG SplitName(CONST_STRPTR name, ULONG separator, STRPTR buf, LONG position, LONG size)
{
    split.name = name;
    split.separator = separator;
    split.buf = buf;
    split.position = position;
    split.size = size;
    return 5;
}

static void *m68k_to_host_or_shadow(struct M68KEmuContext *ctx, ULONG addr)
{
    (void)ctx;
    return addr == LAYER ? &layer : NULL;
}

/* the layer is one of the program's, so its pair is found at once */
static ULONG m68k_layer_pair(struct M68KEmuContext *ctx, const struct Layer *l)
{
    (void)ctx;
    return l == &layer ? LAYER : 0;
}

enum { M68K_SHADOW_WINDOW = 1 };
static const struct ShadowLayout { UWORD shadow_type; } layer_layout = { 2 };
static const struct ShadowLayout *shadow_find_layout(const char *name)
{
    check(!strcmp(name, "Layer"), "only the Layer layout is looked up");
    return &layer_layout;
}

static void layer_fields(struct M68KEmuContext *ctx, ULONG addr, const struct Layer *l)
{
    (void)ctx;
    check(addr == LAYER && l == &layer, "WhichLayer refreshes the layer it returns");
}

static LONG across, down;
static struct Layer *WhichLayer(void *info, LONG x, LONG y)
{
    (void)info;
    across = x;
    down = y;
    return x >= 0 ? &layer : NULL;
}

static void SortLayerCR(const struct Layer *sorted, LONG dx, LONG dy)
{
    check(sorted == &layer, "SortLayerCR passes the layer");
    across = dx;
    down = dy;
}

#include "register-widths.inc"

static ULONG call(const struct M68KThunkEntry *table, ULONG lvo, struct Cpu *cpu)
{
    struct M68KEmuContext ctx = { .mem = memory, .mem_size = MEM_SIZE };

    for (; table->lvo != lvo; table++)
        ;
    return (ULONG)table->thunk(&ctx, cpu);
}

static void check_screen_data(void)
{
    struct Cpu cpu = { .a = { BUFFER }, .d = { 0x12340040, 0x00070000 | WBENCHSCREEN } };

    memset(memory + SCREEN, 0x5A, M68K_SIZEOF_SCREEN);
    memset(memory + BUFFER, 0, M68K_SIZEOF_SCREEN);
    check(call(intuition_manual, 426, &cpu) == TRUE, "GetScreenData reads the screen type as a word");
    check(memory[BUFFER] == 0x5A && memory[BUFFER + 0x3F] == 0x5A, "GetScreenData copies the bytes asked for");
    check(memory[BUFFER + 0x40] == 0, "GetScreenData stops at the size in the low word");
    check(screens_locked == 0, "GetScreenData leaves no screen locked");

    memory[BUFFER] = 0;
    cpu.d[0] = 0x12340000;
    check(call(intuition_manual, 426, &cpu) == FALSE && memory[BUFFER] == 0,
          "GetScreenData with a size of zero in the low word copies nothing");
}

static void check_gadget_lists(void)
{
    struct Cpu cpu = { .a = { WINDOW, GADGETS }, .d = { 0x12340003, 0x00070002 } };

    call(intuition_manual, 438, &cpu);
    check(placed == 3 && listed == 2 && converted == 2, "AddGList reads the position and the count as words");
    cpu.d[0] = cpu.d[1] = 0x1234FFFF;
    call(intuition_manual, 438, &cpu);
    check(placed == -1 && listed == -1 && converted == -1, "AddGList takes -1 in the low words");
    cpu.a[2] = REQUESTER;
    cpu.d[0] = 0x12340003;
    cpu.d[1] = 0x00070002;
    memory[GADGETS + M68K_GAD_TYPE] = GTYP_REQGADGET >> 8;
    call(intuition_manual, 438, &cpu);
    check(placed == 3 && listed == 2 && converted == -1,
          "AddGList reads both as words when it adds to a requester");

    cpu.d[0] = 0x00070002;
    call(intuition_manual, 444, &cpu);
    check(listed == 2, "RemoveGList reads the count as a word");
    cpu.d[0] = 0x1234FFFF;
    call(intuition_manual, 444, &cpu);
    check(listed == -1, "RemoveGList takes -1 in the low word");

    cpu = (struct Cpu){ .a = { GADGETS, WINDOW }, .d = { 0x12340002 } };
    call(intuition_manual, 432, &cpu);
    check(native_calls == 1 && listed == 2, "RefreshGList reads the count as a word");
    gadget.GadgetType = GTYP_REQGADGET;
    cpu.d[0] = 0x1234FFFE;
    call(intuition_manual, 432, &cpu);
    check(native_calls == 1, "RefreshGList finds -2 in the low word on a requester gadget");
}

static void check_signals(void)
{
    struct Cpu cpu = { .d = { 0x12345612 } };

    call(exec, 336, &cpu);
    check(freed == 0x12, "FreeSignal reads the signal number as a byte");
    cpu.d[0] = 0x000000FF;
    call(exec, 336, &cpu);
    check(freed == -1, "FreeSignal takes $FF in the low byte as no signal");
}

static void check_characters(void)
{
    struct Cpu cpu = { .d = { 0x12345600 | 'a' } };

    check(call(utility_manual, 174, &cpu) == 'A' && character == 'a', "ToUpper reads the character as a byte");
    cpu.d[0] = 0xFFFFFF00 | 'A';
    check(call(utility_manual, 180, &cpu) == 'a' && character == 'A', "ToLower reads the character as a byte");
    cpu.d[0] = 0xFFFFFFE4;
    check(call(utility_manual, 174, &cpu) == 0xC4 && character == 0xE4, "ToUpper reads the byte without a sign");
    cpu.d[0] = 0x123456C4;
    check(call(utility_manual, 180, &cpu) == 0xE4 && character == 0xC4, "ToLower reads the byte without a sign");
}

static void check_split_name(void)
{
    struct Cpu cpu = { .d = { 0, 0x200, 0x12345600 | '/', 0x300, 0x00070004, 0x00010020 } };

    check(call(dos, 414, &cpu) == 5 && split.name == (CONST_STRPTR)memory + 0x200 &&
          split.buf == (STRPTR)memory + 0x300, "SplitName passes the name and the buffer");
    check(split.separator == '/', "SplitName reads the separator as a byte");
    check(split.position == 4, "SplitName reads the position as a word");
    check(split.size == 0x10020, "SplitName reads the size as a long");
    cpu.d[4] = 0x1234FFFF;
    call(dos, 414, &cpu);
    check(split.position == -1, "SplitName takes -1 in the low word as the end");
    cpu.d[2] = 0x123456A7;
    call(dos, 414, &cpu);
    check(split.separator == 0xA7, "SplitName reads the separator without a sign");
}

static void check_layers(void)
{
    struct Cpu cpu = { .a = { LAYER }, .d = { 0x12340010, 0x00070020 } };

    check(call(layers_manual, 132, &cpu) == LAYER && across == 0x10 && down == 0x20,
          "WhichLayer reads the point as two words");
    cpu.d[0] = 0x1234FFF0;
    check(call(layers_manual, 132, &cpu) == 0 && across == -0x10, "WhichLayer keeps the sign of the words");
    cpu.d[1] = 0x0007FFFF;
    call(layers_manual, 210, &cpu);
    check(across == -0x10 && down == -1, "SortLayerCR keeps the sign of the words");
}

int main(void)
{
    check_screen_data();
    check_gadget_lists();
    check_signals();
    check_characters();
    check_split_name();
    check_layers();
    printf("register widths: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
