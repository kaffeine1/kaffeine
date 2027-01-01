/*
    Copyright (C) 2027, The AROS Development Team. All rights reserved.

    An overlaid program, as the packers of the time make one: a small root
    that LoadSeg() loads, HUNK_OVERLAY, and packed data that the root reads
    through the file handle LoadSeg() left in its first hunk. The production
    RunFile() loads files made here; setup_and_execute() is the fixture's and
    does what such a root does, without a CPU. This is not an AROS image test.
*/
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

using UBYTE = uint8_t;
using UWORD = uint16_t;
using ULONG = uint32_t;
using LONG = int32_t;
using IPTR = uintptr_t;
using APTR = void *;
using BPTR = void *;
using BOOL = int;
using STRPTR = char *;
using CONST_STRPTR = const char *;
#define TRUE 1
#define FALSE 0
#define BNULL nullptr
#define MEMF_ANY 0u
#define MEMF_CHIP (1u << 1)
#define MEMF_FAST (1u << 2)
#define MEMF_CLEAR (1u << 16)
#include "constants.inc"

struct Failure { std::string what; };
static unsigned checks;
#define CHECK(c, label) do { ++checks; if (!(c)) throw Failure{label}; } while (0)

static const ULONG ARENA = 0x40000;

struct Library { UWORD lib_OpenCnt; };
struct M68KEmuLibBase { Library lib; };
struct M68KEmuContext
{
    std::vector<UBYTE> arena = std::vector<UBYTE>(ARENA);
    UBYTE *mem = arena.data();
    ULONG mem_size = ARENA;
    ULONG entry_point = 0, seg_start = 0, load_lo = 0, load_hi = 0;
    bool trace_calls = false, trace_end = false, trace_after_msg = false;
    bool low_guard = false, stubs_in_rom = false, eng_refused = false;
    M68KFileHandle *files = nullptr, *files_closed = nullptr;
    ULONG file_token = 0, overlay_token = 0;
    BPTR *handles = nullptr;
    UBYTE handle_lock[1] = {};
    ULONG num_handles = 0;
    BOOL fh_refused_said = FALSE;
    ULONG pc_ring[512] = {}, pc_ring_pos = 0;
    ULONG alive = 1;
    M68KEmuLibBase *emuBase = nullptr;

    /* the fixture's own state */
    ULONG heap = 0x1000;
    std::map<ULONG, ULONG> live;
};
static M68KEmuContext *context;     /* of the run, until it is destroyed */

/* ---- dos ------------------------------------------------------------------- */

struct Native { bool open = false; unsigned closes = 0; size_t at = 0; };
static std::vector<UBYTE> disk;     /* the one file there is */
static Native streams[4];
static unsigned opened;
static int locks;
static LONG ioerr;
static unsigned heap_left;          /* allocations until the heap is full */

static Native &stream(BPTR file)
{
    auto *native = static_cast<Native *>(file);
    CHECK(native && native->open, "dos gets an open file");
    return *native;
}
static BPTR Open(CONST_STRPTR, LONG)
{
    Native *native = &streams[opened++];
    *native = Native{};
    native->open = true;
    return native;
}
static LONG Close(BPTR file)
{
    Native &native = stream(file);
    native.open = false;
    ++native.closes;
    return DOSTRUE;
}
static LONG Seek(BPTR file, LONG position, LONG mode)
{
    Native &native = stream(file);
    LONG old = LONG(native.at);
    native.at = size_t((mode == OFFSET_BEGINNING ? 0 : mode == OFFSET_END ? LONG(disk.size()) : old) + position);
    return old;
}
static LONG Read(BPTR file, APTR buffer, LONG length)
{
    Native &native = stream(file);
    size_t n = std::min(size_t(length), disk.size() - native.at);
    std::memcpy(buffer, disk.data() + native.at, n);
    native.at += n;
    return LONG(n);
}
static BOOL IsInteractive(BPTR) { return FALSE; }
static BPTR Lock(CONST_STRPTR, LONG) { ++locks; return &locks; }
static BPTR ParentDir(BPTR) { ++locks; return &locks; }
static void UnLock(BPTR lock) { if (lock) --locks; }
static LONG IoErr() { return ioerr; }
static void SetIoErr(LONG error) { ioerr = error; }
static LONG GetVar(CONST_STRPTR, STRPTR, LONG, LONG) { return -1; }

/* ---- exec and the rest of the bridge --------------------------------------- */

static void Forbid() {}
static void Permit() {}
static APTR AllocMem(size_t size, ULONG) { return std::calloc(1, size); }
static void FreeMem(APTR memory, size_t) { std::free(memory); }
static M68KFileHandle *AllocVec(size_t size, ULONG) { return static_cast<M68KFileHandle *>(std::calloc(1, size)); }
static void FreeVec(APTR memory) { std::free(memory); }
static void bug(const char *, ...) {}
static void m68k_log(M68KEmuContext *, const char *, ...) {}
static void m68k_engine_invalidate(M68KEmuContext *) {}
static void m68k_low_write_trap(M68KEmuContext *, ULONG, const char *) { throw Failure{"write into the low memory guard"}; }
static BOOL m68k_port_remembered(M68KEmuContext *, ULONG) { return FALSE; }
static void m68k_bptr_drop(M68KEmuContext *, ULONG) {}
static LONG m68k_chipset_select(M68KEmuContext *) { return 0; }
static LONG m68k_engine_select(M68KEmuContext *) { return 0; }

/* A block holds old bytes unless it is asked for cleared */
static ULONG M68KEmu_HeapAlloc(M68KEmuContext *ctx, ULONG size, ULONG reqs)
{
    if (!heap_left || size > ARENA - ctx->heap)
        return 0;
    --heap_left;
    ULONG result = ctx->heap;
    ctx->heap += (size + 7) & ~7u;
    ctx->live[result] = size;
    std::memset(ctx->mem + result, reqs & MEMF_CLEAR ? 0 : 0xCC, size);
    return result;
}
static void M68KEmu_HeapFree(M68KEmuContext *ctx, ULONG addr, ULONG size)
{
    CHECK(ctx->live.count(addr) && ctx->live[addr] == size, "a block is freed once, with its size");
    ctx->live.erase(addr);
}
static M68KEmuContext *M68KEmu_CreateContextWithStack(M68KEmuLibBase *base, ULONG)
{
    context = new M68KEmuContext;
    context->emuBase = base;
    return context;
}
static void M68KEmu_DestroyContext(M68KEmuContext *ctx)
{
    for (auto *list : {ctx->files, ctx->files_closed})
        while (list)
        {
            M68KFileHandle *next = list->next;
            FreeVec(list);
            list = next;
        }
    delete ctx;
    context = nullptr;
}

/* The program: what a case does in place of its first instructions */
static std::function<LONG(M68KEmuContext &, ULONG)> program;
static bool started;
static LONG setup_and_execute(M68KEmuContext *ctx, ULONG entry, CONST_STRPTR, ULONG, ULONG, const char *,
                              BPTR home, M68KEmuLibBase *)
{
    started = true;
    UnLock(home);
    return program(*ctx, entry);
}

struct Registers { ULONG d[8]; };
#define THUNK_D(n) (static_cast<Registers *>(cpu)->d[n])
#define AROS_LHA(type, name, reg) type name
#define AROS_LH4(type, name, a, b, c, d, basetype, base, lvo, lib) static type name(a, b, c, d, basetype base)
#define AROS_LIBFUNC_INIT
#define AROS_LIBFUNC_EXIT
#include "production.inc"

/* ---- the files ------------------------------------------------------------- */

static void longs(std::initializer_list<ULONG> values)
{
    for (ULONG v : values)
        for (int shift = 24; shift >= 0; shift -= 8)
            disk.push_back(UBYTE(v >> shift));
}

static const ULONG BRANCH = 0x60000014, MARK = 0xABCD, CODE = 0x4E714E75;

/* Two hunks; the second has no contents, as those of the packers */
static void root(ULONG mark)
{
    disk.clear();
    longs({HUNK_HEADER, 0, 2, 0, 1, 7, 0});
    longs({HUNK_CODE, 7, BRANCH, mark, 0x11, 0x22, 0x33, 0x44, CODE, HUNK_END});
}

static LONG run_file()
{
    static M68KEmuLibBase base;
    base.lib.lib_OpenCnt = 1;
    return RunFile("prog", 65536, nullptr, 0, &base);
}

static void refused(LONG result)
{
    CHECK(result == -1 && !started, "the program is not started");
    CHECK(ioerr == ERROR_NOT_EXECUTABLE, "IoErr() says that the file is not executable");
    CHECK(streams[0].closes == 1 && opened == 1 && locks == 0 && !context, "the file is closed and nothing is left");
}

static unsigned failed, cases;
static void run(const char *name, const std::function<void()> &body)
{
    ++cases;
    opened = 0;
    for (Native &native : streams)
        native = Native{};
    locks = 0;
    ioerr = 0;
    started = false;
    heap_left = 1000;
    program = [](M68KEmuContext &, ULONG) { return 0; };
    try
    {
        body();
        std::printf("ok   %s\n", name);
    }
    catch (const Failure &failure)
    {
        ++failed;
        std::printf("FAIL %s: %s\n", name, failure.what.c_str());
    }
}

int main()
{
    run("an overlaid file: its first hunk, its tables, and the rest of the file", [] {
        root(MARK);
        longs({HUNK_OVERLAY, 2, 0xA1, 0xA2, HUNK_BREAK});
        size_t rest = disk.size();
        longs({0x50414B31, 0x50414B32});
        program = [=](M68KEmuContext &ctx, ULONG entry) {
            auto at = [&](ULONG address) { return m68k_read32(&ctx, address); };
            CHECK(at(entry) == BRANCH && at(entry + 4) == MARK, "the branch and the mark stay");
            CHECK(at(entry + 20) == 0x44 && at(entry + 24) == CODE, "what follows the header stays");
            ULONG handle = at(entry + 8), table = at(entry + 12), hunks = at(entry + 16) << 2;
            CHECK(at(table) == 0xA1 && at(table + 4) == 0xA2 && at(table + 8) == HUNK_BREAK, "the address of the overlay table");
            CHECK(at(hunks) == (entry - 4) >> 2 && at(hunks + 4) == at(entry - 4) && at(hunks + 4) != 0 && at(hunks + 8) == 0,
                  "the BPTR of the hunk table: the BPTR of each hunk, then zero");
            BPTR file = m68k_fh_in(&ctx, handle, "Read");
            CHECK(file == &streams[0] && streams[0].at == rest, "the file handle, open behind the overlay table");
            CHECK(Read(file, ctx.mem + 0x800, 8) == 8 && at(0x800) == 0x50414B31 && at(0x804) == 0x50414B32,
                  "the program reads on");
            Registers cpu = {{0, handle, ULONG(rest + 4), ULONG(OFFSET_BEGINNING)}};
            CHECK(thunk_dos_Seek(&ctx, &cpu) == rest + 8 && Read(file, ctx.mem + 0x800, 4) == 4 && at(0x800) == 0x50414B32,
                  "and can seek");
            return 17;
        };
        CHECK(run_file() == 17, "the program runs and its result comes back");
        CHECK(opened == 1 && streams[0].closes == 1 && locks == 0 && !context, "the file is closed when the program has ended");
    });

    run("a program that closes the file itself, and opens another", [] {
        root(MARK);
        longs({HUNK_OVERLAY, 0, HUNK_BREAK});
        program = [](M68KEmuContext &ctx, ULONG entry) {
            Registers cpu = {{0, m68k_read32(&ctx, entry + 8)}};
            CHECK(thunk_dos_Close(&ctx, &cpu) && streams[0].closes == 1, "closed by the program");
            CHECK(m68k_fh_project(&ctx, Open("other", MODE_OLDFILE)), "the other takes the record of the first");
            return 0;
        };
        CHECK(run_file() == 0 && streams[0].closes == 1, "the file is closed once");
        CHECK(streams[1].open, "the other is left alone, as every file a program leaves open");
    });

    run("a process of the program that outlives it keeps the file", [] {
        root(MARK);
        longs({HUNK_OVERLAY, 0, HUNK_BREAK});
        program = [](M68KEmuContext &ctx, ULONG) { ++ctx.alive; return 0; };
        CHECK(run_file() == 0 && streams[0].open && context, "still open");
        m68k_context_release(context);
        CHECK(streams[0].closes == 1 && !context, "closed with the last process");
    });

    run("the mark without an overlay table", [] {
        root(MARK);
        program = [](M68KEmuContext &ctx, ULONG entry) {
            CHECK(m68k_read32(&ctx, entry + 12) == 0, "there is no table");
            CHECK(m68k_fh_in(&ctx, m68k_read32(&ctx, entry + 8), "Read") == &streams[0], "the file handle is there");
            return 0;
        };
        CHECK(run_file() == 0 && streams[0].closes == 1, "loaded, and closed at the end");
    });

    run("an ordinary file", [] {
        root(0x4E714E71);
        program = [](M68KEmuContext &ctx, ULONG entry) {
            CHECK(!streams[0].open && !ctx.files, "the file is closed before the program starts");
            CHECK(m68k_read32(&ctx, entry + 8) == 0x11 && m68k_read32(&ctx, entry + 12) == 0x22 &&
                  m68k_read32(&ctx, entry + 16) == 0x33, "its first hunk is as in the file");
            CHECK(ctx.live.size() == 2, "its two hunks are all that was allocated");
            return 5;
        };
        CHECK(run_file() == 5 && streams[0].closes == 1, "it runs");
    });

    run("an overlay table in a file without the mark", [] {
        root(0x4E714E71);
        longs({HUNK_OVERLAY, 0, HUNK_BREAK});
        refused(run_file());
    });

    run("a file cut inside its overlay table", [] {
        root(MARK);
        longs({HUNK_OVERLAY, 1, 0xA1});
        refused(run_file());
    });

    run("an overlay table longer than any file", [] {
        root(MARK);
        longs({HUNK_OVERLAY, 0xFFFFFFFF, HUNK_BREAK});
        refused(run_file());
    });

    for (unsigned room = 2; room < 5; ++room)   /* the tables, the handle, its port */
        run("no memory for what an overlaid program gets", [=] {
            root(MARK);
            longs({HUNK_OVERLAY, 0, HUNK_BREAK});
            heap_left = room;
            refused(run_file());
        });

    std::printf("m68kemu overlaid files: %u cases, %u failed, %u checks\n", cases, failed, checks);
    return failed ? 1 : 0;
}
