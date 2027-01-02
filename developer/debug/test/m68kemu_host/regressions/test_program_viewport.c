/*
    Copyright (C) 2027, The AROS Development Team. All rights reserved.

    Host regression for the calls of graphics.library that take a ViewPort
    or a ColorMap. Those a 68k program has in its memory are of 40 and 8 or
    more bytes, with 32 bit pointers in big endian byte order: native code
    must not get one, and the colours go into the ColorMap of the ViewPort.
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
typedef void *APTR;
typedef int BOOL;

#define TRUE 1
#define FALSE 0
#define MEMF_ANY 0
#define MEMF_CLEAR 0
#define M68KEMU_HANDLE_BASE 0x7F000000UL

/* Native structures: longer than the program's, with pointers of the host */
struct ColorMap { UBYTE Flags, Type; UWORD Count; UWORD *ColorTable; ULONG VPModeID; };
struct ViewPort { struct ViewPort *Next; struct ColorMap *ColorMap; APTR rest[7]; };
struct View { struct ViewPort *ViewPort; };
struct TagItem { IPTR ti_Tag, ti_Data; };
struct M68KStructLayout { const char *name; UWORD shadow_type; };
struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size, screen_view;
    APTR chips, *handles;
    ULONG num_handles;
    UWORD num_shadows;
    struct { ULONG m68k_addr; APTR native_ptr; UWORD type; } shadow_map[4];
    BOOL trace_calls;
};

enum { MEM_SIZE = 0x8000, VIEW = 0x2F00, VP = 0x3000, CM = 0x3100, TABLE = 0x3200, COLORS = 0x3400, NATIVE_CM = 0x3600,
       SCREEN_VP = 0x3700, SPRITE = 0x3800, VP_HANDLE = 0x7F000000, CM_TYPE = 56, VP_TYPE = 273, GUARD = 0xA5 };

static UBYTE memory[MEM_SIZE];
static struct ViewPort screen_vp;
static struct View view_lord;
static UWORD native_table[32];
static struct ColorMap native_cm = { 0, 0, 32, native_table, 0x21000 };
static APTR handles[1] = { &screen_vp };
static struct M68KEmuContext ctx = { .mem = memory, .mem_size = MEM_SIZE, .handles = handles, .num_handles = 1 };

static ULONG regs_a[8], regs_d[8];
#define THUNK_A(n) regs_a[n]
#define THUNK_D(n) regs_d[n]
#define THUNK_PTR(n) m68k_to_host_or_shadow(ctx, regs_a[n])

static int failures, raw_calls, calls, waits, locks;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

/* The program's memory as a native structure: what a real call would read
   its pointers from. */
static BOOL raw(const void *p)
{
    BOOL is = (const UBYTE *)p >= memory && (const UBYTE *)p < memory + MEM_SIZE;

    calls++;
    raw_calls += is;
    return is;
}

static void InitVPort(struct ViewPort *vp) { raw(vp); if (vp) memset(vp, 0, sizeof(*vp)); }
static ULONG MakeVPort(APTR view, APTR vp) { raw(view); raw(vp); return 0; }
static void WaitBOVP(APTR vp) { raw(vp); }
static void ScrollVPort(APTR vp) { raw(vp); }
static void ChangeSprite(APTR vp, APTR s, APTR data) { (void)s; (void)data; raw(vp); }
static void MoveSprite(APTR vp, APTR s, WORD x, WORD y) { (void)s; (void)x; (void)y; raw(vp); }
static LONG ChangeExtSpriteA(APTR vp, APTR old, APTR new, APTR tags) { (void)old; (void)new; (void)tags; raw(vp); return 1; }
static UWORD CalcIVG(APTR view, APTR vp) { raw(view); raw(vp); return 2; }
static ULONG AttachPalExtra(APTR cm, APTR vp) { raw(cm); raw(vp); return 0; }
static ULONG CoerceMode(APTR vp, ULONG monitor, ULONG flags) { (void)monitor; (void)flags; raw(vp); return 5; }
static ULONG GetVPModeID(APTR vp) { raw(vp); return 7; }
static APTR AllocDBufInfo(APTR vp) { raw(vp); return &native_cm; }
static void FreeCprList(APTR list) { raw(list); }
static void FreeColorMap(APTR cm) { raw(cm); }
static void SetRGB32CM(struct ColorMap *cm, ULONG n, ULONG r, ULONG g, ULONG b)
{
    if (!raw(cm) && cm && n < cm->Count)
        cm->ColorTable[n] = (UWORD)((r >> 28) << 8 | (g >> 28) << 4 | b >> 28);
}
static void SetRGB4CM(struct ColorMap *cm, WORD n, UBYTE r, UBYTE g, UBYTE b)
{ SetRGB32CM(cm, n, r * 0x11111111U, g * 0x11111111U, b * 0x11111111U); }
static LONG GetRGB4(struct ColorMap *cm, LONG n) { return raw(cm) || !cm || n >= cm->Count ? -1 : cm->ColorTable[n]; }
static void GetRGB32(struct ColorMap *cm, ULONG first, ULONG n, APTR out) { (void)first; (void)n; (void)out; raw(cm); }
static void SetRGB32(APTR vp, ULONG n, ULONG r, ULONG g, ULONG b) { (void)n; (void)r; (void)g; (void)b; raw(vp); }
static void SetRGB4(APTR vp, WORD n, UBYTE r, UBYTE g, UBYTE b) { (void)n; (void)r; (void)g; (void)b; raw(vp); }
static void LoadRGB4(APTR vp, APTR colors, WORD n) { (void)colors; (void)n; raw(vp); }
static void LoadRGB32(APTR vp, APTR table) { (void)table; raw(vp); }
static APTR ViewAddress(void) { return &view_lord; }
static ULONG LockIBase(ULONG what) { (void)what; locks++; return 7; }
static void UnlockIBase(ULONG lock) { locks -= lock == 7; }
static APTR AllocMem(ULONG size, ULONG flags) { (void)flags; return calloc(1, size); }
static void FreeMem(APTR p, ULONG size) { (void)size; free(p); }
static void FreeVec(APTR p) { free(p); }
static void bug(const char *fmt, ...) { (void)fmt; }
static struct TagItem *m68k_to_native_taglist(struct M68KEmuContext *c, ULONG tags) { (void)c; (void)tags; return NULL; }
static ULONG m68k_native_out(struct M68KEmuContext *c, APTR p) { (void)c; return p ? 0x7F000004 : 0; }
static void pens_forget(struct M68KEmuContext *c, APTR cm) { (void)c; (void)cm; }
static IPTR thunk_gfx_WaitTOF_m(struct M68KEmuContext *c, void *cpu) { (void)c; (void)cpu; waits++; return 0; }
static BOOL m68k_write_allowed(struct M68KEmuContext *c, ULONG addr) { (void)c; (void)addr; return TRUE; }
static void m68k_low_write_trap(struct M68KEmuContext *c, ULONG addr, const char *who) { (void)c; (void)addr; (void)who; }
static const struct M68KStructLayout *shadow_find_layout(const char *name)
{
    static const struct M68KStructLayout layouts[] = { { "ColorMap", CM_TYPE }, { "ViewPort", VP_TYPE } };

    return !strcmp(name, "ColorMap") ? &layouts[0] : !strcmp(name, "ViewPort") ? &layouts[1] : NULL;
}

/* The chips' side of a View (m68kemu_chipsview.c), which test_chips_library.cpp checks */
static ULONG chip_vp, chip_color, chip_list, beam, line_wait;
static void m68k_view_color(struct M68KEmuContext *c, ULONG vp, ULONG n, UWORD rgb) { (void)c; chip_vp = vp; chip_color = n << 16 | rgb; }
static void m68k_view_port_init(struct M68KEmuContext *c, ULONG vp) { (void)c; chip_vp = vp; }
static void m68k_view_scroll(struct M68KEmuContext *c, ULONG vp) { (void)c; chip_vp = vp; }
static void m68k_view_free(struct M68KEmuContext *c, ULONG list) { (void)c; chip_list = list; }
static LONG m68k_view_bottom(struct M68KEmuContext *c, ULONG vp) { (void)c; (void)vp; return 244; }
static LONG m68k_chips_beam(struct M68KEmuContext *c) { (void)c; return beam; }
static BOOL m68k_chips_wait_line(struct M68KEmuContext *c, LONG line) { (void)c; line_wait = line; return TRUE; }
static ULONG VBeamPos(void) { return 10; }

#include "thunks.inc"

typedef IPTR Thunk(struct M68KEmuContext *, void *);

static ULONG call(Thunk *thunk, ULONG a0, ULONG a1)
{
    regs_a[0] = a0;
    regs_a[1] = a1;
    return (ULONG)thunk(&ctx, NULL);
}

static void color(Thunk *thunk, ULONG at, ULONG n, ULONG r, ULONG g, ULONG b)
{
    regs_d[0] = n;
    regs_d[1] = r;
    regs_d[2] = g;
    regs_d[3] = b;
    call(thunk, at, 0);
}

static void start(void)
{
    memset(memory, GUARD, sizeof(memory));
    memset(native_table, 0, sizeof(native_table));
    memset(regs_d, 0, sizeof(regs_d));
    ctx.num_shadows = 2;
    ctx.shadow_map[0].m68k_addr = NATIVE_CM;
    ctx.shadow_map[0].native_ptr = &native_cm;
    ctx.shadow_map[0].type = CM_TYPE;
    ctx.shadow_map[1].m68k_addr = SCREEN_VP;
    ctx.shadow_map[1].native_ptr = &screen_vp;
    ctx.shadow_map[1].type = 6;
    raw_calls = calls = waits = 0;
    /* A ColorMap as a program makes one by hand */
    m68k_write16(&ctx, CM, 0);
    m68k_write16(&ctx, CM + 2, 16);
    m68k_write32(&ctx, CM + 4, TABLE);
    for (ULONG i = 0; i < 32; i++)
        m68k_write16(&ctx, COLORS + i * 2, (UWORD)(0x100 + i));
}

static UWORD word(ULONG n) { return m68k_read16(&ctx, TABLE + n * 2); }

static void test_init(void)
{
    UBYTE expected[40] = { 0 };

    start();
    expected[34] = 0x24;
    call(CALL_INITVPORT, VP, 0);
    check(!raw_calls && !memcmp(memory + VP, expected, 40), "InitVPort() clears the 40 bytes and sets the priorities");
    check(memory[VP + 40] == GUARD && memory[VP + 41] == GUARD && memory[VP - 1] == GUARD,
          "and writes nothing around them");
    call(CALL_INITVPORT, MEM_SIZE - 39, 0);
    call(CALL_INITVPORT, 0, 0);
    check(!raw_calls && memory[MEM_SIZE - 39] == GUARD, "a ViewPort that does not fit is left alone");
}

/* InitVPort(), MakeVPort() and LoadRGB4() with a ColorMap that the program
   has built by hand */
static void test_by_hand(void)
{
    BOOL same = TRUE;

    start();
    call(CALL_INITVPORT, VP, 0);
    m68k_write32(&ctx, VP + 4, CM);
    check(call(CALL_MAKEVPORT, VIEW, VP) == MVP_OK && !calls, "MakeVPort() succeeds and builds nothing");
    regs_d[0] = 0x10020;        /* 32 in the low word */
    call(CALL_LOADRGB4, VP, COLORS);
    for (ULONG i = 0; i < 16; i++)
        same &= word(i) == 0x100 + i;
    check(!calls && same, "LoadRGB4() stores the words in the table of the program's ColorMap");
    check(memory[TABLE + 32] == GUARD, "and no more than its Count");
    color(CALL_SETRGB4, VP, 3, 0xA, 0xB, 0xC);
    check(word(3) == 0xABC, "SetRGB4() stores one");
    color(CALL_SETRGB4, VP, 16, 1, 2, 3);
    check(memory[TABLE + 32] == GUARD && !calls, "but not past Count");
    color(CALL_SETRGB32, VP, 4, 0x12345678, 0x9ABCDEF0, 0xFFFFFFFF);
    check(word(4) == 0x19F, "SetRGB32() stores the high four bits of each gun");
    m68k_write32(&ctx, COLORS, 2 << 16 | 5);
    for (ULONG i = 0; i < 6; i++)
        m68k_write32(&ctx, COLORS + 4 + i * 4, (i + 1) << 28);
    m68k_write32(&ctx, COLORS + 28, 0);
    call(CALL_LOADRGB32, VP, COLORS);
    check(word(5) == 0x123 && word(6) == 0x456 && word(7) == 0x107, "LoadRGB32() stores its runs");
    regs_d[0] = 5;
    check(call(CALL_GETRGB4, CM, 0) == 0x123, "GetRGB4() reads the program's ColorMap");
    regs_d[0] = 16;
    check((LONG)call(CALL_GETRGB4, CM, 0) == -1, "and has no colour past Count");
    color(CALL_SETRGB4CM, CM, 1, 7, 8, 9);
    color(CALL_SETRGB32CM, CM, 2, 0x70000000, 0x60000000, 0x50000000);
    check(word(1) == 0x789 && word(2) == 0x765, "SetRGB4CM() and SetRGB32CM() write it");
    regs_d[0] = 1;
    regs_d[1] = 1;
    call(CALL_GETRGB32, CM, COLORS);
    check(m68k_read32(&ctx, COLORS) == 0x77777777 && m68k_read32(&ctx, COLORS + 8) == 0x99999999, "GetRGB32() reads it");
    call(CALL_FREECOLORMAP, CM, 0);
    check(!raw_calls && !calls, "none of these calls reached native code");
}

static void test_bad_colormap(void)
{
    start();
    call(CALL_INITVPORT, VP, 0);
    color(CALL_SETRGB4, VP, 0, 1, 2, 3);
    m68k_write32(&ctx, VP + 4, MEM_SIZE - 4);
    color(CALL_SETRGB4, VP, 0, 1, 2, 3);
    m68k_write32(&ctx, VP + 4, CM);
    m68k_write32(&ctx, CM + 4, 0);
    color(CALL_SETRGB4, VP, 0, 1, 2, 3);
    m68k_write32(&ctx, CM + 4, MEM_SIZE - 2);
    color(CALL_SETRGB4, VP, 1, 1, 2, 3);
    color(CALL_SETRGB4, MEM_SIZE - 39, 1, 1, 2, 3);
    check(!calls && memory[0] == GUARD && memory[MEM_SIZE - 4] == GUARD && memory[MEM_SIZE - 2] == GUARD,
          "no ColorMap, as in the game Targis, or one outside the program's memory, changes nothing");
}

/* What the game diamonds does: the ColorMap is one of GetColorMap(). */
static void test_native_colormap(void)
{
    BOOL same = TRUE;

    start();
    call(CALL_INITVPORT, VP, 0);
    m68k_write32(&ctx, VP + 4, NATIVE_CM);
    regs_d[0] = 16;
    call(CALL_LOADRGB4, VP, COLORS);
    for (ULONG i = 0; i < 16; i++)
    {
        regs_d[0] = i;
        same &= call(CALL_GETRGB4, NATIVE_CM, 0) == 0x100 + i;
    }
    check(!raw_calls && same, "the colours go to the native ColorMap behind the program's");
    color(CALL_SETRGB4, VP, 2, 1, 2, 3);
    color(CALL_SETRGB32, VP, 3, 0x40000000, 0x50000000, 0x60000000);
    check(native_table[2] == 0x123 && native_table[3] == 0x456 && !raw_calls, "one by one as well");
    check(memory[NATIVE_CM + 4] == GUARD, "and its 68k side is not taken for one made by hand");
    check(call(CALL_GETVPMODEID, VP, 0) == 0x21000, "GetVPModeID() is the mode of that ColorMap");
    call(CALL_FREECOLORMAP, NATIVE_CM, 0);
    check(!raw_calls, "FreeColorMap() frees the native one");
}

static void test_others(void)
{
    start();
    call(CALL_INITVPORT, VP, 0);
    call(CALL_WAITBOVP, VP, 0);
    check(waits == 1 && !calls, "WaitBOVP() waits for the next frame");
    call(CALL_SCROLLVPORT, VP, 0);
    call(CALL_MOVESPRITE, VP, SPRITE);
    call(CALL_CHANGESPRITE, VP, SPRITE);
    check(!calls, "ScrollVPort(), MoveSprite() and ChangeSprite() do nothing");
    check(!call(CALL_CHANGEEXTSPRITE, VP, SPRITE) && !call(CALL_CALCIVG, VIEW, VP) && !call(CALL_ALLOCDBUFINFO, VP, 0) &&
          call(CALL_ATTACHPALEXTRA, NATIVE_CM, VP) == 1 && !calls, "the calls with an answer say that they did nothing");
    check(call(CALL_COERCEMODE, VP, 0) == 0xFFFFFFFF && call(CALL_GETVPMODEID, VP, 0) == 0xFFFFFFFF && !calls,
          "and there is no mode");
    call(CALL_FREECPRLIST, VP, 0);
    check(!calls, "FreeCprList() leaves the program's memory alone");
    check(call(CALL_MAKEVPORT, VIEW, MEM_SIZE - 39) == MVP_NO_DISPLAY && !calls, "no ViewPort, no display");
}

/* With the chips of a library the calls also reach what shows the View. */
static void test_chips(void)
{
    start();
    call(CALL_INITVPORT, VP, 0);
    m68k_write32(&ctx, VP + 4, CM);
    check(call(CALL_VBEAMPOS, 0, 0) == 10, "without them VBeamPos() is the native call");
    ctx.chips = &ctx;
    color(CALL_SETRGB4, VP, 3, 1, 2, 3);
    check(chip_vp == VP && chip_color == (3 << 16 | 0x123) && word(3) == 0x123, "a colour goes to the chips after the ColorMap");
    chip_vp = 0;
    call(CALL_INITVPORT, VP, 0);
    check(chip_vp == VP, "InitVPort() goes there");
    chip_vp = 0;
    call(CALL_SCROLLVPORT, VP, 0);
    check(chip_vp == VP, "and ScrollVPort() too");
    call(CALL_FREECPRLIST, VP, 0);
    check(chip_list == VP, "and FreeCprList()");
    beam = 100;
    check(call(CALL_VBEAMPOS, 0, 0) == 100, "VBeamPos() is the line of the chips");
    call(CALL_WAITBOVP, VP, 0);
    check(line_wait == 244 && !waits, "WaitBOVP() waits for the line below the ViewPort");
    line_wait = 0;
    beam = 250;
    call(CALL_WAITBOVP, VP, 0);
    check(!line_wait && !waits && !calls, "and not when the display is past it");
    ctx.chips = NULL;
}

/* The ViewPort of a screen, and a handle, are native. */
static void test_native_viewport(ULONG vp, const char *what)
{
    start();
    call(CALL_LOADRGB4, vp, 0);
    regs_d[0] = 4;
    call(CALL_LOADRGB4, vp, COLORS);
    color(CALL_SETRGB4, vp, 1, 2, 3, 4);
    color(CALL_SETRGB32, vp, 1, 2, 3, 4);
    call(CALL_SCROLLVPORT, vp, 0);
    call(CALL_WAITBOVP, vp, 0);
    call(CALL_MOVESPRITE, vp, SPRITE);
    check(calls == 6 && !raw_calls && !waits, what);
    check(call(CALL_MAKEVPORT, VIEW, vp) == 0 && calls == 8 && !raw_calls && !locks,
          "MakeVPort() has it in Intuition's View, whatever View the program names");
    check(call(CALL_GETVPMODEID, vp, 0) == 7 && call(CALL_ALLOCDBUFINFO, vp, 0) == 0x7F000004 && !raw_calls,
          "and answers come from the native calls");
}

int main(void)
{
    test_init();
    test_by_hand();
    test_bad_colormap();
    test_native_colormap();
    test_others();
    test_chips();
    test_native_viewport(SCREEN_VP, "a screen's ViewPort goes to the native calls");
    test_native_viewport(VP_HANDLE, "a handle goes to the native calls");
    printf("program viewport: %d failed\n", failures);
    return failures != 0;
}
