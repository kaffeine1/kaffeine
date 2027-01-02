/*
    Copyright (C) 2027, The AROS Development Team. All rights reserved.

    The Views of a program whose custom chips are a library's. MrgCop()
    makes a Copper list in the program's Chip RAM from the ViewPorts of a
    View, LoadView() gives it to the chips, and the colour calls and
    ScrollVPort() change it in place. All of the structures read here are
    the program's, in the 68k layout. CHIPSET.md, section 9, has the limits.
*/
#include <exec/memory.h>
#include <graphics/copper.h>
#include <graphics/view.h>
#include <proto/exec.h>
#include <string.h>

#include "m68kemu_intern.h"
#include "m68kemu_offsets.h"

void *shadow_lookup(struct M68KEmuContext *ctx, ULONG m68k_addr);

/* The program's structures */
#define GB_ACTIVIEW       34
#define VIEW_VIEWPORT     0
#define VIEW_LOFCPRLIST   4
#define VIEW_DYOFFSET     12
#define VIEW_DXOFFSET     14
#define VIEW_SIZE         18
#define CPR_START         4
#define CPR_MAXCOUNT      8
#define CPR_SIZE          10
#define VP_NEXT           0
#define VP_COLORMAP       4
#define VP_UCOPINS        20
#define VP_DWIDTH         24
#define VP_DHEIGHT        26
#define VP_DXOFFSET       28
#define VP_DYOFFSET       30
#define VP_MODES          32
#define VP_SPRITEPRI      34
#define VP_RASINFO        36
#define VP_SIZE           40
#define RI_NEXT           0
#define RI_BITMAP         4
#define RI_RXOFFSET       8
#define RI_RYOFFSET       10
#define RI_SIZE           12
#define BM_BYTESPERROW    0
#define BM_DEPTH          5
#define BM_PLANES         8
#define UCL_NEXT          0
#define UCL_FIRST         4
#define UCL_SIZE          12
#define CL_INS            12
#define CL_COUNT          28
#define CL_MAX            30
#define CL_SIZE           38
#define CI_SIZE           6

/* The chips' registers */
#define R_DIWSTRT  0x08E
#define R_DIWSTOP  0x090
#define R_DDFSTRT  0x092
#define R_DDFSTOP  0x094
#define R_DMACON   0x096
#define R_BPL1PT   0x0E0
#define R_BPLCON0  0x100
#define R_BPLCON1  0x102
#define R_BPLCON2  0x104
#define R_BPL1MOD  0x108
#define R_BPL2MOD  0x10A
#define R_COLOR00  0x180
#define R_NOOP     0x1FE

#define BPLCON0_OFF 0x0200              /* no bitplanes; the colour burst is always on */
#define DMACON_VIEW 0x8380              /* set the master, the bitplanes and the Copper */

#define LINES_FIRST 8                   /* the Copper needs the lines before for its moves */
#define LINES_END   312                 /* after the last line that every frame has */
#define LEFT_FIRST  81                  /* so that the fetch, a word early, is not before its limit */
#define FETCH_LAST  0xD8                /* the last place where a fetch may begin */
#define USER_MOST   4096                /* instructions of a user Copper list: it can be a ring */

#define VIEW_PORTS  16
#define VIEW_COLORS 32

/* A ViewPort in a Copper list: what was made of it, and where */
struct ViewPortCode
{
    ULONG vp;
    LONG  top, bottom;                  /* the lines asked for, then those shown */
    LONG  x, width;                     /* the shown columns, in low resolution pixels */
    LONG  cut, skipped;                 /* columns and rows that are not shown, left and above */
    ULONG fetch;                        /* the moves of the bitplanes */
    ULONG colors;                       /* and of the colours */
    UWORD planes, num_colors;
};

struct M68KViewList
{
    struct M68KViewList *next;
    ULONG cpr;                          /* the program's struct cprlist; 0: replaced while it was shown */
    ULONG list, size;
    UWORD num;
    struct ViewPortCode ports[VIEW_PORTS];
};

/* The colours of a ViewPort that has no ColorMap. LoadRGB4() and SetRGB4()
   put those in its Copper lists only, which MakeVPort() has begun there. */
struct M68KViewColors
{
    struct M68KViewColors *next;
    ULONG vp;
    UWORD rgb[VIEW_COLORS];
};

/* Where the instructions go. at is 0 while they are only counted. */
struct CopperOut
{
    struct M68KEmuContext *ctx;
    ULONG at, count;
    BOOL  low;                          /* past line 255 */
};

static void put_move(struct CopperOut *o, UWORD reg, UWORD value)
{
    if (o->at)
    {
        m68k_write16(o->ctx, o->at, reg);
        m68k_write16(o->ctx, o->at + 2, value);
        o->at += 4;
    }
    o->count++;
}

static void put_long(struct CopperOut *o, UWORD reg, ULONG value)
{
    put_move(o, reg, value >> 16);
    put_move(o, reg + 2, value & 0xFFFF);
}

/* The Copper compares eight bits of the line, so it first waits for the end
   of line 255. Line 256 is not there yet then, and its eight bits are 0:
   a move to no register takes the time that is left. */
static void put_wait(struct CopperOut *o, LONG line, UWORD h)
{
    if (line > 255 && !o->low)
    {
        put_move(o, 0xFFDF, 0xFFFE);
        o->low = TRUE;
        if (line == 256)
            put_move(o, R_NOOP, 0);
    }
    put_move(o, (UWORD)((line & 0xFF) << 8 | (h & 0xFE) | 1), 0xFFFE);
}

static struct M68KViewColors *colors_of(struct M68KEmuContext *ctx, ULONG vp)
{
    struct M68KViewColors *c = ctx->view_colors;

    while (c && c->vp != vp)
        c = c->next;
    return c;
}

/* Colour n of a ViewPort for its Copper list, -1 past the last */
static LONG port_color(struct M68KEmuContext *ctx, ULONG vp, ULONG n)
{
    const ULONG cm = m68k_read32(ctx, vp + VP_COLORMAP);
    const struct M68KViewColors *c;

    if (n >= VIEW_COLORS)
        return -1;
    if (cm)
        return m68k_colormap_get(ctx, cm, n);
    c = colors_of(ctx, vp);
    return c ? c->rgb[n] : 0;
}

static WORD word_at(struct M68KEmuContext *ctx, ULONG addr)
{
    return (WORD)m68k_read16(ctx, addr);
}

/* One playfield: a RasInfo and its BitMap */
struct Playfield
{
    ULONG planes;                       /* where the plane pointers are */
    LONG  x, y, row, depth;
    LONG  delay, first;                 /* BPLCON1, and the first word fetched of a row */
};

static void playfield_get(struct M68KEmuContext *ctx, ULONG ri, struct Playfield *p)
{
    ULONG bm = m68k_in_mem(ctx, ri, RI_SIZE) ? m68k_read32(ctx, ri + RI_BITMAP) : 0;

    memset(p, 0, sizeof(*p));
    if (!m68k_in_mem(ctx, bm, BM_PLANES + 8 * 4))
        return;
    p->planes = bm + BM_PLANES;
    p->row = m68k_read16(ctx, bm + BM_BYTESPERROW);
    p->depth = ctx->mem[bm + BM_DEPTH];
    p->x = word_at(ctx, ri + RI_RXOFFSET);
    p->y = word_at(ctx, ri + RI_RYOFFSET);
}

/* The two playfields of a ViewPort, and how many planes the chips show. In a
   dual playfield the planes alternate, beginning with the first playfield. */
static UWORD playfields(struct M68KEmuContext *ctx, ULONG vp, struct Playfield pf[2])
{
    const UWORD modes = m68k_read16(ctx, vp + VP_MODES);
    const LONG most = (modes & HIRES) ? 4 : 6;
    ULONG ri = m68k_read32(ctx, vp + VP_RASINFO);

    playfield_get(ctx, ri, &pf[0]);
    memset(&pf[1], 0, sizeof(pf[1]));
    if (!(modes & DUALPF))
        return (UWORD)(pf[0].depth < most ? pf[0].depth : most);
    playfield_get(ctx, m68k_in_mem(ctx, ri, RI_SIZE) ? m68k_read32(ctx, ri + RI_NEXT) : 0, &pf[1]);
    if (pf[0].depth > most / 2)
        pf[0].depth = most / 2;
    if (pf[1].depth > pf[0].depth)
        pf[1].depth = pf[0].depth;
    if (pf[0].depth > pf[1].depth + 1)
        pf[0].depth = pf[1].depth + 1;
    return (UWORD)(pf[0].depth + pf[1].depth);
}

/* The fetch and the pointers of the bitplanes. Places are in low resolution
   pixels. A word fetched at DDFSTRT appears a fixed time later and can be
   delayed by less than a word (BPLCON1): when the delay it would need is
   longer than what is left of the word before the window, the fetch begins a
   word earlier. */
static void put_fetch(struct CopperOut *o, const struct ViewPortCode *v)
{
    struct M68KEmuContext *ctx = o->ctx;
    const BOOL hires = (m68k_read16(ctx, v->vp + VP_MODES) & HIRES) != 0;
    const LONG shift = hires ? 3 : 4, word = 1 << shift, step = word / 2, lead = hires ? 9 : 17;
    struct Playfield pf[2];
    const UWORD planes = playfields(ctx, v->vp, pf);
    const int fields = pf[1].depth ? 2 : 1;
    LONG start = ((v->x - lead) >> 1) & -step, left = v->x - (2 * start + lead), words = 1, most;
    BOOL early = FALSE;
    int i;

    for (i = 0; i < fields; i++)
    {
        pf[i].x = (hires ? pf[i].x >> 1 : pf[i].x) + v->cut;
        pf[i].delay = (left - pf[i].x) & (word - 1);
        if (pf[i].delay > left)
            early = TRUE;
    }
    if (early)
    {
        start -= step;
        left += word;
    }
    for (i = 0; i < fields; i++)
    {
        LONG n;

        pf[i].first = (pf[i].x - left + pf[i].delay) >> shift;
        n = ((pf[i].x + v->width - 1) >> shift) - pf[i].first + 1;
        if (n > words)
            words = n;
    }
    /* High resolution fetches two words at a time. */
    if (hires)
        words = (words + 1) & ~1;
    most = (FETCH_LAST - start) / step + (hires ? 2 : 1);
    if (hires)
        most &= ~1;
    if (words > most)
        words = most;
    put_move(o, R_DDFSTRT, start);
    put_move(o, R_DDFSTOP, start + step * (words - (hires ? 2 : 1)));
    put_move(o, R_BPLCON1, pf[0].delay | pf[fields - 1].delay << 4);
    put_move(o, R_BPL1MOD, pf[0].row - 2 * words);
    put_move(o, R_BPL2MOD, pf[fields - 1].row - 2 * words);
    for (i = 0; i < planes; i++)
    {
        const struct Playfield *p = &pf[fields == 2 ? i & 1 : 0];
        ULONG plane = m68k_read32(ctx, p->planes + (fields == 2 ? i >> 1 : i) * 4);

        put_long(o, R_BPL1PT + i * 4, plane + (p->y + v->skipped) * p->row + p->first * 2);
    }
}

/* The user Copper list of a ViewPort. Its waits count from the top of the
   ViewPort, and from its left edge except for column 0, which is the start of
   the line. What waits for a line below the ViewPort is left out, and with it
   the end of the list, a wait for line 10000. */
static void put_user(struct CopperOut *o, const struct ViewPortCode *v)
{
    struct M68KEmuContext *ctx = o->ctx;
    ULONG ucl = m68k_read32(ctx, v->vp + VP_UCOPINS), total = 0;

    for (int lists = 0; lists < VIEW_PORTS && !(ucl & 1) && m68k_in_mem(ctx, ucl, UCL_SIZE); lists++)
    {
        ULONG cl = m68k_read32(ctx, ucl + UCL_FIRST), at = 0, left = 0;

        ucl = m68k_read32(ctx, ucl + UCL_NEXT);
        for (; total < USER_MOST; total++)
        {
            UWORD op, first, second;

            if (!at)
            {
                if ((cl & 1) || !m68k_in_mem(ctx, cl, CL_SIZE))
                    break;
                at = m68k_read32(ctx, cl + CL_INS);
                left = m68k_read16(ctx, cl + CL_COUNT);
            }
            if (!left-- || (at & 1) || !m68k_in_mem(ctx, at, CI_SIZE))
                break;
            op = m68k_read16(ctx, at);
            first = m68k_read16(ctx, at + 2);
            second = m68k_read16(ctx, at + 4);
            at += CI_SIZE;
            if (op == CPRNXTBUF)
            {
                cl = (ULONG)first << 16 | second;
                at = 0;
            }
            else if (op == COPPER_MOVE)
                put_move(o, first & 0x1FE, second);
            else if (op == COPPER_WAIT)
            {
                const LONG line = v->top - v->skipped + (WORD)first;
                LONG h = (WORD)second > 0 ? (v->x - v->cut + (WORD)second) >> 1 : 0;

                if (line >= v->bottom)
                    break;
                if (h > 0xE2)
                    h = 0xE2;
                if (line >= v->top)
                    put_wait(o, line, (UWORD)h);
            }
        }
    }
}

/* The ViewPorts of the View that can be seen, from the top down */
static UWORD view_ports(struct M68KEmuContext *ctx, ULONG view, struct ViewPortCode ports[VIEW_PORTS])
{
    ULONG vp = m68k_read32(ctx, view + VIEW_VIEWPORT);
    LONG last = LINES_FIRST - 1;
    UWORD num = 0, shown = 0;

    for (int i = 0; i < VIEW_PORTS && !(vp & 1) && m68k_in_mem(ctx, vp, VP_SIZE);
         i++, vp = m68k_read32(ctx, vp + VP_NEXT))
    {
        const UWORD modes = m68k_read16(ctx, vp + VP_MODES);
        const int half = (modes & HIRES) ? 1 : 0;
        struct ViewPortCode v;
        UWORD at = num;
        LONG end;

        /* The ViewPort of a screen is AROS's to show. */
        if ((modes & VP_HIDE) || shadow_lookup(ctx, vp))
            continue;
        memset(&v, 0, sizeof(v));
        v.vp = vp;
        v.top = word_at(ctx, view + VIEW_DYOFFSET) + word_at(ctx, vp + VP_DYOFFSET);
        v.bottom = v.top + word_at(ctx, vp + VP_DHEIGHT);
        v.x = word_at(ctx, view + VIEW_DXOFFSET) + (word_at(ctx, vp + VP_DXOFFSET) >> half);
        end = v.x + (word_at(ctx, vp + VP_DWIDTH) >> half);
        if (v.x < LEFT_FIRST)
        {
            v.cut = LEFT_FIRST - v.x;
            v.x = LEFT_FIRST;
        }
        if (v.x > 255)
            continue;
        if (end > 0x1C7)
            end = 0x1C7;
        v.width = end - v.x;
        if (v.width <= 0)
            continue;
        while (at && ports[at - 1].top > v.top)
        {
            ports[at] = ports[at - 1];
            at--;
        }
        ports[at] = v;
        num++;
    }
    /* A line between two ViewPorts is the Copper's for the moves of the second. */
    for (UWORD i = 0; i < num; i++)
    {
        struct ViewPortCode v = ports[i];

        if (v.top <= last)
        {
            v.skipped = last + 1 - v.top;
            v.top = last + 1;
        }
        if (v.bottom > LINES_END)
            v.bottom = LINES_END;
        if (v.top >= v.bottom)
            continue;
        last = v.bottom;
        ports[shown++] = v;
    }
    return shown;
}

/* The instructions for the ViewPorts, from address at or only counted */
static ULONG view_write(struct M68KEmuContext *ctx, struct ViewPortCode *ports, UWORD num, ULONG at)
{
    struct CopperOut o = { ctx, at, 0, FALSE };

    for (UWORD i = 0; i < num; i++)
    {
        struct ViewPortCode *v = &ports[i];
        const UWORD modes = m68k_read16(ctx, v->vp + VP_MODES);
        const LONG bottom = ports[num - 1].bottom, right = v->x + v->width;
        struct Playfield pf[2];
        LONG color;

        if (i)
            put_wait(&o, ports[i - 1].bottom, 0);
        put_move(&o, R_BPLCON0, BPLCON0_OFF);
        put_move(&o, R_BPLCON2, ctx->mem[v->vp + VP_SPRITEPRI] | (modes & PFBA));
        /* The window is as high as all ViewPorts: which lines have bitplanes is BPLCON0's.
           Its end is from line 128 and from column 256 on. */
        put_move(&o, R_DIWSTRT, (ports[0].top < 255 ? ports[0].top : 255) << 8 | v->x);
        put_move(&o, R_DIWSTOP, ((bottom < 128 ? 128 : bottom) & 0xFF) << 8 | ((right < 256 ? 256 : right) & 0xFF));
        v->planes = playfields(ctx, v->vp, pf);
        v->fetch = o.at;
        put_fetch(&o, v);
        v->colors = o.at;
        for (v->num_colors = 0; (color = port_color(ctx, v->vp, v->num_colors)) >= 0; v->num_colors++)
            put_move(&o, R_COLOR00 + v->num_colors * 2, (UWORD)color);
        put_wait(&o, v->top, 0);
        put_move(&o, R_BPLCON0, (modes & (HIRES | HAM | DUALPF)) | v->planes << 12 | BPLCON0_OFF);
        put_user(&o, v);
    }
    if (num && ports[num - 1].bottom < LINES_END)
        put_wait(&o, ports[num - 1].bottom, 0);
    put_move(&o, R_BPLCON0, BPLCON0_OFF);
    put_move(&o, 0xFFFF, 0xFFFE);
    return o.count;
}

static struct M68KViewList *list_of(struct M68KEmuContext *ctx, ULONG cpr)
{
    struct M68KViewList *l = ctx->view_lists;

    while (l && (!cpr || l->cpr != cpr))
        l = l->next;
    return l;
}

/* The list that the chips get for each frame, if it is one made here */
static struct M68KViewList *list_shown(struct M68KEmuContext *ctx)
{
    const ULONG shown = m68k_chips_frame_list(ctx);
    struct M68KViewList *l = ctx->view_lists;

    while (l && l->list != shown)
        l = l->next;
    return l;
}

/* The Copper may still be in a list that has been replaced: it is freed when
   the next View after that one is loaded. */
static void lists_free_replaced(struct M68KEmuContext *ctx)
{
    const struct M68KViewList *shown = list_shown(ctx);
    struct M68KViewList **at = &ctx->view_lists, *l;

    while ((l = *at))
    {
        if (l->cpr || l == shown)
        {
            at = &l->next;
            continue;
        }
        *at = l->next;
        M68KEmu_HeapFreeExact(ctx, l->list, l->size);
        FreeVec(l);
    }
}

/* MrgCop(). A View that still has a list gets the new one in its place, as
   long as it fits; a program that wants a second one clears LOFCprList. */
LONG m68k_view_merge(struct M68KEmuContext *ctx, ULONG view)
{
    struct ViewPortCode *ports;
    struct M68KViewList *l, *old;
    ULONG cpr, count;
    UWORD num;

    if (!m68k_in_mem(ctx, view, VIEW_SIZE) || !m68k_read32(ctx, view + VIEW_VIEWPORT))
        return MCOP_NOP;
    if (view == ctx->screen_view)
        return MCOP_OK;
    ports = AllocVec(sizeof(*ports) * VIEW_PORTS, MEMF_CLEAR);
    if (!ports)
        return MCOP_NO_MEM;
    /* The chips come to now first: what they write to the program's memory on
       the way must not change a structure between the count and the list. */
    m68k_chipset_bus(ctx)->clock(ctx);
    num = view_ports(ctx, view, ports);
    count = view_write(ctx, ports, num, 0);
    cpr = m68k_read32(ctx, view + VIEW_LOFCPRLIST);
    old = l = list_of(ctx, cpr);
    if (!l || l->size < count * 4)
    {
        l = AllocVec(sizeof(*l), MEMF_CLEAR);
        if (!old)
            cpr = M68KEmu_HeapAlloc(ctx, CPR_SIZE, MEMF_PUBLIC);
        if (l && cpr)
            l->list = M68KEmu_HeapAlloc(ctx, count * 4, MEMF_CHIP | MEMF_REVERSE);
        if (!l || !l->list)
        {
            if (!old && cpr)
                M68KEmu_HeapFreeExact(ctx, cpr, CPR_SIZE);
            FreeVec(l);
            FreeVec(ports);
            return MCOP_NO_MEM;
        }
        l->size = count * 4;
        l->cpr = cpr;
        l->next = ctx->view_lists;
        ctx->view_lists = l;
        if (old)
            old->cpr = 0;
    }
    view_write(ctx, ports, num, l->list);
    l->num = num;
    memcpy(l->ports, ports, sizeof(l->ports));
    FreeVec(ports);
    m68k_write32(ctx, cpr, 0);
    m68k_write32(ctx, cpr + CPR_START, l->list);
    m68k_write16(ctx, cpr + CPR_MAXCOUNT, (UWORD)(l->size / 4));
    m68k_write32(ctx, view + VIEW_LOFCPRLIST, cpr);
    return MCOP_OK;
}

/* LoadView(). Nothing is shown for NULL and for a View without a list. The
   View of the program's screens is AROS's: it only ends one shown here. */
void m68k_view_load(struct M68KEmuContext *ctx, ULONG view)
{
    ULONG cpr, list = 0;

    if (view && view == ctx->screen_view && !list_shown(ctx))
        return;
    lists_free_replaced(ctx);
    if (view != ctx->screen_view && m68k_in_mem(ctx, view, VIEW_SIZE))
    {
        cpr = m68k_read32(ctx, view + VIEW_LOFCPRLIST);
        if (m68k_in_mem(ctx, cpr, CPR_SIZE))
            list = m68k_read32(ctx, cpr + CPR_START);
        if ((list & 1) || !m68k_in_mem(ctx, list, 4) || list >= ctx->chipset_ram)
            list = 0;
    }
    m68k_chips_frame(ctx, list);
    if (list)
        m68k_chipset_bus(ctx)->write16(ctx, R_DMACON, DMACON_VIEW);
    else
        m68k_chipset_bus(ctx)->write16(ctx, R_BPLCON0, BPLCON0_OFF);
}

/* FreeCprList(). One that was not made here is left alone. */
void m68k_view_free(struct M68KEmuContext *ctx, ULONG cpr)
{
    struct M68KViewList *l = list_of(ctx, cpr);

    if (!l)
        return;
    l->cpr = 0;
    M68KEmu_HeapFreeExact(ctx, cpr, CPR_SIZE);
    if (l == list_shown(ctx))
        m68k_view_load(ctx, 0);
    else
        lists_free_replaced(ctx);
}

/* InitVPort(): what was set for another ViewPort at this address is past. */
void m68k_view_port_init(struct M68KEmuContext *ctx, ULONG vp)
{
    struct M68KViewColors *c = colors_of(ctx, vp);

    if (c)
        memset(c->rgb, 0, sizeof(c->rgb));
}

/* Colour n of a ViewPort is now 0x0RGB. It is in the ColorMap already when
   there is one. In the lists it is changed wherever it has a place. */
void m68k_view_color(struct M68KEmuContext *ctx, ULONG vp, ULONG n, UWORD rgb)
{
    struct M68KViewColors *c;
    struct M68KViewList *l;
    LONG color;

    if (!m68k_read32(ctx, vp + VP_COLORMAP) && n < VIEW_COLORS)
    {
        c = colors_of(ctx, vp);
        if (!c)
        {
            c = AllocVec(sizeof(*c), MEMF_CLEAR);
            if (!c)
                return;
            c->vp = vp;
            c->next = ctx->view_colors;
            ctx->view_colors = c;
        }
        c->rgb[n] = rgb;
    }
    color = port_color(ctx, vp, n);
    if (color < 0)
        return;
    for (l = ctx->view_lists; l; l = l->next)
        for (UWORD i = 0; i < l->num; i++)
            if (l->ports[i].vp == vp && n < l->ports[i].num_colors)
            {
                m68k_chipset_bus(ctx)->clock(ctx);
                m68k_write16(ctx, l->ports[i].colors + n * 4 + 2, (UWORD)color);
            }
}

/* ScrollVPort(): the offsets, and the BitMap, of the RasInfo as they are now.
   With another number of planes the View has to be merged again. */
void m68k_view_scroll(struct M68KEmuContext *ctx, ULONG vp)
{
    struct Playfield pf[2];
    struct M68KViewList *l;

    if (!ctx->view_lists)
        return;
    /* Before the planes are counted, as in m68k_view_merge() */
    m68k_chipset_bus(ctx)->clock(ctx);
    for (l = ctx->view_lists; l; l = l->next)
        for (UWORD i = 0; i < l->num; i++)
            if (l->ports[i].vp == vp && playfields(ctx, vp, pf) == l->ports[i].planes)
            {
                struct CopperOut o = { ctx, l->ports[i].fetch, 0, FALSE };

                put_fetch(&o, &l->ports[i]);
            }
}

/* The line below a ViewPort of the View that is loaded */
LONG m68k_view_bottom(struct M68KEmuContext *ctx, ULONG vp)
{
    const ULONG gb = M68KEmu_FindLibBase(ctx, "graphics.library");
    const ULONG view = gb ? m68k_read32(ctx, gb + GB_ACTIVIEW) : 0;
    LONG line = word_at(ctx, vp + VP_DYOFFSET) + word_at(ctx, vp + VP_DHEIGHT);

    line += m68k_in_mem(ctx, view, VIEW_SIZE) ? word_at(ctx, view + VIEW_DYOFFSET) : 0x2C;
    return line < 0 ? 0 : line > LINES_END - 1 ? LINES_END - 1 : line;
}

/* The program ends. Its memory goes with its heap. */
void m68k_view_close(struct M68KEmuContext *ctx)
{
    struct M68KViewList *l;
    struct M68KViewColors *c;

    while ((l = ctx->view_lists))
    {
        ctx->view_lists = l->next;
        FreeVec(l);
    }
    while ((c = ctx->view_colors))
    {
        ctx->view_colors = c->next;
        FreeVec(c);
    }
}
