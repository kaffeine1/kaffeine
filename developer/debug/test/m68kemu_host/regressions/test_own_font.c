/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Host regression for a struct TextFont that a 68k program filled in
    itself. Native code must get a twin in its own layout and byte order,
    and the program must find its own font in the RastPort.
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
typedef uint64_t UQUAD;
typedef uintptr_t IPTR;
typedef void *APTR;
typedef int BOOL;
typedef char *STRPTR;

#define TRUE 1
#define FALSE 0
#define MEMF_CLEAR (1UL << 16)
#define NT_FONT 12
#define FSF_COLORFONT (1 << 6)
#define FSF_TAGGED (1 << 7)

#include "constants.inc"

struct TextFont
{
    struct { struct { UBYTE ln_Type; STRPTR ln_Name; } mn_Node; } tf_Message;
    UWORD tf_YSize;
    UBYTE tf_Style, tf_Flags;
    UWORD tf_XSize, tf_Baseline, tf_BoldSmear, tf_Accessors;
    UBYTE tf_LoChar, tf_HiChar;
    APTR tf_CharData;
    UWORD tf_Modulo;
    APTR tf_CharLoc, tf_CharSpace, tf_CharKern;
};
struct BitMap { UWORD Rows; APTR Planes[8]; };
struct Layer { APTR unused; };
struct RastPort
{
    struct Layer *Layer;
    struct BitMap *BitMap;
    UBYTE Mask;
    BYTE FgPen, BgPen, AOlPen, DrawMode, linpatcnt;
    UWORD Flags, LinePtrn;
    WORD cp_x, cp_y, PenWidth, PenHeight;
    struct TextFont *Font;
    UBYTE AlgoStyle, TxFlags;
    UWORD TxHeight, TxWidth, TxBaseline;
    WORD TxSpacing;
    APTR RP_Extra;
};
struct TextExtent { UWORD te_Width, te_Height; };

struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size;
    struct { ULONG m68k_addr; void *native_ptr; UBYTE type; BOOL saved_addr_only; }
        shadow_map[M68KEMU_MAX_SHADOWS];
    UWORD num_shadows, num_own_rps, num_handles;
    IPTR *handles;
    struct M68KOwnFont *own_fonts;
};

#define MEM_SIZE 0x8000
static UBYTE memory[MEM_SIZE];
static struct M68KEmuContext ctx = { .mem = memory, .mem_size = MEM_SIZE };
static ULONG regs_a[8];
#define THUNK_A(n) regs_a[n]
#define THUNK_PTR(n) m68k_to_host_or_shadow(ctx, regs_a[n])

static int failures, live, raw_fonts, set_calls, close_calls, extent_calls;
static struct TextFont system_font, opened_font;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

static void *AllocVec(size_t size, ULONG flags)
{
    (void)flags;
    live++;
    return calloc(1, size);
}

static void FreeVec(void *ptr)
{
    live -= ptr != NULL;
    free(ptr);
}

/* A pointer into the program's memory is a font in the wrong layout. */
static BOOL raw(const void *ptr)
{
    BOOL is = (const UBYTE *)ptr >= memory && (const UBYTE *)ptr < memory + MEM_SIZE;

    raw_fonts += is;
    return is;
}

static void SetFont(struct RastPort *rp, struct TextFont *font)
{
    set_calls++;
    if (!rp || raw(font))
        return;
    if (!font)
        font = &system_font;
    rp->Font = font;
    rp->TxWidth = font->tf_XSize;
    rp->TxHeight = font->tf_YSize;
    rp->TxBaseline = font->tf_Baseline;
}

static void CloseFont(struct TextFont *font)
{
    close_calls++;
    (void)raw(font);
}

static void FontExtent(struct TextFont *font, struct TextExtent *te)
{
    extent_calls++;
    memset(te, 0, sizeof(*te));
    if (raw(font))
        return;
    te->te_Width = font->tf_XSize;
    te->te_Height = font->tf_YSize;
}

static void textextent_out(struct M68KEmuContext *c, ULONG at, const struct TextExtent *te);
static ULONG shadow_create_by_name(struct M68KEmuContext *c, const char *name, void *native);
struct M68KOwnRP;
static struct BitMap *m68k_bitmap_in(struct M68KEmuContext *c, ULONG addr, struct BitMap *bm)
{ (void)c; (void)addr; return bm; }
static struct Layer *own_rp_layer(struct M68KEmuContext *c, ULONG addr)
{ (void)c; (void)addr; return NULL; }
static void rp_fields_in(struct M68KEmuContext *c, ULONG mrp, struct RastPort *rp, UBYTE *seen, BOOL fresh)
{ (void)c; (void)mrp; (void)rp; (void)seen; (void)fresh; }
static UBYTE *rp_seen(struct M68KEmuContext *c, ULONG mrp, struct RastPort *rp)
{ (void)c; (void)mrp; (void)rp; return NULL; }
static struct RastPort *resolve_rp(struct M68KEmuContext *c, ULONG mrp);
static BOOL m68k_write_allowed(struct M68KEmuContext *c, ULONG addr)
{ (void)c; (void)addr; return TRUE; }
static void m68k_low_write_trap(struct M68KEmuContext *c, ULONG addr, const char *who)
{ (void)c; (void)addr; (void)who; }

#include "thunks.inc"

static void textextent_out(struct M68KEmuContext *c, ULONG at, const struct TextExtent *te)
{
    m68k_write16(c, at, te->te_Width);
    m68k_write16(c, at + 2, te->te_Height);
}

#define OPENED_FONT 0x0100
static ULONG shadow_create_by_name(struct M68KEmuContext *c, const char *name, void *native)
{
    (void)c; (void)name;
    (void)raw(native);
    return native == &opened_font ? OPENED_FONT : 0x0200;
}

static struct RastPort *resolve_rp(struct M68KEmuContext *c, ULONG mrp)
{
    for (UWORD i = 0; i < c->num_shadows; i++)
        if (c->shadow_map[i].m68k_addr == mrp)
            return c->shadow_map[i].type == SHADOW_OWNRP ?
                   own_rp_in(c, mrp, (struct M68KOwnRP *)c->shadow_map[i].native_ptr, FALSE) :
                   (struct RastPort *)c->shadow_map[i].native_ptr;
    return NULL;
}

static void pair(ULONG addr, void *native, UBYTE type)
{
    ctx.shadow_map[ctx.num_shadows].m68k_addr = addr;
    ctx.shadow_map[ctx.num_shadows].native_ptr = native;
    ctx.shadow_map[ctx.num_shadows++].type = type;
}

#define FONT  0x1000
#define LOC   0x1100
#define SPACE 0x1200
#define KERN  0x1300
#define DATA  0x1400
#define NAME  0x1500
#define WINRP 0x2000
#define OWNRP 0x2100

/* "0" to "9" and the glyph of a missing character, eight by eight pixels */
static void put_font(ULONG at, UBYTE lo, UBYTE hi)
{
    memset(memory + at, 0xA5, 20);
    m68k_write32(&ctx, at + 10, NAME);
    strcpy((char *)memory + NAME, "own.font");
    m68k_write16(&ctx, at + 20, 8);
    memory[at + 22] = FSF_COLORFONT | FSF_TAGGED | 2;
    memory[at + 23] = 0x42;
    m68k_write16(&ctx, at + 24, 9);
    m68k_write16(&ctx, at + 26, 6);
    m68k_write16(&ctx, at + 28, 1);
    memory[at + 32] = lo;
    memory[at + 33] = hi;
    m68k_write32(&ctx, at + 34, DATA);
    m68k_write16(&ctx, at + 38, 12);
    m68k_write32(&ctx, at + 40, LOC);
    m68k_write32(&ctx, at + 44, SPACE);
    m68k_write32(&ctx, at + 48, KERN);
    for (ULONG i = 0; i < (ULONG)hi - lo + 2; i++)
    {
        m68k_write32(&ctx, LOC + i * 4, (i * 8) << 16 | 8);
        m68k_write16(&ctx, SPACE + i * 2, (UWORD)(9 + i));
        m68k_write16(&ctx, KERN + i * 2, (UWORD)-i);
    }
}

static void set_font(ULONG rp, ULONG font)
{
    regs_a[1] = rp;
    regs_a[0] = font;
    CALL_SETFONT(&ctx, NULL);
}

static void test_twin(void)
{
    struct RastPort *rp = calloc(1, sizeof(*rp));
    const struct TextFont *tf;

    pair(WINRP, rp, SHADOW_NATIVE_RP);
    rp->Font = &system_font;
    put_font(FONT, '0', '9');
    set_font(WINRP, FONT);
    tf = rp->Font;
    check(set_calls == 1 && raw_fonts == 0 && tf != &system_font,
          "SetFont gives native code a font of its own, not the program's memory");
    check(m68k_read32(&ctx, WINRP + 52) == FONT, "the port names the program's own font");
    check(m68k_read16(&ctx, WINRP + 58) == 8 && m68k_read16(&ctx, WINRP + 60) == 9 &&
          m68k_read16(&ctx, WINRP + 62) == 6, "the port has the size of that font");
    check(tf->tf_YSize == 8 && tf->tf_XSize == 9 && tf->tf_Baseline == 6 && tf->tf_BoldSmear == 1 &&
          tf->tf_LoChar == '0' && tf->tf_HiChar == '9' && tf->tf_Modulo == 12 && tf->tf_Flags == 0x42,
          "the twin has the font's fields");
    check(tf->tf_Style == 2, "the twin has neither an extension nor colour planes");
    if (raw_fonts || tf == &system_font)
        return;
    check(tf->tf_Message.mn_Node.ln_Name && !strcmp(tf->tf_Message.mn_Node.ln_Name, "own.font"),
          "the twin has the font's name");
    check(tf->tf_CharData == memory + DATA, "the glyph bits stay where the program has them");
    check(((ULONG *)tf->tf_CharLoc)[10] == (80U << 16 | 8) && ((WORD *)tf->tf_CharSpace)[10] == 19 &&
          ((WORD *)tf->tf_CharKern)[10] == -10, "the tables are in the host's byte order, to the last glyph");

    m68k_write16(&ctx, FONT + 24, 5);
    set_font(WINRP, FONT);
    check(rp->Font == tf && rp->TxWidth == 5, "a second SetFont reads the font again into the same twin");
    put_font(FONT, '0', 'Z');
    set_font(WINRP, FONT);
    check(rp->Font->tf_HiChar == 'Z' && ((ULONG *)rp->Font->tf_CharLoc)[43] == (344U << 16 | 8),
          "a font that grew gets larger tables");
    check(m68k_read32(&ctx, WINRP + 52) == FONT, "and the port still names it");

    opened_font.tf_XSize = 7;
    pair(OPENED_FONT, &opened_font, 0);
    set_font(WINRP, OPENED_FONT);
    check(rp->Font == &opened_font && m68k_read32(&ctx, WINRP + 52) == OPENED_FONT,
          "a font the program opened stays what it was");
}

static void test_refused(void)
{
    struct RastPort *rp = ctx.shadow_map[0].native_ptr;
    const struct { ULONG at, value; const char *what; } bad[] = {
        { 32, '9' << 24 | '0' << 16, "characters that end before they start are refused" },
        { 40, MEM_SIZE - 8,          "a location table past the memory is refused" },
        { 34, 0,                     "a font without glyphs is refused" },
        { 34, MEM_SIZE - 84,         "glyph rows past the memory are refused" },
        { 44, MEM_SIZE - 8,          "a spacing table past the memory is refused" },
        { 48, 0xFFFFFFF0U,           "a kerning table past the memory is refused" },
    };

    set_font(WINRP, OPENED_FONT);
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++)
    {
        put_font(FONT, '0', '9');
        m68k_write32(&ctx, FONT + bad[i].at, bad[i].value);
        set_font(WINRP, FONT);
        check(rp->Font == &opened_font && m68k_read32(&ctx, WINRP + 52) == OPENED_FONT && !raw_fonts, bad[i].what);
    }
    set_font(WINRP, MEM_SIZE - 20);
    check(rp->Font == &opened_font, "a font cut by the end of the memory is refused");
    set_font(WINRP, FONT + 1);
    check(rp->Font == &opened_font, "an odd address is refused");

    put_font(FONT, '0', '9');
    m68k_write32(&ctx, LOC + 12, 0xFFF0U << 16 | 0xFFF0);
    m68k_write32(&ctx, FONT + 34, MEM_SIZE - 96);
    set_font(WINRP, FONT);
    check(rp->Font != &opened_font && !raw_fonts && ((ULONG *)rp->Font->tf_CharLoc)[3] == 0 &&
          ((ULONG *)rp->Font->tf_CharLoc)[4] != 0,
          "a glyph past the memory has no width, the others stay");
    set_font(WINRP, 0);
    check(rp->Font == &system_font, "no font at all is the system's");
}

static void test_others(void)
{
    struct M68KOwnRP *own = AllocVec(sizeof(*own), MEMF_CLEAR);
    const struct TextFont *tf;
    int before;

    pair(OWNRP, own, SHADOW_OWNRP);
    ctx.num_own_rps = 1;
    own->rp.Font = &system_font;
    put_font(FONT, '0', '9');
    m68k_write32(&ctx, OWNRP + 52, FONT);
    tf = resolve_rp(&ctx, OWNRP)->Font;
    check(tf != &system_font && tf->tf_YSize == 8, "a font written into the program's own port is used");
    before = set_calls;
    check(resolve_rp(&ctx, OWNRP)->Font == tf && set_calls == before, "and is not read again at each call");

    regs_a[0] = FONT;
    regs_a[1] = 0x3000;
    CALL_FONTEXTENT(&ctx, NULL);
    check(extent_calls == 1 && m68k_read16(&ctx, 0x3000) == 9 && m68k_read16(&ctx, 0x3002) == 8,
          "FontExtent measures the program's own font");
    regs_a[1] = FONT;
    CALL_CLOSEFONT(&ctx, NULL);
    check(close_calls == 0, "CloseFont keeps the program's own font from native code");
    regs_a[1] = OPENED_FONT;
    CALL_CLOSEFONT(&ctx, NULL);
    check(close_calls == 1, "CloseFont closes an opened font");
}

int main(void)
{
    struct RastPort *rp;

    system_font.tf_YSize = 8;
    test_twin();
    if (raw_fonts)
    {
        printf("FAIL: native code got the program's memory as a font\n");
        return 1;
    }
    test_refused();
    test_others();
    rp = ctx.shadow_map[0].native_ptr;
    set_font(WINRP, FONT);
    m68k_own_rps_cleanup(&ctx);
    check(live == 0, "teardown frees the twins");
    check(rp->Font == &system_font, "a port that outlives the program gets the system's font");
    free(rp);
    check(raw_fonts == 0, "native code never got the program's memory as a font");
    return failures != 0;
}
