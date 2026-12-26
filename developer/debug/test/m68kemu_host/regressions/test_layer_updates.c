/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.
*/

#include "callback_fixture.h"

struct ClipRect { int unused; };
struct Layer { unsigned revision; UWORD Flags; struct ClipRect *ClipRect; };
struct Region { int unused; };
static struct Layer first = { 0 }, second = { 0 };
static struct Region clip = { 0 };
static unsigned seen, other_seen;
static unsigned logs, swaps;

#define m68k_log(...) (logs++)
#define resolve_rp(ctx, addr) NULL
#define SwapBitsRastPortClipRect(rp, cr) ((void)(rp), (void)(cr), swaps++)

static struct ClipRect damage;
static const struct ClipRect *published;
static BOOL locked;

static void LockLayer(LONG dummy, struct Layer *l) { CHECK(l == &first); locked = TRUE; }
static void UnlockLayer(struct Layer *l) { CHECK(l == &first && locked); locked = FALSE; }

static void layer_clips_out(struct M68KEmuContext *ctx, const struct Layer *l,
                            const struct ClipRect *head)
{
    CHECK(l == &first);
    published = head;
}

static void m68k_layer_refresh(struct M68KEmuContext *ctx, const struct Layer *l)
{
    CHECK(l == &first || l == &second);
    if (l == &first)
        seen = l->revision;
    if (l == &second)
        other_seen = l->revision;
}

static IPTR change(const struct Layer *l)
{
    CHECK(l == &first);
    first.revision++;
    return 17;
}

#define UpfrontLayer(dummy, l) change(l)
#define BehindLayer(dummy, l) change(l)
#define MoveLayer(dummy, l, dx, dy) change(l)
#define SizeLayer(dummy, l, dw, dh) change(l)
#define ScrollLayer(dummy, l, dx, dy) change(l)
#define BeginUpdate(l) change(l)
#define EndUpdate(l, flag) change(l)
#define MoveSizeLayer(l, dx, dy, dw, dh) change(l)
#define ChangeLayerVisibility(l, visible) change(l)

static IPTR MoveLayerInFrontOf(struct Layer *l, const struct Layer *other)
{
    CHECK(other == &second);
    second.revision++;
    return change(l);
}

static struct Region *InstallClipRegion(struct Layer *l, const struct Region *region)
{
    CHECK(locked);
    change(l);
    return &clip;
}

static ULONG shadow_create_by_name(const struct M68KEmuContext *ctx, const char *name,
                                   const void *p)
{
    CHECK(!strcmp(name, "Region") && p == &clip);
    return OBJECT;
}

static APTR ChangeLayerShape(struct Layer *l, const void *shape, const void *callback)
{
    CHECK(!callback);
    change(l);
    return arena + OBJECT;
}

static IPTR ScaleLayer(struct Layer *l, const struct TagItem *tags)
{
    CHECK(tags && tags->ti_Tag == TAG_DONE);
    return change(l);
}

#include "updates.inc"

#define UPDATE(slot, result) do { \
    unsigned before = first.revision; \
    CHECK(CALL(layers_##slot) == (result)); \
    CHECK(first.revision == before + 1 && seen == first.revision); \
} while (0)

int main(void)
{
    IPTR handles[] = { (IPTR)&first, (IPTR)&second };
    state.handles = handles;
    state.num_handles = 2;
    regs.a[1] = M68KEMU_HANDLE_BASE;
    UPDATE(48, 17);
    UPDATE(54, 17);
    UPDATE(60, 17);
    UPDATE(66, 17);
    UPDATE(72, 0);
    regs.a[0] = M68KEMU_HANDLE_BASE;
    regs.a[1] = M68KEMU_HANDLE_BASE + 4;
    first.ClipRect = &damage;
    UPDATE(78, 17);
    CHECK(published == &damage);
    first.Flags = LAYERUPDATING;
    published = NULL;
    regs.a[1] = 0;
    UPDATE(174, OBJECT);
    CHECK(!locked && published == &damage);
    published = &damage;
    UPDATE(84, 0);
    CHECK(!published);

    /* No update is under way after a failed begin or restart. */
    first.Flags = 0;
    published = &damage;
    unsigned ended = first.revision;
    CHECK(!CALL(layers_84) && first.revision == ended && !published);

    /* The program's ClipRect never reaches the native call. */
    regs.a[1] = LIST;
    CHECK(!CALL(layers_126) && !swaps && logs == 1);
    regs.a[1] = M68KEMU_HANDLE_BASE + 4;
    UPDATE(168, 17);
    CHECK(other_seen == 1);
    regs.a[1] = 0;
    published = &damage;
    UPDATE(174, OBJECT);
    CHECK(!locked && !published);
    UPDATE(180, 17);
    unsigned prior = first.revision;
    regs.a[2] = OBJECT;
    seen = 0;
    CHECK(!CALL(layers_222) && first.revision == prior && !seen);
    regs.a[2] = 0;
    UPDATE(222, OBJECT);
    item(LIST, TAG_DONE, 0);
    regs.a[1] = LIST;
    UPDATE(228, 17);
    UPDATE(246, 17);
    return failures != 0;
}
