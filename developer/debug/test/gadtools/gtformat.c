/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Compare a GadTools number or slider level display with literal
    TEXT_KIND output. A library without the corrections can fault: run
    it on a test system.
*/

#include <dos/dos.h>
#include <graphics/rastport.h>
#include <graphics/text.h>
#include <intuition/cghooks.h>
#include <intuition/gadgetclass.h>
#include <intuition/screens.h>
#include <libraries/gadtools.h>
#include <proto/alib.h>
#include <proto/gadtools.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <stdio.h>

/* Room for a text longer than the class keeps, in an 8 pixel font */
#define WIDTH 2112
#define ROW   32

/* How much of WIDTH is compared */
static int columns = 384;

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

static BOOL formats(struct GadgetInfo *gi, APTR vi)
{
    return check(gi, vi, NUMBER_KIND, "%ld", (IPTR)-123456, "-123456") &&
           check(gi, vi, NUMBER_KIND, "%lu", (IPTR)0xffffffffUL, "4294967295") &&
           check(gi, vi, NUMBER_KIND, "%%s %04lx!", 0xab, "%s 00AB!") &&
           check(gi, vi, NUMBER_KIND, "%lc", 0x12340041, "A") &&
           check(gi, vi, SLIDER_KIND, "Level %ld%%", 0, "Level -7%") &&
           oversized(gi, vi);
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
        result = formats(&gi, vi) ? RETURN_OK : RETURN_ERROR;
    }
    else
        puts("FAIL visual info or bitmap");

    if (rp.BitMap)
        FreeBitMap(rp.BitMap);
    FreeVisualInfo(vi);
    UnlockPubScreen(NULL, screen);
    return result;
}
