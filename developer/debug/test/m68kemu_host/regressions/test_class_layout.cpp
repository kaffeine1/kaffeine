/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    Host fixture for the layout m68kemu gives 68k classes: a class built
    directly on rootclass starts its instance data at offset 0, so a 68k
    root that allocates its objects itself (sizing each object as a fixed
    base plus the 4-aligned instance sizes below the root, object = block + 12)
    keeps every class's data inside its object; classes on any other native
    class keep the 64-byte Gadget mirror body; the mirror is written only
    for objects whose native part is not bare rootclass. Then through the
    production NewObjectA, SetAttrsA and DisposeObject thunks: a native
    object of a rootclass-based 68k class gets a compact stand-in whose 68k
    instance data no mirror write touches (and no native Gadget field is
    read), a native gadget of a 68k gadget class keeps its mirror and its
    68k data, and both are disposed and forgotten as before. An object made
    at the address of one that died unseen gets a new stand-in, except when
    its own 68k class made that stand-in during the construction. A button
    that a 68k class answers with keeps its stand-in and tag data. The
    GA_UserData a program gives is in the gadget's stand-in as it was given,
    and what the program stores there itself stays. The StringInfo of a string
    gadget follows each call that sets attributes, at the same address.
*/
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using ULONG = uint32_t;
using UWORD = uint16_t;
using WORD = int16_t;
using UBYTE = uint8_t;
using IPTR = uintptr_t;
using BOOL = int;
using APTR = void *;
using STRPTR = UBYTE *;
using CONST_STRPTR = const char *;
#include "previous.inc"
#include "string_tags.inc"

#define TRUE 1
#define FALSE 0
#define MEMF_ANY 0UL
#define MEMF_CLEAR (1UL << 16)
#define TAG_DONE 0UL
#define M68KEMU_MAX_BOBJS 8
#define M68KEMU_GOBJ_BLOCK 8
#define M68KEMU_GOBJ_BLOCKS 2
#define M68KEMU_MAX_GOBJS (M68KEMU_GOBJ_BLOCK * M68KEMU_GOBJ_BLOCKS)
#define OM_NEW 0x101UL
#define OM_DISPOSE 0x102UL
#define OM_SET 0x103UL
#define OM_GET 0x104UL
#define OM_UPDATE 0x109UL
#define THUNK_A(n) M68KEmu_GetA(cpu, n)
#define THUNK_D(n) M68KEmu_GetD(cpu, n)

struct TagItem { ULONG ti_Tag; IPTR ti_Data; };
struct IClass { IClass *cl_Super; const char *cl_ID; ULONG m68k; };
typedef struct IClass Class;
struct _Object { void *o_Node[2]; Class *o_Class; };
typedef struct _Object Object;
#define OCLASS(o) ((reinterpret_cast<_Object *>(o) - 1)->o_Class)   /* as AROS: the header is before the object */
struct Gadget { WORD LeftEdge, TopEdge, Width, Height; UWORD Flags; UWORD GadgetID; APTR UserData; APTR SpecialInfo; };
struct StringInfo
{
    STRPTR Buffer, UndoBuffer;
    WORD BufferPos, MaxChars, DispPos, UndoPos, NumChars, DispCount, CLeft, CTop;
    int32_t LongInt;
};
struct StringObject { Gadget g; StringInfo si; UBYTE text[16], undo[16]; };

struct M68KBoopsiObj { ULONG m68k; APTR native; ULONG strbuf, strsize, boxbuf, boxsize; APTR owned[8];
                       ULONG dt_bmh, dt_colors, dt_colorsize, dt_bm[2];
                       ULONG dt_palette[2], dt_palettesize[2]; BOOL dt_object;
                       ULONG dt_planes[2], dt_planesize[2]; UBYTE dt_own[2];
                       ULONG strinfo; UWORD strinfo_chars;
                       APTR str_class, str_info; STRPTR str_buffer, str_undo; };   /* dt_*: RDT1/RDT2, unused by these classes */
struct M68KEmuContext
{
    UBYTE *mem;
    ULONG mem_size;
    BOOL low_guard;
    BOOL trace_calls;
    char program_name[32];
    struct {
        ULONG m68k_addr; void *native_ptr; UWORD type;
        UBYTE saved_addr_only;
    } shadow_map[64];
    UWORD num_shadows;
    M68KBoopsiObj bobjs[M68KEMU_MAX_BOBJS];
    UWORD strinfo_top;
    ULONG m68k_sysbase;
    ULONG gobjs[M68KEMU_GOBJ_BLOCK];   /* used when guest-owned BOOPSI helpers are also present */
    ULONG *gobj_more[M68KEMU_GOBJ_BLOCKS - 1];
    UWORD num_gobjs;
    BOOL gobjs_full_said, gobjs_bad_said, gobjs_tag_said;
    BOOL tags_keep_guest;
    BOOL stubs_in_rom;
};
typedef struct { ULONG MethodID; } *Msg;
struct M68KTaskState
{
    UWORD nstash;
    void *cur_cpu;
    UWORD nest_depth, msgdepth;
    struct { ULONG m68k; APTR native; APTR obj; } msgstack[16];
#include "guest_new_fields.inc"
};
struct M68KClassRec { Class *native; ULONG body; ULONG m68k; };

static std::vector<M68KClassRec> recs;   /* the 68k classes */
static M68KClassRec *class_rec(M68KEmuContext *, Class *cl)
{
    for (auto &r : recs)
        if (r.native == cl)
            return &r;
    return nullptr;
}

static UBYTE arena[0x10000];
static M68KEmuContext ctx = { arena, sizeof(arena), 0, 0, "test", {}, 0, {}, 0, 0, {}, {}, 0, 0, 0, 0, 0, 0 };
static M68KTaskState ts;
static M68KTaskState *m68k_ts(M68KEmuContext *) { return &ts; }
struct Task;
static Task *FindTask(const void *) { return nullptr; }
static M68KTaskState *m68k_ts_find(M68KEmuContext *, Task *) { return &ts; }
typedef const char *ClassID;
static Class *FindClass(ClassID) { return nullptr; }
static ULONG M68KEmu_Call68k(M68KEmuContext *, void *, ULONG, const ULONG *) { return 0; }
static void m68k_low_write_trap(M68KEmuContext *, ULONG, const char *) {}
static char *m68k_to_host(M68KEmuContext *c, ULONG a) { return reinterpret_cast<char *>(c->mem + a); }
static void boopsi_init(M68KEmuContext *) {}
static void m68k_log(M68KEmuContext *, const char *, ...) {}
static void bug(const char *, ...) {}

/* C converts shadow_lookup's void * to any pointer; this does the same for the production code compiled as C++ */
struct AnyPtr
{
    void *p;
    explicit AnyPtr(void *q) : p(q) {}
    AnyPtr(std::nullptr_t) : p(nullptr) {}
    template <class T> operator T *() const { return static_cast<T *>(p); }
    bool operator!() const { return !p; }
};
static AnyPtr shadow_lookup(M68KEmuContext *c, ULONG a)
{
    for (UWORD i = 0; i < c->num_shadows; i++)
        if (c->shadow_map[i].m68k_addr == a)
            return AnyPtr(c->shadow_map[i].native_ptr);
    return AnyPtr(nullptr);
}
static ULONG shadow_register(M68KEmuContext *c, ULONG a, void *p, UWORD type)
{
    c->shadow_map[c->num_shadows].m68k_addr = a;
    c->shadow_map[c->num_shadows].native_ptr = p;
    c->shadow_map[c->num_shadows].type = type;
    c->num_shadows++;
    return a;
}
/* These objects have no datatype-owned copies. */
struct M68KStructLayout { const char *name; ULONG m68k_size; UWORD shadow_type; };
static const M68KStructLayout *shadow_find_layout(const char *) { return nullptr; }
static void shadow_destroy(M68KEmuContext *, const M68KStructLayout *, ULONG) {}

static void shadow_remove(M68KEmuContext *c, ULONG a)
{
    for (UWORD i = 0; i < c->num_shadows; i++)
        if (c->shadow_map[i].m68k_addr == a) { c->shadow_map[i] = c->shadow_map[--c->num_shadows]; return; }
}
static ULONG m68k_class_of(M68KEmuContext *, Class *cl) { return cl ? cl->m68k : 0; }

static ULONG heap_top = 0x8000, last_alloc = 0;
static ULONG M68KEmu_HeapAlloc(M68KEmuContext *, ULONG size, ULONG) { ULONG a = heap_top; last_alloc = size; heap_top += (size + 63) & ~15u; return a; }
static ULONG last_freed = 0;
static int native_dispose, native_setattrs, keep_discards, keep_adopts;
static int disposals_at_free = 0;
static void M68KEmu_HeapFree(M68KEmuContext *, ULONG address, ULONG)
{
    last_freed = address;
    disposals_at_free = native_dispose;
}

static Object *next_native;
static bool own_method_in_new;   /* the constructor calls a method of the object's own 68k class */
static ULONG seen_in_new;
static ULONG m68k_object_of(M68KEmuContext *, Object *);
static inline ULONG m68k_read32(M68KEmuContext *, ULONG);
static inline void m68k_write32(M68KEmuContext *, ULONG, ULONG);
/* What the constructor of a 68k class does, if it makes no object of its own. */
static Object *(*answer)();
/* gadgetclass takes GA_UserData. A 68k class above it can write to the
   object's gadget structure in the same call. */
static bool ignored;
static ULONG class_stores;
/* strgclass copies a text into its buffer, which the program can replace. */
static void string_set(StringObject *s, const TagItem *t)
{
    for (; t && t->ti_Tag != TAG_DONE; t++)
        if (t->ti_Tag == STRINGA_Buffer)
            s->si.Buffer = reinterpret_cast<STRPTR>(t->ti_Data);
        else if (t->ti_Tag == STRINGA_TextVal)
            std::snprintf(reinterpret_cast<char *>(s->si.Buffer), s->si.MaxChars, "%s",
                          reinterpret_cast<const char *>(t->ti_Data));
}
static void gadget_set(Object *o, const TagItem *t)
{
    const TagItem *tags = t;
    Class *cl = o ? OCLASS(o) : nullptr;
    while (cl && !(cl->cl_ID && !std::strcmp(cl->cl_ID, "gadgetclass")))
        cl = cl->cl_Super;
    for (; cl && !ignored && t && t->ti_Tag != TAG_DONE; t++)
        if (t->ti_Tag == GA_UserData)
            reinterpret_cast<Gadget *>(o)->UserData = reinterpret_cast<APTR>(t->ti_Data);
    if (cl && reinterpret_cast<Gadget *>(o)->SpecialInfo)
        string_set(reinterpret_cast<StringObject *>(o), tags);
    if (class_stores)
        m68k_write32(&ctx, m68k_object_of(&ctx, o) + G_USERDATA, class_stores);
}
static Object *NewObjectA(Class *, unsigned char *, const TagItem *t)
{
    gadget_set(next_native, t);
    if (answer)
        return answer();
    if (own_method_in_new)
    {
        seen_in_new = m68k_object_of(&ctx, next_native);
        std::memset(arena + seen_in_new + 64, 0xc3, 8);
    }
    return next_native;
}
/* An object leaves its window before the class sees OM_DISPOSE. */
static decltype(native_dispose) detached;
static bool detached_late;
static void m68k_gadget_detach(M68KEmuContext *, ULONG mo, APTR o)
{
    detached_late |= !mo || !o || detached != native_dispose;
    detached++;
}
static void DisposeObject(Object *) { native_dispose++; detached_late |= detached != native_dispose; }
static IPTR SetAttrsA(Object *o, const TagItem *t) { gadget_set(o, t); return ++native_setattrs; }
struct Window;
struct Requester;
static int gadget_sets;
static IPTR SetGadgetAttrsA(Gadget *g, Window *, Requester *, const TagItem *t) { gadget_sets++; return SetAttrsA(reinterpret_cast<Object *>(g), t); }
/* A plain list, with the program's addresses as native ones. */
static TagItem *tags_in(M68KEmuContext *c, ULONG list, ULONG)
{
    auto *t = static_cast<TagItem *>(std::calloc(8, sizeof(TagItem)));
    if (!t)
        std::abort();
    for (int n = 0; list && n < 7 && m68k_read32(c, list + 8 * n) != TAG_DONE; n++)
    {
        const ULONG v = m68k_read32(c, list + 8 * n + 4);
        t[n].ti_Tag = m68k_read32(c, list + 8 * n);
        t[n].ti_Data = v && v < c->mem_size ? reinterpret_cast<IPTR>(c->mem + v) : v;
    }
    return t;
}
static void native_bitmap_tags(M68KEmuContext *, TagItem *) {}   /* no bitmap attributes in this fixture */
static AnyPtr AllocVec(size_t n, ULONG) { return AnyPtr(std::calloc(1, n)); }
static void FreeVec(void *p) { std::free(p); }
static void keep_discard(M68KEmuContext *, UWORD) { keep_discards++; }
static void keep_adopt(M68KEmuContext *, UWORD, ULONG) { keep_adopts++; }

struct FakeCpu { ULONG d[8], a[8]; };
static ULONG M68KEmu_GetD(void *cpu, int n) { return static_cast<FakeCpu *>(cpu)->d[n]; }
static ULONG M68KEmu_GetA(void *cpu, int n) { return static_cast<FakeCpu *>(cpu)->a[n]; }

#undef NULL
#define NULL nullptr
/* No window.class objects in this fixture. */
struct WindowClose { int unused; };
static IPTR window_close_method(M68KEmuContext *, ULONG, APTR, ULONG, Class *, WindowClose *) { return TRUE; }
static BOOL window_close_finish(M68KEmuContext *, const WindowClose *) { return TRUE; }
#include "functions.inc"

static unsigned checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { \
    std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); std::exit(1); } } while (0)

static Class rootclass = { nullptr, "rootclass", 0 };
static Class gadgetclass = { &rootclass, "gadgetclass", 0 };
static Class icclass = { &rootclass, "icclass", 0 };
static Class imageclass = { &rootclass, "imageclass", 0 };
static Class fakeroot = { nullptr, "notrootclass", 0 };

/* what m68k_MakeClass does for a 68k class of instance size size on super */
static ULONG make_class(Class *cl, Class *super, ULONG size, ULONG *off)
{
    cl->cl_Super = super;
    *off = class_body(&ctx, super);
    recs.push_back({ cl, (*off + size + 3) & ~3u, cl->m68k });
    return recs.back().body;
}

/* Self-allocating 68k root layout: 40 + the 4-aligned cl_InstSize of each class below the root, object = block + 12 */
static ULONG root_alloc_bytes_after_object(std::initializer_list<ULONG> sizes_below_root)
{
    ULONG n = 40;
    for (ULONG s : sizes_below_root)
        n += (s + 3) & ~3u;
    return n - 12;
}

/* a native object of exactly its size (the sanitizer catches any read past it): header, then n bytes */
static Object *native_object(Class *cl, size_t n, const void *init = nullptr)
{
    auto *h = static_cast<_Object *>(std::calloc(1, sizeof(_Object) + n));
    h->o_Class = cl;
    if (init)
        std::memcpy(h + 1, init, n);
    return reinterpret_cast<Object *>(h + 1);
}

static IPTR thunk(IPTR (*f)(M68KEmuContext *, void *), ULONG a0, ULONG a1 = 0, ULONG a2 = 0, ULONG a3 = 0)
{
    FakeCpu c = {};
    c.a[0] = a0;
    c.a[1] = a1;
    c.a[2] = a2;
    c.a[3] = a3;
    return f(&ctx, &c);
}

static bool all(ULONG a, ULONG n, UBYTE v) { for (ULONG i = 0; i < n; i++) if (arena[a + i] != v) return false; return true; }

/* A 68k class that answers OM_NEW with a button: a new one, or the one it
   made before. */
static ULONG inner;
static Object *new_button()
{
    answer = nullptr;
    inner = (ULONG)thunk(m68k_NewObjectA, 0x0f40);
    M68KBoopsiObj *b = bobj_of(&ctx, inner);
    if (b)
        b->owned[0] = std::calloc(1, 16);
    m68k_write32(&ctx, inner, 0x1234);
    return static_cast<Object *>(shadow_lookup(&ctx, inner).p);
}
/* A tag list with GA_UserData, or with an attribute no class here knows. */
static ULONG user_list(ULONG value, bool user = true)
{
    constexpr ULONG list = 0x2480;
    m68k_write32(&ctx, list, GA_UserData);
    m68k_write32(&ctx, list + 4, 0x1111);
    m68k_write32(&ctx, list + 8, user ? GA_UserData : TAG_USER + 1);
    m68k_write32(&ctx, list + 12, value);
    m68k_write32(&ctx, list + 16, TAG_DONE);
    return user ? list : list + 8;
}

static void check_user_data(const Class *cl)
{
    constexpr ULONG address = 0x2600, number = 0xc0de0001, own = 0x77, message = 0x2500;
    Gadget *g = reinterpret_cast<Gadget *>(next_native);
    const ULONG mo = (ULONG)thunk(m68k_NewObjectA, cl->m68k, 0, user_list(address));
    auto field = [&] { return m68k_read32(&ctx, mo + G_USERDATA); };

    CHECK(mo && field() == address && g->UserData == arena + address);
    thunk(m68k_SetAttrsA, mo, user_list(number));
    CHECK(field() == number);
    thunk(m68k_SetGadgetAttrsA, mo, 0, 0, user_list(address));
    CHECK(field() == address && gadget_sets == 1);
    for (ULONG method : { OM_SET, OM_UPDATE })
    {
        const ULONG value = method == OM_SET ? number : address + 8;

        m68k_write32(&ctx, message, method);
        m68k_write32(&ctx, message + 4, user_list(value));
        set_method(&ctx, mo, next_native, message, nullptr, nullptr);
        CHECK(field() == value);
    }

    /* What the program stores there itself stays, */
    m68k_write32(&ctx, mo + G_USERDATA, own);
    thunk(m68k_SetAttrsA, mo, user_list(address, false));
    CHECK(field() == own);
    /* and so does what its class stores in the call, or a value the native
       class did not take. */
    class_stores = own + 1;
    thunk(m68k_SetAttrsA, mo, user_list(address));
    class_stores = 0;
    CHECK(field() == own + 1 && g->UserData == arena + address);
    ignored = true;
    thunk(m68k_SetAttrsA, mo, user_list(number));
    ignored = false;
    CHECK(field() == own + 1);
    thunk(m68k_DisposeObject, mo);
}

/* The program keeps the addresses it read once. The class of the program has
   8 bytes of data behind the body. */
static void check_string(const Class *cl, ULONG data)
{
    constexpr ULONG text = 0x2600, own = 0x2680, message = 0x2500, list = 0x2480;
    auto set = [&](const char *s) {
        std::snprintf(reinterpret_cast<char *>(arena + text), 32, "%s", s);
        m68k_write32(&ctx, list, STRINGA_TextVal);
        m68k_write32(&ctx, list + 4, text);
        m68k_write32(&ctx, list + 8, TAG_DONE);
        return list;
    };
    const ULONG mo = (ULONG)thunk(m68k_NewObjectA, cl->m68k, 0, set("new"));
    const ULONG info = m68k_read32(&ctx, mo + G_SPECIALINFO), buffer = m68k_read32(&ctx, info);
    auto shows = [&](const char *s) {
        return m68k_read32(&ctx, mo + G_SPECIALINFO) == info && m68k_read32(&ctx, info) == buffer &&
               !std::strcmp(reinterpret_cast<char *>(arena + buffer), s);
    };

    CHECK(mo && info == mo + O_BODY + data && shows("new"));
    std::memset(arena + mo + O_BODY, 0xc3, data);
    thunk(m68k_SetAttrsA, mo, set("attrs"));
    CHECK(shows("attrs"));
    thunk(m68k_SetGadgetAttrsA, mo, 0, 0, set("gadget"));
    CHECK(shows("gadget"));
    for (ULONG method : { OM_SET, OM_UPDATE })
    {
        const char *value = method == OM_SET ? "method" : "update";

        m68k_write32(&ctx, message, method);
        m68k_write32(&ctx, message + 4, set(value));
        set_method(&ctx, mo, next_native, message, nullptr, nullptr);
        CHECK(shows(value));
    }

    std::memset(arena + own, 'x', 4);
    m68k_write32(&ctx, list, STRINGA_Buffer);
    m68k_write32(&ctx, list + 4, own);
    thunk(m68k_SetAttrsA, mo, list);
    CHECK(m68k_read32(&ctx, mo + G_SPECIALINFO) == info && m68k_read32(&ctx, info) == own);
    CHECK(!std::strcmp(reinterpret_cast<char *>(arena + buffer), "update") && all(mo + O_BODY, data, 0xc3));
    thunk(m68k_DisposeObject, mo);
}

static Object *same_button() { return static_cast<Object *>(shadow_lookup(&ctx, inner).p); }

int main()
{
    /* the native bodies */
    CHECK(class_body(&ctx, &rootclass) == 0);
    CHECK(class_body(&ctx, &gadgetclass) == O_BODY && class_body(&ctx, &icclass) == O_BODY && class_body(&ctx, &imageclass) == O_BODY);
    CHECK(class_body(&ctx, &fakeroot) == O_BODY);   /* only the real rootclass */
    CHECK(class_body(&ctx, nullptr) == O_BODY);

    /* a three-level 68k class chain on rootclass: root (instSize 0x1c), mid (0x0c), leaf (0x0e) */
    static Class root = { nullptr, nullptr, 0x0e00 }, mid = { nullptr, nullptr, 0x0e40 }, leaf = { nullptr, nullptr, 0x0e80 };
    ULONG off_root, off_mid, off_leaf;
    ULONG body_root = make_class(&root, &rootclass, 0x1c, &off_root);
    ULONG body_mid = make_class(&mid, &root, 0x0c, &off_mid);
    ULONG body_leaf = make_class(&leaf, &mid, 0x0e, &off_leaf);
    CHECK(off_root == 0 && body_root == 28);
    CHECK(off_mid == 28 && body_mid == 40);
    CHECK(off_leaf == 40 && body_leaf == 56);
    ULONG alloc_room = root_alloc_bytes_after_object({ 0x0e, 0x0c });
    CHECK(alloc_room == 56 && body_leaf <= alloc_room); /* every class's data fits inside the allocated object */
    CHECK(off_root + 4 + 4 <= alloc_room);              /* a field at root data + 4 stays inside the object, not the next block */
    CHECK(native_base(&ctx, &leaf) == &rootclass && native_base(&ctx, &gadgetclass) == &gadgetclass);

    /* a 68k class on gadgetclass keeps the mirror body, as before */
    static Class mygad = { nullptr, nullptr, 0x0f00 };
    ULONG off_g;
    CHECK(make_class(&mygad, &gadgetclass, 8, &off_g) == 72 && off_g == O_BODY);

    /* through NewObjectA, SetAttrsA and DisposeObject: a native object of a rootclass-based 68k class (leaf's chain).
       Its native part is 8 bytes, so a Gadget read past it would be caught */
    shadow_register(&ctx, 0x0e80, &leaf, 32);   /* the 68k classes, known as classes */
    shadow_register(&ctx, 0x0f00, &mygad, 32);
    next_native = native_object(&leaf, 8);
    IPTR mo = thunk(m68k_NewObjectA, 0x0e80, 0, 0x2000);
    CHECK(mo && last_alloc == O_HEADER + 56);                          /* the compact stand-in: header and the 68k classes' 56 bytes */
    CHECK(m68k_read32(&ctx, (ULONG)mo - 4) == 0x0e80 && shadow_lookup(&ctx, (ULONG)mo).p == next_native);
    std::memset(arena + mo, 0xa5, 56);                                 /* the 68k classes' instance data, as their dispatchers write it */
    std::memset(arena + mo + 56, 0x5a, 16);                            /* past the stand-in */
    CHECK(thunk(m68k_SetAttrsA, (ULONG)mo, user_list(0x2600)) == 1 && native_setattrs == 1);
    CHECK(all((ULONG)mo, 56, 0xa5) && all((ULONG)mo + 56, 16, 0x5a)); /* no mirror write touched it */
    thunk(m68k_DisposeObject, (ULONG)mo);
    CHECK(native_dispose == 1 && !shadow_lookup(&ctx, (ULONG)mo) && !bobj_of(&ctx, (ULONG)mo));
    CHECK(last_freed == (ULONG)mo - O_HEADER && disposals_at_free == 1);
    last_freed = 0;
    thunk(m68k_DisposeObject, (ULONG)mo);
    CHECK(native_dispose == 1 && last_freed == 0);
    std::free(reinterpret_cast<_Object *>(next_native) - 1);

    /* the same for a native gadget of a 68k gadget class: the mirror is written, the 68k data behind it kept */
    Gadget gd = { 10, 20, 100, 30, 0x0004, 42, nullptr, nullptr };
    next_native = native_object(&mygad, sizeof(Gadget), &gd);
    mo = thunk(m68k_NewObjectA, 0x0f00, 0, 0x2000);
    CHECK(mo && last_alloc == O_HEADER + 72);
    CHECK(m68k_read32(&ctx, (ULONG)mo + 4) == ((10u << 16) | 20u) && m68k_read32(&ctx, (ULONG)mo + 8) == ((100u << 16) | 30u));
    CHECK(arena[mo + 12] == 0 && arena[mo + 13] == 4 && arena[mo + G_GADGETID] == 0 && arena[mo + G_GADGETID + 1] == 42);
    std::memset(arena + mo + 64, 0xc3, 8);                             /* the 68k gadget class's own data */
    reinterpret_cast<Gadget *>(next_native)->LeftEdge = 11;
    CHECK(thunk(m68k_SetAttrsA, (ULONG)mo, 0x2400) == 2);
    CHECK(arena[mo + 4] == 0 && arena[mo + 5] == 11 && all((ULONG)mo + 64, 8, 0xc3));   /* mirror updated, data kept */
    thunk(m68k_DisposeObject, (ULONG)mo);
    CHECK(native_dispose == 2 && !shadow_lookup(&ctx, (ULONG)mo));
    CHECK(last_freed == (ULONG)mo - O_HEADER && disposals_at_free == 2);
    std::free(reinterpret_cast<_Object *>(next_native) - 1);

    /* a native icclass object keeps the mirror as before; a bare rootclass object gets a header-only stand-in and no mirror */
    std::vector<UBYTE> icdata(sizeof(Gadget), 0);
    Object *ic = native_object(&icclass, sizeof(Gadget), icdata.data());
    ULONG mic = m68k_object_of(&ctx, ic);
    CHECK(mic && last_alloc == O_HEADER + O_BODY);
    Object *bare = native_object(&rootclass, 4);
    ULONG mb = m68k_object_of(&ctx, bare);
    CHECK(mb && last_alloc == O_HEADER);
    std::memset(arena + mb, 0x77, 8);
    sync_gadget(&ctx, mb, bare);
    CHECK(all(mb, 8, 0x77));
    /* A borrowed shadow has no BOOPSI heap block to return. */
    Object *borrowed = native_object(&rootclass, 4);
    shadow_register(&ctx, 0x6000, borrowed, 1);
    last_freed = 0;
    thunk(m68k_DisposeObject, 0x6000);
    CHECK(native_dispose == 3 && !shadow_lookup(&ctx, 0x6000) && last_freed == 0);
    std::free(reinterpret_cast<_Object *>(borrowed) - 1);
    std::free(reinterpret_cast<_Object *>(ic) - 1);
    std::free(reinterpret_cast<_Object *>(bare) - 1);
    /* An object that dies without the bridge leaves its stand-in. The next
       object at the same address gets one of its own. */
    static Class button = { &gadgetclass, "buttongclass", 0x0f40 }, prop = { &gadgetclass, "propgclass", 0x0f80 };
    shadow_register(&ctx, 0x0f40, &button, 32);
    shadow_register(&ctx, 0x0f80, &prop, 32);
    next_native = native_object(&button, sizeof(Gadget), &gd);
    ULONG dead = (ULONG)thunk(m68k_NewObjectA, 0x0f40);
    const UWORD known = ctx.num_shadows - 1;
    for (Class *cl : { &prop, &prop, &mygad })
    {
        CHECK(dead && bobj_of(&ctx, dead));
        m68k_write32(&ctx, dead, 0x1234);                              /* its NextGadget */
        OCLASS(next_native) = cl;
        last_freed = 0;
        ULONG born = (ULONG)thunk(m68k_NewObjectA, cl->m68k);
        CHECK(born && born != dead && last_freed == dead - O_HEADER);
        CHECK(!shadow_lookup(&ctx, dead) && !bobj_of(&ctx, dead) && ctx.num_shadows == known + 1);
        CHECK(shadow_lookup(&ctx, born).p == next_native && bobj_of(&ctx, born)->native == next_native);
        CHECK(m68k_read32(&ctx, born - 4) == cl->m68k && !m68k_read32(&ctx, born));
        dead = born;
    }
    thunk(m68k_DisposeObject, dead);
    CHECK(ctx.num_shadows == known);
    CHECK(native_dispose == 4 && detached == 4 && !detached_late);

    /* A method that reaches the 68k class during construction makes the
       stand-in, and the data written there stays. */
    own_method_in_new = true;
    last_freed = 0;
    mo = thunk(m68k_NewObjectA, 0x0f00);
    CHECK(mo == seen_in_new && last_freed == 0 && all((ULONG)mo + 64, 8, 0xc3) && ctx.num_shadows == known + 1);
    own_method_in_new = false;

    /* The 68k destructor of the old object still runs: its memory stays. */
    struct { ULONG MethodID; } dispose = { OM_DISPOSE };
    ts.msgstack[0].native = &dispose;
    ts.msgstack[0].obj = next_native;
    ts.msgdepth = 1;
    OCLASS(next_native) = &button;
    ULONG born = (ULONG)thunk(m68k_NewObjectA, 0x0f40);
    ts.msgdepth = 0;
    CHECK(born && born != (ULONG)mo && last_freed == 0 && !shadow_lookup(&ctx, (ULONG)mo));
    finish_object_dispose(&ctx, (ULONG)mo, next_native);
    CHECK(last_freed == 0 && shadow_lookup(&ctx, born).p == next_native);

    /* The class asked for is a 68k one and answers with a button. The dead
       object still known at its address goes, the button's record stays. */
    for (int shared = 0; shared < 2; shared++)
    {
        last_freed = 0;
        answer = shared ? same_button : new_button;
        mo = thunk(m68k_NewObjectA, 0x0f00);
        answer = nullptr;
        CHECK(mo && mo == inner && last_freed == (shared ? 0 : born - O_HEADER));
        const M68KBoopsiObj *b = bobj_of(&ctx, inner);
        CHECK(b && b->owned[0] && b->native == next_native && ctx.num_shadows == known + 1);
        CHECK(shadow_lookup(&ctx, inner).p == next_native && m68k_read32(&ctx, inner) == 0x1234);
        CHECK(m68k_read32(&ctx, inner - 4) == button.m68k);
    }
    thunk(m68k_DisposeObject, inner);
    CHECK(last_freed == inner - O_HEADER && ctx.num_shadows == known);

    for (Class *cl : { &button, &mygad })
    {
        gadget_sets = 0;
        OCLASS(next_native) = cl;
        check_user_data(cl);
    }
    std::free(reinterpret_cast<_Object *>(next_native) - 1);

    static Class strg = { &gadgetclass, "strgclass", 0x0fc0 }, mystring = { nullptr, nullptr, 0x0ec0 };
    CHECK(make_class(&mystring, &strg, 8, &off_g) == O_BODY + 8 && off_g == O_BODY);
    shadow_register(&ctx, 0x0fc0, &strg, 32);
    shadow_register(&ctx, 0x0ec0, &mystring, 32);
    for (Class *cl : { &strg, &mystring })
    {
        next_native = native_object(cl, sizeof(StringObject));
        auto *s = reinterpret_cast<StringObject *>(next_native);
        s->g.SpecialInfo = &s->si;
        s->si.Buffer = s->text;
        s->si.UndoBuffer = s->undo;
        s->si.MaxChars = sizeof(s->text);
        check_string(cl, cl == &mystring ? 8 : 0);
        std::free(reinterpret_cast<_Object *>(next_native) - 1);
    }
    for (int i = 0; i < M68KEMU_GOBJ_BLOCKS - 1; i++) { FreeVec(ctx.gobj_more[i]); ctx.gobj_more[i] = nullptr; }
    std::printf("m68kemu class layout: %u checks, 0 failed\n", checks);
}
