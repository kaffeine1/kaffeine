/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.
*/

#include <stdlib.h>

/* The list conversion and the records allocate through this. */
static int allocations, no_memory, fail_at = -1, blocks;
static void *counted_calloc(size_t count, size_t size)
{
    void *p = NULL;

    if (!no_memory && allocations != fail_at)
        p = calloc(count, size);
    allocations++;
    blocks += p != NULL;
    return p;
}
static void counted_free(void *p)
{
    blocks -= p != NULL;
    free(p);
}
#define calloc counted_calloc
#define free counted_free
#include "callback_fixture.h"

struct Hook { int unused; };
struct BitMap { UWORD BytesPerRow, Rows; UBYTE Flags, Depth; UWORD pad; UBYTE *Planes[8]; };
typedef UBYTE *PLANEPTR;
struct Layer { int unused; };
/* back is what the hidden layer keeps from the first creation. */
struct Layer_Info { struct Hook *BlankHook; const struct BitMap *back; UWORD back_bpr, back_rows; };
static struct Layer layer = { 0 };
static struct Hook old_hook = { 0 };
static struct Hook *previous;
static IPTR expected;
static int calls, shapes, objects;
static BOOL front;

/* A Layer_Info of a native screen, and what layers would give to the
   hidden layer when a constructor runs. */
enum { INFO = 0x13000, BITMAP = 0x14000, SUPER = 0x15000, LONG_LIST = 0x16000 };
static struct Layer_Info screen_info;
static struct Hook *root;

/* What records name, and what a constructor must be given. */
static struct BitMap bitmap = { 0 }, super_bitmap = { 0 };
static const void *want_bm = &bitmap, *want_super;

/* Two native screens. The first has a copy that the program opened and one
   of a locked public screen, the second only one of the latter kind. */
struct RastPort { struct BitMap *BitMap; };
struct Screen { int first; struct Layer_Info LayerInfo; struct RastPort RastPort; };
static struct BitMap screen_bitmap = { 0 }, other_bitmap = { 0 };
static struct Screen screen = { .RastPort = { &screen_bitmap } };
static struct Screen other_screen = { .RastPort = { &other_bitmap } };
enum { OPENED = 0x18000, LOCKED = 0x18200, OTHER = 0x18400, SCREEN_TYPE = 77, INFO_TYPE = 78 };

struct M68KStructLayout { UWORD shadow_type; };
static const struct M68KStructLayout *shadow_find_layout(const char *name)
{
    static const struct M68KStructLayout layout = { SCREEN_TYPE }, info = { INFO_TYPE };

    if (!strcmp(name, "Layer_Info"))
        return &info;
    return strcmp(name, "Screen") ? NULL : &layout;
}

static APTR shadow_lookup(const struct M68KEmuContext *ctx, ULONG addr)
{
    for (ULONG i = 0; i < ctx->num_shadows; i++)
        if (ctx->shadow_map[i].m68k_addr == addr)
            return ctx->shadow_map[i].native_ptr;
    return NULL;
}

#define resolve_rp(ctx, addr) m68k_to_host(ctx, addr)
#define shadow_create_by_name(ctx, name, ptr) (objects++, OBJECT)
#define m68k_log(...) ((void)0)

/* A Layer_Info from NewLayerInfo() and what native code got for it. */
enum { OWN_INFO = 0x7f000008, PAIRS = 0x17000, BM_A = 0x19000 };
static struct Layer_Info own_info;
static struct Layer own_layers[8];
static int natives, deletions;
static BOOL native_fails, delete_refused, no_pair;
static const struct BitMap *own_bm;
static const struct Layer *last_layer;
static struct Hook *layer_hook;        /* of the last layer */

static struct Layer *own_native(const struct BitMap *bm, struct Hook *hook)
{
    struct Layer *made = native_fails ? NULL : &own_layers[natives++ % 8];

    own_bm = bm;
    last_layer = made;
    layer_hook = hook;
    if (!own_info.back)
    {
        own_info.back = bm;
        own_info.back_bpr = bm->BytesPerRow;
        own_info.back_rows = bm->Rows;
    }
    /* A layer never reaches past its planes. */
    for (int i = 0; i < bm->Depth; i++)
        if (bm->Planes[i] >= arena && bm->Planes[i] < arena + sizeof(arena))
        {
            CHECK(bm->BytesPerRow >= own_info.back_bpr && bm->Rows >= own_info.back_rows);
            if (hook == LAYERS_BACKFILL)
                *bm->Planes[i] = 0;
        }
    return made;
}

/* The pair itself is under test in rastport-fields-in. */
static int pairs;
static ULONG pair_addr = OBJECT;
static ULONG m68k_program_layer_shadow(const struct M68KEmuContext *ctx, const struct Layer *l)
{
    CHECK(l);
    pairs++;
    return no_pair ? 0 : pair_addr;
}

static BOOL DeleteLayer(LONG dummy, const struct Layer *l)
{
    CHECK(l >= own_layers && l < own_layers + 8);
    deletions++;
    return !delete_refused;
}

static int releases;
static void m68k_layer_release(const struct M68KEmuContext *ctx, ULONG ml) { releases++; }
static BOOL m68k_layer_borrowed(const struct M68KEmuContext *ctx, ULONG ml) { return FALSE; }
static ULONG m68k_layer_pair(const struct M68KEmuContext *ctx, const struct Layer *l);
static void m68k_program_layers_dead(struct M68KEmuContext *ctx, const struct Layer_Info *li);

static void m68k_bptr_drop(const struct M68KEmuContext *ctx, ULONG handle)
{
    CHECK(handle == OWN_INFO);
    ctx->handles[(handle - 0x7f000000) / 4] = 0;
}

/* The native list still has its BitMap when it goes. */
static int disposals, blocks_then;
static void DisposeLayerInfo(const struct Layer_Info *li)
{
    CHECK(li == &own_info);
    disposals++;
    blocks_then = blocks;
}

static struct Hook *install(const void *object, const struct Hook *hook)
{
    calls++;
    /* the last layer, as native code has it or by the address of its pair */
    if (object == last_layer || (object >= (const void *)(arena + PAIRS) && object < (const void *)(arena + BM_A)))
    {
        struct Hook *old = layer_hook;

        layer_hook = (struct Hook *)hook;
        return old;
    }
    CHECK(object == arena + OBJECT);
    CHECK((IPTR)hook == expected);
    return previous;
}
#define InstallLayerHook install

static struct Hook *blank_hook(const void *li)
{
    struct Hook *hook;

    CHECK(li == arena + OBJECT || li == &screen_info || li == &own_info ||
          li == &screen.LayerInfo || li == &other_screen.LayerInfo);
    memcpy(&hook, li, sizeof(hook));
    return hook;
}

static struct Hook *InstallLayerInfoHook(void *li, struct Hook *hook)
{
    struct Hook *old = blank_hook(li);

    calls++;
    memcpy(li, &hook, sizeof(hook));
    return old;
}

static void DoHookClipRects(const struct Hook *hook, const void *rp, const void *rect)
{
    calls++;
    CHECK((IPTR)hook == expected);
}

static void m68k_layer_refresh(const struct M68KEmuContext *ctx, const struct Layer *l)
{
    CHECK(l == (const struct Layer *)(arena + OBJECT));
}

static APTR ChangeLayerShape(const void *object, const void *shape, const void *hook)
{
    shapes++;
    CHECK(!hook && shape == arena + OBJECT);
    return arena + OBJECT;
}

static void CollectPixelsLayer(const void *object, const void *region, const void *hook)
{
    CHECK(!hook);
}

static struct Layer *create_hook(BOOL upfront, const void *li, const void *bm,
    LONG x, LONG y, LONG r, LONG b, ULONG flags, const struct Hook *hook, const void *bm2)
{
    calls++;
    CHECK(upfront == front && (IPTR)hook == expected);
    if (li == &own_info)
        return own_native(bm, (struct Hook *)expected);
    CHECK(bm == want_bm && bm2 == want_super);
    CHECK(blank_hook(li) == root);
    return &layer;
}
#define CreateUpfrontLayer(li, bm, x, y, r, b, flags, bm2) \
    create_hook(TRUE, li, bm, x, y, r, b, flags, (struct Hook *)expected, bm2)
#define CreateBehindLayer(li, bm, x, y, r, b, flags, bm2) \
    create_hook(FALSE, li, bm, x, y, r, b, flags, (struct Hook *)expected, bm2)
#define CreateUpfrontHookLayer(...) create_hook(TRUE, __VA_ARGS__)
#define CreateBehindHookLayer(...) create_hook(FALSE, __VA_ARGS__)

/* As in layers the last item of a kind counts. */
static IPTR last_tag(ULONG tag, IPTR value, struct TagItem *list)
{
    const struct TagItem *t;

    while ((t = NextTagItem(&list)))
        if (t->ti_Tag == tag)
            value = t->ti_Data;
    return value;
}

static struct Layer *create_tags(BOOL upfront, const void *li, const void *bm,
    LONG x, LONG y, LONG r, LONG b, ULONG flags, struct TagItem *tags)
{
    calls++;
    CHECK(upfront == front);
    CHECK(!FindTagItem(LA_ShapeHook, tags));
    CHECK(GetTagData(LA_Hidden, 0, tags) == 1);
    CHECK(last_tag(LA_BackfillHook, 0, tags) == expected);
    if (li == &own_info)
        return own_native(bm, (struct Hook *)expected);
    CHECK(bm == want_bm && last_tag(LA_SuperBitMap, 0, tags) == (IPTR)want_super);
    CHECK(blank_hook(li) == root);
    return (struct Layer *)(arena + OBJECT);
}
#define CreateUpfrontLayerTagList(...) create_tags(TRUE, __VA_ARGS__)
#define CreateBehindLayerTagList(...) create_tags(FALSE, __VA_ARGS__)

#include "callback_vectors.inc"

/* No layer goes away unseen here. */
static ULONG m68k_layer_pair(const struct M68KEmuContext *ctx, const struct Layer *l)
{
    const struct M68KProgramLayer *made = ctx->program_layers;

    while (made && made->native != l)
        made = made->next;
    return made ? made->ml : 0;
}

/* Of this only the end of the records matters here. */
static void m68k_program_layers_dead(struct M68KEmuContext *ctx, const struct Layer_Info *li)
{
    struct M68KProgramLayer **link = &ctx->program_layers, *l;

    while ((l = *link))
        if (l->li == li)
        {
            *link = l->next;
            FreeVec(l);
        }
        else
            link = &l->next;
}

/* The previous hook comes back, and the new one is in its place. */
static void check_install(IPTR old)
{
    previous = (struct Hook *)old;
    screen_info.BlankHook = previous;
    const IPTR result = old > 1 ? m68k_bptr_out(&state, old) : old;

    regs.a[0] = OBJECT;
    CHECK(CALL(layers_198) == result);
    regs.a[0] = INFO;
    CHECK(CALL(layers_204) == result);
    CHECK((IPTR)screen_info.BlankHook == expected);
}

static void check_backfill(ULONG value, IPTR result)
{
    calls = 0;
    expected = result;
    regs.a[1] = value;
    check_install(1);
    check_install(0);
    check_install((IPTR)&old_hook);

    root = screen_info.BlankHook;
    regs.a[1] = BITMAP;
    regs.a[3] = value;
    front = TRUE;
    CHECK(CALL(layers_186) == OBJECT);
    front = FALSE;
    CHECK(CALL(layers_192) == OBJECT);

    regs.a[2] = LIST;
    item(LIST, LA_ShapeHook, CODE);
    item(LIST + 8, TAG_MORE, MORE);
    item(MORE, LA_BackfillHook, value);
    item(MORE + 8, LA_Hidden, 1);
    item(MORE + 16, TAG_DONE, 0);
    front = TRUE;
    CHECK(CALL(layers_234) == OBJECT);
    front = FALSE;
    CHECK(CALL(layers_240) == OBJECT);
    CHECK(calls == 10);

    regs.a[0] = value;
    CHECK(!CALL(layers_216));
    CHECK(calls == (value == CODE ? 10 : 11));
}

/* Every constructor starts with the same value in the Layer_Info. */
typedef IPTR (*Vector)(struct M68KEmuContext *, void *);
static const Vector create[] = {
    layers_36, layers_42, layers_186, layers_192, layers_234, layers_240 };

static void check_layer_info(ULONG li, IPTR stored, IPTR result)
{
    root = (struct Hook *)result;
    expected = 0;
    regs.a[1] = BITMAP;
    regs.a[3] = 0;
    item(LIST, LA_Hidden, 1);
    item(LIST + 8, LA_BackfillHook, 0);
    item(LIST + 16, TAG_DONE, 0);
    for (int i = 0; i < 6; i++)
    {
        memcpy(m68k_to_host_or_shadow(&state, li), &stored, sizeof(stored));
        calls = 0;
        front = !(i & 1);
        regs.a[0] = li;
        regs.a[2] = LIST;
        CHECK(CALL(create[i]) == OBJECT);
        CHECK(li == OBJECT || calls == 1);
    }
}

static void check_layer_infos(void)
{
    IPTR address;

    /* The program stored its hook, as a 68k address and as a pointer to
       it, or left a native address there. */
    item(OBJECT, CODE, CODE);
    memcpy(&address, arena + OBJECT, sizeof(address));
    check_layer_info(OBJECT, address, 0);
    check_layer_info(OBJECT, CODE, 0);
    check_layer_info(OBJECT, (IPTR)(arena + CODE), 0);
    check_layer_info(OBJECT, (IPTR)&old_hook, 0);
    check_layer_info(OBJECT, 0, 0);
    check_layer_info(OBJECT, 1, 1);
    check_layer_info(INFO, (IPTR)&old_hook, (IPTR)&old_hook);
    check_layer_info(INFO, 1, 1);

    /* The installer hands out no such value either. */
    memcpy(arena + OBJECT, &address, sizeof(address));
    regs.a[0] = OBJECT;
    regs.a[1] = 1;
    CHECK(!CALL(layers_204) && blank_hook(arena + OBJECT) == LAYERS_NOBACKFILL);
    regs.a[1] = CODE;
    CHECK(CALL(layers_204) == 1 && blank_hook(arena + OBJECT) == LAYERS_BACKFILL);
}

/* One of the six calls on a Layer_Info of the program that holds the
   program's hook. A3 is set for every call: only the hook calls have it. */
static ULONG program_info = OBJECT;
static ULONG construct(int i, ULONG bm, ULONG super, ULONG hook, ULONG flags)
{
    calls = allocations = objects = pairs = 0;
    front = !(i & 1);
    root = program_info == OWN_INFO ? own_info.BlankHook : NULL;
    /* the program's own hook fills nothing on its own list */
    expected = i >= 2 && (hook == 1 || (program_info == OWN_INFO && layer_program_hook(hook)));
    regs.a[0] = program_info;
    regs.a[1] = bm;
    regs.a[2] = i < 4 ? super : LIST;
    regs.a[3] = hook;
    regs.d[4] = flags;
    /* a later item of the same kind wins */
    item(LIST, LA_BackfillHook, !hook);
    item(LIST + 8, LA_SuperBitMap, super ? 0 : SUPER);
    item(LIST + 16, TAG_SKIP, 1);
    item(LIST + 24, LA_ShapeHook, CODE);
    item(LIST + 32, LA_ShapeHook, CODE);
    item(LIST + 40, TAG_MORE, MORE);
    item(MORE, LA_BackfillHook, hook);
    item(MORE + 8, LA_SuperBitMap, super);
    item(MORE + 16, LA_Hidden, 1);
    item(MORE + 24, TAG_DONE, 0);
    item(OBJECT, CODE, CODE);
    const ULONG result = CALL(create[i]);
    regs.d[4] = 0;
    return result;
}

static void check_made(int i, ULONG bm, ULONG super, ULONG hook, ULONG flags,
    const void *native, const void *native_super)
{
    want_bm = native;
    want_super = native_super;
    CHECK(construct(i, bm, super, hook, flags) == OBJECT);
    /* A layer on the list of a screen gets a pair and a record, except over
       the program's own bytes. */
    const BOOL pair = program_info != OBJECT && !layer_program_bytes(&state, native);
    struct M68KProgramLayer *made = state.program_layers;
    /* the program's Layer_Info was cleaned first, a native one is left alone */
    CHECK(calls == (program_info == OBJECT ? 2 : 1) && objects == (!pair && i < 4));
    CHECK(pairs == pair && !made == !pair);
    CHECK(!made || (made->ml == OBJECT && !made->next && made->native &&
                    made->li == m68k_to_host_or_shadow(&state, program_info)));
    FreeVec(made);
    state.program_layers = NULL;
    want_bm = &bitmap;
    want_super = NULL;
}

/* Zero, no native call, nothing allocated or recorded, and every byte of
   the program is as it was, its Layer_Info included. */
static const struct M68KProgramLayer *living;
static void check_nothing_done(ULONG result, const UBYTE *before, ULONG records)
{
    CHECK(!result && !calls && !allocations && !objects && !pairs && state.program_layers == living);
    CHECK(state.num_shadows == records && !memcmp(before, arena, sizeof(arena)));
}

static void check_refused(int i, ULONG bm, ULONG super, ULONG hook, ULONG flags)
{
    static UBYTE before[sizeof(arena)];
    const ULONG records = state.num_shadows;

    /* This first call only writes the arguments and lists. */
    construct(i, bm, super, hook, flags);
    item(OBJECT, CODE, CODE);
    memcpy(before, arena, sizeof(arena));
    const struct M68KProgramList *list = state.program_lists;
    const struct M68KProgramList old = list ? *list : (struct M68KProgramList){ 0 };
    const struct BitMap header = old.header ? *old.header : (struct BitMap){ 0 };
    const ULONG result = construct(i, bm, super, hook, flags);
    check_nothing_done(result, before, records);
    CHECK(state.program_lists == list && (!list || !memcmp(&old, list, sizeof(old))));
    CHECK(!old.header || !memcmp(&header, old.header, sizeof(header)));
}

/* BitMaps for a new layer: a native one, the program's own, none. */
static void check_bitmaps(ULONG handle)
{
    enum { OWN = CODE + 0x100 };

    memset(arena + OWN, 0xa5, 0x100);
    for (int i = 0; i < 6; i++)
    {
        for (ULONG hook = 0; hook < 2; hook++)
        {
            check_made(i, BITMAP, 0, hook, 0, &bitmap, NULL);
            check_made(i, handle, 0, hook, 0, &old_hook, NULL);
            check_made(i, BITMAP, SUPER, hook, LAYERSUPER, &bitmap, &super_bitmap);
            check_made(i, BITMAP, handle, hook, LAYERSUPER, &bitmap, &old_hook);
            check_made(i, BITMAP, SUPER, hook, 0, &bitmap, &super_bitmap);
            /* what is left in A2 does not matter without LAYERSUPER */
            check_made(i, BITMAP, OWN, hook, 0, &bitmap, NULL);
            check_refused(i, BITMAP, OWN, hook, LAYERSUPER);
            check_refused(i, BITMAP, 0, hook, LAYERSUPER);
            check_refused(i, 0, 0, hook, 0);
            check_refused(i, handle + 4, 0, hook, 0);
            check_refused(i, sizeof(arena), 0, hook, 0);
        }
        check_refused(i, OWN, 0, 0, 0);
        check_refused(i, OWN, SUPER, 0, LAYERSUPER);
        check_refused(i, OWN, 0, CODE, 0);
        /* without a backfill the address passes on, but the calls without
           a hook argument do not look at A3 */
        if (i < 2)
            check_refused(i, OWN, 0, 1, 0);
        else
        {
            check_made(i, OWN, 0, 1, 0, arena + OWN, NULL);
            check_refused(i, OWN, OWN, 1, LAYERSUPER);
            /* a super BitMap is drawn whatever the hook */
            check_refused(i, OWN, SUPER, 1, LAYERSUPER);
        }
    }

    /* The list conversion takes 256 items, so a later hook is not one. */
    static UBYTE before[sizeof(arena)];
    for (int n = 0; n < 256; n++)
        item(LONG_LIST + 8 * n, LA_Hidden, 1);
    item(LONG_LIST + 8 * 256, LA_BackfillHook, 1);
    item(LONG_LIST + 8 * 257, TAG_DONE, 0);
    item(OBJECT, CODE, CODE);
    regs.a[0] = OBJECT;
    regs.a[1] = OWN;
    regs.a[2] = LONG_LIST;
    memcpy(before, arena, sizeof(arena));
    for (int i = 4; i < 6; i++)
    {
        calls = allocations = objects = 0;
        check_nothing_done(CALL(create[i]), before, state.num_shadows);
    }

    /* No memory for the list: the checked hook would be lost. */
    no_memory = TRUE;
    for (int i = 4; i < 6; i++)
    {
        CHECK(!construct(i, OWN, 0, 1, 0) && !calls);
        CHECK(!construct(i, BITMAP, 0, 0, 0) && !calls);
    }
    no_memory = FALSE;

    /* No list at all is the default backfill. */
    regs.a[2] = 0;
    regs.a[1] = OWN;
    calls = 0;
    CHECK(!CALL(layers_234) && !CALL(layers_240) && !calls);
}

static void add_record(ULONG addr, APTR native, UWORD type)
{
    state.shadow_map[state.num_shadows].m68k_addr = addr;
    state.shadow_map[state.num_shadows].native_ptr = native;
    state.shadow_map[state.num_shadows++].type = type;
}

/* The sc_BitMap of a Screen copy: only for the same screen's Layer_Info,
   never with LAYERSUPER. */
static void check_screen_bitmaps(void)
{
    const ULONG records = state.num_shadows;

    /* only the address that a case needs: the fixture has few records */
    add_record(OPENED, &screen, M68K_SHADOW_SCREEN);
    add_record(OPENED + M68K_SCR_LAYERINFO, &screen.LayerInfo, INFO_TYPE);
    add_record(LOCKED, &screen, SCREEN_TYPE);
    add_record(OTHER, &other_screen, SCREEN_TYPE);
    add_record(OTHER + M68K_SCR_LAYERINFO, &other_screen.LayerInfo, INFO_TYPE);
    for (int i = 0; i < 6; i++)
    {
        static const ULONG hooks[] = { 0, 1, CODE };

        for (int h = 0; h < 3; h++)
        {
            const ULONG hook = hooks[h];

            program_info = OPENED + M68K_SCR_LAYERINFO;
            check_made(i, OPENED + M68K_SCR_BITMAP, 0, hook, 0, &screen_bitmap, NULL);
            check_made(i, LOCKED + M68K_SCR_BITMAP, 0, hook, 0, &screen_bitmap, NULL);
            check_refused(i, OPENED + M68K_SCR_BITMAP, SUPER, hook, LAYERSUPER);
            check_refused(i, BITMAP, OPENED + M68K_SCR_BITMAP, hook, LAYERSUPER);
            check_made(i, BITMAP, OPENED + M68K_SCR_BITMAP, hook, 0, &bitmap, NULL);
            program_info = OTHER + M68K_SCR_LAYERINFO;
            check_made(i, OTHER + M68K_SCR_BITMAP, 0, hook, 0, &other_bitmap, NULL);
            if (i < 2 || hook != 1)
            {
                check_refused(i, OPENED + M68K_SCR_BITMAP, 0, hook, 0);
                program_info = OPENED + M68K_SCR_LAYERINFO;
                check_refused(i, OTHER + M68K_SCR_BITMAP, 0, hook, 0);
                program_info = OBJECT;
                check_refused(i, OPENED + M68K_SCR_BITMAP, 0, hook, 0);
                /* a retired record, one of another type, a screen without
                   its BitMap, no record of the Layer_Info */
                program_info = OPENED + M68K_SCR_LAYERINFO;
                state.shadow_map[records].saved_addr_only = TRUE;
                check_refused(i, OPENED + M68K_SCR_BITMAP, 0, hook, 0);
                state.shadow_map[records].saved_addr_only = FALSE;
                state.shadow_map[records].type = 1;
                check_refused(i, OPENED + M68K_SCR_BITMAP, 0, hook, 0);
                state.shadow_map[records].type = M68K_SHADOW_SCREEN;
                screen.RastPort.BitMap = NULL;
                check_refused(i, OPENED + M68K_SCR_BITMAP, 0, hook, 0);
                screen.RastPort.BitMap = &screen_bitmap;
                program_info = LOCKED + M68K_SCR_LAYERINFO;
                check_refused(i, LOCKED + M68K_SCR_BITMAP, 0, hook, 0);
            }
            else
            {
                /* the program's bytes, as for its own BitMap */
                check_made(i, OPENED + M68K_SCR_BITMAP, 0, 1, 0,
                    arena + OPENED + M68K_SCR_BITMAP, NULL);
            }
        }
    }
    program_info = OBJECT;
    state.num_shadows = records;
}

/* ── The program's own BitMaps on a Layer_Info from NewLayerInfo() ── */

enum { BM_B = 0x19100, BM_C = 0x19200, PLANE_A = 0x2000, PLANE_B = 0xa000,
       OUTSIDE = sizeof(arena) + 0x1000 };

static void put_bitmap(ULONG addr, UWORD bpr, UWORD rows, UBYTE flags, UBYTE depth, ULONG plane)
{
    m68k_write32(&state, addr, (ULONG)bpr << 16 | rows);
    m68k_write32(&state, addr + 4, (ULONG)flags << 24 | (ULONG)depth << 16 | 0xbeef);
    for (int i = 0; i < 8; i++)
        m68k_write32(&state, addr + 8 + 4 * i, i ? 0 : plane);
}

static void new_list(void)
{
    static const struct Layer_Info empty = { 0 };

    own_info = empty;
    state.handles[2] = (IPTR)&own_info;
    program_info = OWN_INFO;
}

static ULONG own_create_hook(int i, ULONG bm, ULONG hook)
{
    static int next;

    pair_addr = PAIRS + 0x200 * (next++ & 7);
    const ULONG ml = construct(i, bm, 0, hook, 0);
    CHECK(!ml || ml == pair_addr);
    pair_addr = OBJECT;
    living = state.program_layers;
    return ml;
}

static ULONG own_create(int i, ULONG bm)
{
    return own_create_hook(i, bm, 0);
}

static ULONG own_delete(ULONG ml)
{
    regs.a[0] = 0;
    regs.a[1] = ml;
    const ULONG result = CALL(layers_90);
    living = state.program_layers;
    return result;
}

/* Makes a layer and deletes it. */
static BOOL own_cycle(int i, ULONG bm)
{
    const ULONG ml = own_create(i, bm);

    return ml && own_delete(ml);
}

static void own_dispose(void)
{
    const BOOL used = state.program_layers != NULL;

    disposals = 0;
    regs.a[0] = OWN_INFO;
    CHECK(!CALL(layers_150) && disposals == 1 && !state.handles[2]);
    CHECK(!state.program_lists && !state.program_layers);
    CHECK(used || !blocks);
    living = NULL;
}

/* Each of these refusals is the BitMap's own. */
static void check_own_headers(int i)
{
    static const struct { UWORD bpr, rows; UBYTE flags, depth; BOOL ok; } headers[] = {
        { 80, 400, 0, 1, TRUE }, { 2, 1, 0, 1, TRUE }, { 4094, 8, 0, 8, TRUE }, { 2, 32767, 0, 1, TRUE },
        { 80, 400, 0xff & ~(BMF_INTERLEAVED | BMF_SPECIALFMT), 5, TRUE },
        { 79, 400, 0, 1, FALSE }, { 0, 400, 0, 1, FALSE }, { 4096, 8, 0, 1, FALSE },
        { 80, 0, 0, 1, FALSE }, { 2, 32768, 0, 1, FALSE }, { 80, 400, 0, 0, FALSE }, { 80, 400, 0, 9, FALSE },
        { 80, 400, BMF_INTERLEAVED, 1, FALSE }, { 80, 400, BMF_SPECIALFMT, 1, FALSE },
    };

    for (unsigned n = 0; n < sizeof(headers) / sizeof(headers[0]); n++)
    {
        new_list();
        put_bitmap(BM_A, headers[n].bpr, headers[n].rows, headers[n].flags, headers[n].depth, PLANE_A);
        if (headers[n].ok)
        {
            const ULONG ml = own_create(i, BM_A);
            CHECK(ml && own_bm == state.program_lists->header);
            CHECK(own_bm->BytesPerRow == headers[n].bpr && own_bm->Rows == headers[n].rows &&
                  own_bm->Depth == headers[n].depth && !own_bm->Flags && own_bm->Planes[0] == arena + PLANE_A);
            CHECK(own_delete(ml));
        }
        else
            check_refused(i, BM_A, 0, 0, 0);
        own_dispose();
    }

    new_list();
    put_bitmap(BM_A + 1, 80, 400, 0, 1, PLANE_A);
    check_refused(i, BM_A + 1, 0, 0, 0);
    put_bitmap(BM_A, 80, 400, 0, 1, PLANE_A);
    check_refused(i, BM_A, 0, 0, LAYERSUPER);
    check_refused(i, BM_A, BM_A, 1, LAYERSUPER);
    check_refused(i, BM_A, SUPER, 1, LAYERSUPER);
    check_refused(i, BITMAP, BM_A, 0, LAYERSUPER);
    check_refused(i, 0, 0, 0, 0);
    check_refused(i, sizeof(arena) - 38, 0, 0, 0);

    /* the BitMap inside a Screen copy, and the same bytes without one */
    put_bitmap(OPENED + M68K_SCR_BITMAP, 80, 400, 0, 1, PLANE_A);
    add_record(OPENED, &screen, M68K_SHADOW_SCREEN);
    check_refused(i, OPENED + M68K_SCR_BITMAP, 0, 0, 0);
    check_refused(i, OPENED + M68K_SCR_BITMAP, 0, 1, 0);
    state.num_shadows--;
    CHECK(own_cycle(i, OPENED + M68K_SCR_BITMAP));
    own_dispose();

    /* planes that native code skips, and one at the end of the memory */
    new_list();
    put_bitmap(BM_A, 80, 400, 0, 6, 0);
    m68k_write32(&state, BM_A + 12, 0xffffffff);
    m68k_write32(&state, BM_A + 16, OUTSIDE);
    m68k_write32(&state, BM_A + 20, sizeof(arena) - 80 * 400 + 2);
    m68k_write32(&state, BM_A + 24, sizeof(arena) - 80 * 400);
    m68k_write32(&state, BM_A + 28, 0xfffffffe);
    m68k_write32(&state, BM_A + 32, PLANE_A);
    CHECK(own_cycle(i, BM_A));
    CHECK(!own_bm->Planes[0] && own_bm->Planes[1] == (PLANEPTR)-1 && !own_bm->Planes[2] && !own_bm->Planes[3] &&
          own_bm->Planes[4] == arena + sizeof(arena) - 80 * 400 && !own_bm->Planes[5] && !own_bm->Planes[6]);
    own_dispose();
}

/* One BitMap at a time while a layer lives, and no smaller one after it. */
static void check_own_sizes(int i)
{
    new_list();
    put_bitmap(BM_A, 40, 200, 0, 2, PLANE_A);
    put_bitmap(BM_B, 40, 200, 0, 2, PLANE_B);
    const ULONG first = own_create(i, BM_A), second = own_create(5 - i, BM_A);
    CHECK(first && second);
    check_refused(i, BM_B, 0, 0, 0);
    check_refused(i, BITMAP, 0, 0, 0);
    m68k_write32(&state, BM_A + 12, OUTSIDE);       /* still no plane */
    const ULONG third = own_create(i, BM_A);
    CHECK(third && own_delete(third));
    m68k_write32(&state, BM_A + 12, PLANE_B);
    check_refused(i, BM_A, 0, 0, 0);
    CHECK(own_delete(first));
    delete_refused = TRUE;
    CHECK(!own_delete(second) && state.program_layers);
    delete_refused = FALSE;
    check_refused(i, BM_B, 0, 0, 0);
    CHECK(own_delete(second) && !state.program_layers);

    /* None is left: a header at the same place with the new planes. */
    CHECK(own_cycle(i, BM_B) && own_bm == own_info.back && own_bm->Planes[0] == arena + PLANE_B);
    put_bitmap(BM_A, 80, 200, 0, 1, PLANE_A);
    CHECK(own_cycle(i, BM_A) && own_bm == own_info.back && own_bm->BytesPerRow == 80);
    check_refused(i, BM_B, 0, 0, 0);
    /* a maximum of each kind */
    put_bitmap(BM_C, 40, 400, 0, 1, 0);
    CHECK(own_cycle(i, BM_C));
    put_bitmap(BM_C, 40, 400, 0, 1, PLANE_A);
    check_refused(i, BM_C, 0, 0, 0);
    put_bitmap(BM_C, 80, 398, 0, 1, PLANE_A);
    check_refused(i, BM_C, 0, 0, 0);
    put_bitmap(BM_C, 80, 400, 0, 1, PLANE_A);
    CHECK(own_cycle(i, BM_C));
    check_refused(i, BITMAP, 0, 0, 0);
    own_dispose();
    new_list();
    put_bitmap(BM_A, 40, 400, 0, 1, PLANE_A);
    put_bitmap(BM_B, 80, 200, 0, 1, 0);
    put_bitmap(BM_C, 80, 200, 0, 1, PLANE_B);
    CHECK(own_cycle(i, BM_A) && own_cycle(i, BM_B));
    check_refused(i, BM_C, 0, 0, 0);
    own_dispose();

    /* Large, small without planes, small with planes. The hidden layer has
       the first size, also when the first creation failed. */
    for (int fails = 0; fails < 3; fails++)
    {
        new_list();
        put_bitmap(BM_A, 80, 400, 0, 1, PLANE_A);
        put_bitmap(BM_B, 40, 200, 0, 1, fails ? OUTSIDE : 0xffffffff);
        put_bitmap(BM_C, 40, 200, 0, 1, PLANE_B);
        native_fails = fails == 1;
        no_pair = fails == 2;
        deletions = 0;
        CHECK(fails ? !own_create(i, BM_A) : own_cycle(i, BM_A));
        CHECK(!state.program_layers && deletions == (fails != 1) && own_info.back_bpr == 80);
        CHECK(fails != 2 || layer_hook == LAYERS_NOBACKFILL);
        native_fails = no_pair = FALSE;
        CHECK(own_cycle(i, BM_B) && own_bm == own_info.back);
        check_refused(i, BM_C, 0, 0, 0);
        own_dispose();
    }
}

/* Native BitMaps, lists that go with a layer, no memory. */
static void check_own_ends(int i)
{
    put_bitmap(BM_A, 80, 400, 0, 1, PLANE_A);
    put_bitmap(BM_B, 40, 200, 0, 1, PLANE_B);
    new_list();
    CHECK(own_cycle(i, BITMAP) && own_bm == &bitmap && !state.program_lists->header);
    CHECK(own_cycle(i, SUPER) && own_bm == &super_bitmap);
    check_refused(i, BM_A, 0, 0, 0);
    own_dispose();

    new_list();
    CHECK(own_cycle(i, BM_A));
    own_dispose();
    CHECK(blocks_then == 2);        /* the record of the list and the header */

    new_list();
    CHECK(own_create(i, BM_A));
    struct BitMap *header = state.program_lists->header;
    own_dispose();
    CHECK(blocks == 1 && header->Rows == 400 && header->Planes[0] == arena + PLANE_A);
    /* the next list at that address knows nothing of the layer left behind */
    FreeVec(header);
    new_list();
    CHECK(own_cycle(i, BM_B));
    CHECK(own_cycle(i, BM_A));
    own_dispose();

    for (int n = 0; ; n++)
    {
        new_list();
        fail_at = n;
        const ULONG ml = own_create(i, BM_A);
        fail_at = -1;
        CHECK(!state.program_lists || ml || (!state.program_lists->header && !state.program_lists->max_rows));
        CHECK(ml ? own_delete(ml) : !calls && !state.program_layers);
        own_dispose();
        if (ml)
        {
            CHECK(n == (i < 4 ? 3 : 4));
            break;
        }
    }
}

/* An installer's call, and the hook that native code has after it. */
static BOOL installs(Vector vector, ULONG object, ULONG hook, ULONG old, IPTR native)
{
    regs.a[0] = object;
    regs.a[1] = hook;
    const ULONG result = CALL(vector);
    return result == old && (IPTR)(vector == layers_198 ? layer_hook : own_info.BlankHook) == native;
}

/* The program's hook is not called. It prevents the clearing and comes back
   from the installers. */
static void check_own_hooks(int i, ULONG handle)
{
    enum { FIRST = CODE, SECOND = CODE + 0x20 };

    put_bitmap(BM_A, 80, 400, 0, 1, PLANE_A);
    new_list();
    CHECK(installs(layers_204, OWN_INFO, FIRST, 0, 1));     /* before any layer */
    CHECK(installs(layers_204, OWN_INFO, SECOND, FIRST, 1));
    CHECK(installs(layers_204, OWN_INFO, 1, SECOND, 1));
    CHECK(installs(layers_204, OWN_INFO, 0, 1, 0));
    CHECK(installs(layers_204, OWN_INFO, handle, 0, (IPTR)&old_hook));
    CHECK(installs(layers_204, OWN_INFO, FIRST, handle, 1));

    arena[PLANE_A] = 0x5a;
    const ULONG ml = own_create_hook(i, BM_A, SECOND);
    CHECK(ml && arena[PLANE_A] == (i < 2 ? 0 : 0x5a));      /* no hook argument */
    CHECK(installs(layers_198, ml, FIRST, i < 2 ? 0 : SECOND, 1));
    CHECK(installs(layers_198, ml, 1, FIRST, 1));
    CHECK(installs(layers_198, ml, 0, 1, 0));
    CHECK(installs(layers_198, ml, SECOND, 0, 1));
    CHECK(installs(layers_198, ml, handle, SECOND, (IPTR)&old_hook));
    CHECK(installs(layers_198, ml, SECOND, handle, 1));
    CHECK(installs(layers_204, OWN_INFO, SECOND, FIRST, 1));
    no_pair = TRUE;
    CHECK(!own_create_hook(i, BM_A, FIRST));
    no_pair = FALSE;
    CHECK(installs(layers_204, OWN_INFO, FIRST, SECOND, 1));
    CHECK(own_delete(ml));
    CHECK(own_cycle(i, BM_A));
    CHECK(installs(layers_204, OWN_INFO, SECOND, FIRST, 1));
    own_dispose();
    new_list();
    CHECK(installs(layers_204, OWN_INFO, 0, 0, 0));
    own_dispose();

    /* on a screen's list the default stays */
    add_record(OPENED + M68K_SCR_LAYERINFO, &screen.LayerInfo, INFO_TYPE);
    program_info = OPENED + M68K_SCR_LAYERINFO;
    const ULONG other = own_create_hook(i, BITMAP, SECOND);
    layer_hook = LAYERS_BACKFILL;
    CHECK(installs(layers_198, other, FIRST, 0, 0) && installs(layers_198, other, 1, 0, 1));
    CHECK(other && installs(layers_198, other, 0, 1, 0));
    m68k_program_layers_dead(&state, &screen.LayerInfo);
    living = NULL;
    state.num_shadows--;
}

static void check_own_lists(ULONG handle)
{
    memset(arena + BM_A, 0, 0x300);
    for (int i = 0; i < 6; i++)
    {
        check_own_headers(i);
        check_own_sizes(i);
        check_own_ends(i);
        check_own_hooks(i, handle);
    }
    program_info = OBJECT;
}

int main(void)
{
    state.shadow_map[0].m68k_addr = INFO;
    state.shadow_map[0].native_ptr = &screen_info;
    state.shadow_map[1].m68k_addr = BITMAP;
    state.shadow_map[1].native_ptr = &bitmap;
    state.shadow_map[2].m68k_addr = SUPER;
    state.shadow_map[2].native_ptr = &super_bitmap;
    state.num_shadows = 3;
    check_layer_infos();
    check_backfill(CODE, 0);

    /* An old entry at that address names another native object. */
    state.shadow_map[3].m68k_addr = CODE;
    state.shadow_map[3].native_ptr = &layer;
    state.num_shadows = 4;
    check_backfill(CODE, 0);
    state.num_shadows = 3;
    check_backfill(0, 0);
    check_backfill(1, 1);

    /* A native hook that an installer returned is put back as it was. */
    IPTR handles[] = { 0, (IPTR)&old_hook, 0 };
    state.handles = handles;
    state.num_handles = 3;
    const ULONG handle = m68k_bptr_out(&state, (BPTR)&old_hook);
    check_backfill(handle, (IPTR)&old_hook);
    check_bitmaps(handle);
    check_screen_bitmaps();
    check_own_lists(handle);
    state.handles[1] = 0;
    check_backfill(handle, 0);
    regs.a[0] = OBJECT;
    regs.a[1] = OBJECT;
    regs.a[2] = CODE;
    CHECK(!CALL(layers_270));
    CHECK(!CALL(layers_222) && !shapes);
    regs.a[2] = 0;
    CHECK(CALL(layers_222) == OBJECT && shapes == 1);
    return failures != 0;
}
