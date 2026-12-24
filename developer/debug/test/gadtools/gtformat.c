/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Compare a GadTools number or slider level display with literal
    TEXT_KIND output, and drag the knob of a slider. A library without the corrections can fault: run
    it on a test system.
*/

#include <devices/inputevent.h>
#include <dos/dos.h>
#include <exec/rawfmt.h>
#include <graphics/rastport.h>
#include <graphics/text.h>
#include <intuition/cghooks.h>
#include <intuition/gadgetclass.h>
#include <intuition/screens.h>
#include <libraries/gadtools.h>
#include <proto/alib.h>
#include <proto/exec.h>
#include <proto/gadtools.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <stdio.h>

/* Room for a text longer than the class keeps, in an 8 pixel font */
#define WIDTH 2112
#define ROW   32

/* How much of WIDTH is compared */
static int columns = 384;

static IPTR display(struct Gadget *slider, WORD level)
{
    return (IPTR)(slider && level == -7 ? "cold" : "other");
}

static BOOL check(struct GadgetInfo *gi, APTR vi, ULONG kind,
                  const char *format, IPTR value, const char *expected)
{
    struct TextAttr font = { (STRPTR)"topaz.font", 8, FS_NORMAL, 0 };
    struct NewGadget ng = { 0 };
    struct Gadget *list = NULL, *context, *last, *actual, *reference;
    struct RastPort *rp = gi->gi_RastPort;
    struct gpRender render = { GM_RENDER, gi, rp, GREDRAW_REDRAW };
    struct TagItem number[] = {
        { GTNM_Number, value }, { GTNM_Format, (IPTR)format },
        { GTNM_Justification, GTJ_LEFT }, { TAG_DONE }
    };
    struct TagItem slider[] = {
        { GTSL_Min, (IPTR)-10 }, { GTSL_Max, 10 },
        { GTSL_Level, value ? 2 : (IPTR)-7 },
        { GTSL_LevelFormat, (IPTR)format }, { GTSL_MaxLevelLen, 20 },
        { GTSL_LevelPlace, PLACETEXT_RIGHT }, { GTSL_DispFunc, value },
        { TAG_DONE }
    };
    struct TagItem literal[] = { { GTTX_Text, (IPTR)expected }, { TAG_DONE } };
    BOOL ink = FALSE, ok = FALSE;
    int x, y;

    ng.ng_VisualInfo = vi;
    ng.ng_TextAttr = &font;
    ng.ng_Width = 160;
    ng.ng_Height = 16;
    context = CreateContext(&list);
    if (!context)
        goto done;
    last = CreateGadgetA(kind, context, &ng, kind == NUMBER_KIND ? number : slider);
    /* AROS links the level display before the slider and returns the slider. */
    actual = context->NextGadget;
    if (!last || !actual || (kind == SLIDER_KIND && actual->NextGadget != last))
        goto done;

    /* Check the initial numeric level and the callback on a level change. */
    if (kind == SLIDER_KIND && value)
    {
        struct TagItem update[] = { { GTSL_Level, (IPTR)-7 }, { TAG_DONE } };
        GT_SetGadgetAttrsA(last, NULL, NULL, update);
    }

    ng.ng_LeftEdge = actual->LeftEdge;
    ng.ng_TopEdge = actual->TopEdge + ROW;
    ng.ng_Width = actual->Width;
    ng.ng_Height = actual->Height;
    reference = CreateGadgetA(TEXT_KIND, last, &ng, literal);
    if (!reference)
        goto done;

    SetRast(rp, 0);
    DoMethodA((Object *)actual, (Msg)&render);
    DoMethodA((Object *)reference, (Msg)&render);
    for (y = 0; y < ROW; y++)
        for (x = 0; x < columns; x++)
        {
            LONG pixel = ReadPixel(rp, x, y);
            if (pixel < 0 || pixel != ReadPixel(rp, x, y + ROW))
                goto done;
            if (pixel != 0)
                ink = TRUE;
        }
    ok = ink;

done:
    FreeGadgets(list);
    printf("%s %s %s expected '%s'\n", ok ? "ok" : "FAIL",
           kind == NUMBER_KIND ? "number" : "slider", format, expected);
    return ok;
}

/* The class keeps 255 characters. The format makes 259: a number in a
   field of 247, then twelve letters, the last four of which are dropped. */
static BOOL oversized(struct GadgetInfo *gi, APTR vi)
{
    static char expected[256];
    BOOL ok;
    int i;

    expected[0] = '5';
    for (i = 1; i < 247; i++)
        expected[i] = ' ';
    for (; i < 255; i++)
        expected[i] = 'A' + i - 247;
    columns = WIDTH;
    ok = check(gi, vi, NUMBER_KIND, "%-247ldABCDEFGHIJKL", 5, expected);
    columns = 384;
    return ok;
}

/* A 64-bit number, read in full or, by a RawDoFmt without that size, not
   at all: compare with what RawDoFmt makes of a 64-bit argument. */
static BOOL quad(struct GadgetInfo *gi, APTR vi, const char *format, IPTR value, UQUAD full)
{
    char expected[40];

    RawDoFmt((CONST_STRPTR)format, (RAWARG)&full, (VOID_FUNC)RAWFMTFUNC_STRING, expected);
    return check(gi, vi, NUMBER_KIND, format, value, expected);
}

static BOOL formats(struct GadgetInfo *gi, APTR vi)
{
    /* Exercise full-width loads without dereferencing a pointer first.
       Keep the low half fixed and change only the high half. */
    if (sizeof(IPTR) > sizeof(ULONG) &&
        (!check(gi, vi, NUMBER_KIND, "%ix", (IPTR)0x1234567887654321ULL, "1234567887654321") ||
         !check(gi, vi, NUMBER_KIND, "%ix", (IPTR)0x2345678987654321ULL, "2345678987654321")))
        return FALSE;

    return check(gi, vi, NUMBER_KIND, "%ld", (IPTR)-123456, "-123456") &&
           check(gi, vi, NUMBER_KIND, "%lu", (IPTR)0xffffffffUL, "4294967295") &&
           check(gi, vi, NUMBER_KIND, "%%s %04lx!", 0xab, "%s 00AB!") &&
           check(gi, vi, NUMBER_KIND, "%lc", 0x12340041, "A") &&
           check(gi, vi, SLIDER_KIND, "Level %ld%%", 0, "Level -7%") &&
           check(gi, vi, NUMBER_KIND, "%d.%d", 0x00070007, "7.7") &&
           quad(gi, vi, "[%lld]", (IPTR)-5, (UQUAD)-5) &&
           quad(gi, vi, "[%llu]", 0x89abcdefUL, 0x89abcdefULL) &&
           /* The gadget has nothing for a second number or string. */
           check(gi, vi, NUMBER_KIND, "%ld/%ld", 5, "5/") &&
           check(gi, vi, NUMBER_KIND, "%ld/%s", 5, "5/") &&
           check(gi, vi, NUMBER_KIND, "%s", (IPTR)"ready", "ready") &&
           check(gi, vi, NUMBER_KIND, "%q %s", (IPTR)"ready", "q ready") &&
           check(gi, vi, SLIDER_KIND, "%% [%-6.4s]", (IPTR)display, "% [cold  ]") &&
           oversized(gi, vi);
}

static WORD shown;

static IPTR record(struct Gadget *slider, WORD level)
{
    (void)slider;
    shown = level;
    return (IPTR)level;
}

/* Send the input events of a drag to a slider from -10 to 10 in a window:
   to the right end, into the left half, to the left end, and release.
   After each move the level, its display and the knob must agree. */
static BOOL drag(struct Screen *screen, APTR vi)
{
    static const WORD moves[] = { 400, 40, -400 };
    struct TagItem tags[] = {
        { GTSL_Min, (IPTR)-10 }, { GTSL_Max, 10 }, { GTSL_Level, (IPTR)-10 },
        { GTSL_LevelFormat, (IPTR)"%ld" }, { GTSL_MaxLevelLen, 4 },
        { GTSL_DispFunc, (IPTR)record }, { TAG_DONE }
    };
    struct TextAttr font = { (STRPTR)"topaz.font", 8, FS_NORMAL, 0 };
    struct NewGadget ng = { 0 };
    struct InputEvent event = { 0 };
    struct gpInput input = { 0 };
    struct Gadget *list = NULL, *context, *slider = NULL;
    struct Window *window = NULL;
    LONG code = 0;
    WORD levels[4] = { 0 };
    BOOL ok = FALSE;
    int i;

    ng.ng_VisualInfo = vi;
    ng.ng_TextAttr = &font;
    ng.ng_LeftEdge = 60;
    ng.ng_TopEdge = 40;
    ng.ng_Width = 160;
    ng.ng_Height = 16;
    context = CreateContext(&list);
    if (context)
        slider = CreateGadgetA(SLIDER_KIND, context, &ng, tags);
    if (slider)
        window = OpenWindowTags(NULL, WA_PubScreen, (IPTR)screen, WA_Width, 280,
                                WA_Height, 80, WA_Gadgets, (IPTR)list, TAG_DONE);
    if (!window)
        goto done;

    event.ie_Class = IECLASS_RAWMOUSE;
    event.ie_Code = IECODE_LBUTTON;
    input.MethodID = GM_GOACTIVE;
    input.gpi_IEvent = &event;
    input.gpi_Termination = &code;
    input.gpi_Mouse.X = 2;
    input.gpi_Mouse.Y = 6;
    ok = DoGadgetMethodA(slider, window, NULL, (Msg)&input) == GMR_MEACTIVE;

    input.MethodID = GM_HANDLEINPUT;
    event.ie_Code = IECODE_NOBUTTON;
    for (i = 0; ok && i < 3; i++)
    {
        IPTR level = 0, top = 0;

        input.gpi_Mouse.X = moves[i];
        ok = DoGadgetMethodA(slider, window, NULL, (Msg)&input) == GMR_MEACTIVE &&
             GetAttr(GTSL_Level, (Object *)slider, &level) &&
             GetAttr(PGA_Top, (Object *)slider, &top);
        levels[i] = (WORD)level;
        ok = ok && levels[i] == shown && levels[i] == (WORD)top - 10;
    }
    if (ok)
    {
        event.ie_Code = IECODE_LBUTTON | IECODE_UP_PREFIX;
        ok = DoGadgetMethodA(slider, window, NULL, (Msg)&input) != GMR_MEACTIVE;
        levels[3] = shown;
    }
    ok = ok && levels[0] == 10 && levels[1] < 0 && levels[1] > -10 &&
         levels[2] == -10 && levels[3] == -10;

done:
    if (window)
        CloseWindow(window);
    FreeGadgets(list);
    printf("%s drag: levels %d %d %d, released at %d\n", ok ? "ok" : "FAIL",
           levels[0], levels[1], levels[2], levels[3]);
    return ok;
}

int main(void)
{
    struct Screen *screen = LockPubScreen(NULL);
    struct RastPort rp;
    struct GadgetInfo gi = { 0 };
    struct DrawInfo draw = { 0 };
    UWORD pens[NUMDRIPENS] = { 0 };
    APTR vi;
    int result = RETURN_FAIL;

    if (!screen)
    {
        puts("FAIL no public screen");
        return RETURN_FAIL;
    }
    vi = GetVisualInfoA(screen, NULL);
    InitRastPort(&rp);
    rp.BitMap = AllocBitMap(WIDTH, 2 * ROW, 1, BMF_CLEAR, NULL);
    if (vi && rp.BitMap)
    {
        pens[TEXTPEN] = 1;
        draw.dri_Pens = pens;
        draw.dri_NumPens = NUMDRIPENS;
        gi.gi_Screen = screen;
        gi.gi_RastPort = &rp;
        gi.gi_DrInfo = &draw;
        result = formats(&gi, vi) && drag(screen, vi) ? RETURN_OK : RETURN_ERROR;
    }
    else
        puts("FAIL visual info or bitmap");

    if (rp.BitMap)
        FreeBitMap(rp.BitMap);
    FreeVisualInfo(vi);
    UnlockPubScreen(NULL, screen);
    return result;
}
