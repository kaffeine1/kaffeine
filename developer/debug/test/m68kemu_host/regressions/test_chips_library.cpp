/*
    Copyright (C) 2026-2027, The AROS Development Team. All rights reserved.

    The chips of a library (m68kemu_chips.c): how the library is opened and
    refused, what it is lent, how it is told the program's time, what of
    its state the interrupt dispatcher reads, and how it ends.
*/
#include <aros/debug.h>
#include <exec/memory.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "m68kemu_intern.h"
#include "m68kemu_offsets.h"
#include "m68kemu_chips.h"

static const char *chipset_setting, *cpu_setting;
static LONG dos_error;
static std::string program_log;
static unsigned checks, failures;

[[maybe_unused]] static LONG library_get_var(CONST_STRPTR name, STRPTR buffer, LONG size, ULONG flags)
{
    const char *value = nullptr;

    if (flags != 0)
        std::abort();
    if (std::strcmp(reinterpret_cast<const char *>(name), "M68KEMU_CHIPSET") == 0)
        value = chipset_setting;
    else if (std::strcmp(reinterpret_cast<const char *>(name), "M68KEMU_CPU") == 0)
        value = cpu_setting;
    else if (std::strcmp(reinterpret_cast<const char *>(name), "M68KEMU_TRACE_CHIPSET") != 0)
        std::abort();
    dos_error = 123;
    if (!value)
        return -1;
    if (size <= 0)
        std::abort();
    const auto capacity = static_cast<size_t>(size) - 1;
    const auto length = std::min(std::strlen(value), capacity);
    std::memcpy(buffer, value, length);
    buffer[length] = 0;
    return static_cast<LONG>(length);
}

extern "C" void m68k_log(struct M68KEmuContext *, const char *format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    int length = std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length < 0 || static_cast<size_t>(length) >= sizeof(line))
        std::abort();
    program_log.append(line, length);
    program_log.push_back('\n');
}

static void debug_print(const char *, ...) __attribute__((format(printf, 1, 2)));
static void debug_print(const char *, ...) {}

/* chipset.library, as the fixture has it */
static struct Library fake_library;
static bool library_present;
static unsigned library_opens, library_closes;
static std::string library_asked;

static struct Library *fake_open_library(const char *name)
{
    ++library_opens;
    library_asked = name;
    return library_present ? &fake_library : nullptr;
}

static void fake_close_library(struct Library *base)
{
    if (base != &fake_library)
        std::abort();
    ++library_closes;
}

#undef GetVar
#define GetVar library_get_var
#undef bug
#define bug debug_print
#undef OpenLibrary
#define OpenLibrary(name, version) fake_open_library(reinterpret_cast<const char *>(name))
#undef CloseLibrary
#define CloseLibrary(base) fake_close_library(base)
#define IoErr() (dos_error)
#define SetIoErr(error) (dos_error = (error))
#define M68KEMU_HOST_WITH_MOIRA
#define M68KEMU_HOST_CUSTOM_LOG
#include "m68kemu_host_stubs.inc"

static void check(const char *label, bool passed)
{
    ++checks;
    if (!passed)
    {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", label);
    }
}

static void expect_log(const char *label, const char *expected)
{
    if (program_log != expected)
        std::fprintf(stderr, "Expected:\n%sActual:\n%s\n", expected, program_log.c_str());
    check(label, program_log == expected);
    program_log.clear();
}

/* The chips of the fixture: they record each call and answer what a check set. */
struct Call
{
    char op;                    /* 'a'dvance, 'r'ead, 'w'rite */
    UQUAD time;
    ULONG addr, size, value;
    UBYTE watched;              /* what the watched byte of memory held during the call */
};

struct FakeChips
{
    std::vector<Call> calls;
    M68KChipsHost host = {};
    std::string name;
    unsigned opens = 0, closes = 0;
    LONG open_status = M68KCHIPS_OK;
    LONG status = M68KCHIPS_OK;
    M68KChipsOpened answer = {};
    M68KChipsState next = {};   /* the state after each call, at the time the call asked for */
    long long astray = 0;       /* or this far from it */
    ULONG read_value = 0;
    UWORD dmacon = 0;
    UQUAD busy_until = 0;       /* DMACONR reports BBUSY before this clock */
    const UBYTE *watch = nullptr;
    /* Chips with requests of their own: `request` comes up at each of these
       times, stays until a write to INTREQ clears it, and their deadline is
       the next multiple of `period`. */
    std::vector<UQUAD> requests;
    UWORD request = 0;
    UQUAD period = 0;
};

static FakeChips fake;
static int fake_handle;

static void fake_answer(char op, UQUAD time, ULONG addr, ULONG size, ULONG value, M68KChipsState *state)
{
    fake.calls.push_back({op, time, addr, size, value, static_cast<UBYTE>(fake.watch ? *fake.watch : 0)});
    while (!fake.requests.empty() && time >= fake.requests.front())
    {
        fake.next.intreq |= fake.request;
        fake.requests.erase(fake.requests.begin());
    }
    *state = fake.next;
    state->time = time + fake.astray;
    if (fake.period)
        state->deadline = (time / fake.period + 1) * fake.period;
}

static LONG fake_open(const M68KChipsHost *host, CONST_STRPTR name, M68KChipsOpened *opened,
                      M68KChipsState *state)
{
    ++fake.opens;
    fake.host = *host;
    fake.name = reinterpret_cast<const char *>(name);
    if (fake.open_status != M68KCHIPS_OK)
        return fake.open_status;
    *opened = fake.answer;
    *state = fake.next;
    return M68KCHIPS_OK;
}

static void fake_close(APTR chips)
{
    if (chips != &fake_handle)
        std::abort();
    ++fake.closes;
}

static LONG fake_advance(APTR chips, UQUAD time, M68KChipsState *state)
{
    if (chips != &fake_handle)
        std::abort();
    if (fake.status == M68KCHIPS_OK)
        fake_answer('a', time, 0, 0, 0, state);
    return fake.status;
}

static LONG fake_read(APTR chips, UQUAD time, ULONG addr, ULONG size, ULONG *value, M68KChipsState *state)
{
    if (chips != &fake_handle)
        std::abort();
    if (fake.status != M68KCHIPS_OK)
        return fake.status;
    fake_answer('r', time, addr, size, 0, state);
    if (addr == 0xDFF002 && size == 2)
        *value = fake.dmacon | (time < fake.busy_until ? 0x4000 : 0);
    else
        *value = fake.read_value;
    return M68KCHIPS_OK;
}

static LONG fake_write(APTR chips, UQUAD time, ULONG addr, ULONG size, ULONG value, M68KChipsState *state)
{
    if (chips != &fake_handle)
        std::abort();
    if (fake.status == M68KCHIPS_OK)
    {
        if (addr == 0xDFF096 && size == 2)
        {
            if (value & 0x8000)
                fake.dmacon |= value & 0x07FF;
            else
                fake.dmacon &= ~value;
        }
        if (fake.request && addr == 0xDFF09C && size == 2 && !(value & 0x8000))
            fake.next.intreq &= ~value;
        fake_answer('w', time, addr, size, value, state);
    }
    return fake.status;
}

static M68KChipsOps fake_ops;
static const M68KChipsOps *fake_table;

extern "C" const struct M68KChipsOps *m68k_chips_table(struct Library *base)
{
    if (base != &fake_library)
        std::abort();
    return fake_table;
}

/* The host's clock, which a check sets: microseconds, unless it has none. */
static UQUAD host_now;
static ULONG host_hz;

extern "C" UQUAD m68k_chips_host_clock(struct M68KEmuContext *, ULONG *hz)
{
    *hz = host_hz;
    return host_now;
}

/* What the chips' DMA reports reaches the engine. */
static ULONG invalidated_addr, invalidated_size;
static unsigned invalidations;

extern "C" void m68k_engine_invalidate_range(struct M68KEmuContext *, ULONG addr, ULONG size)
{
    ++invalidations;
    invalidated_addr = addr;
    invalidated_size = size;
}

/* The program's GfxBase, once it has opened graphics.library. */
static ULONG gfx_base;

extern "C" ULONG M68KEmu_FindLibBase(struct M68KEmuContext *, const char *name)
{
    return strcmp(name, "graphics.library") == 0 ? gfx_base : 0;
}

/* The base is made when it is asked for, and told to the bus, as setup_base() does. */
static ULONG gfx_base_made;

extern "C" ULONG M68KEmu_OpenLibrary(struct M68KEmuContext *ctx, const char *name)
{
    if (strcmp(name, "graphics.library") != 0)
        return 0;
    if (!gfx_base && gfx_base_made)
    {
        gfx_base = gfx_base_made;
        m68k_chipset_bus(ctx)->gfxbase(ctx, gfx_base);
    }
    return gfx_base;
}

/* The program's Chip memory, as far as a check needs it: the next free
   place of the region, or none at all. */
static bool heap_empty;
static ULONG heap_asked, heap_requirements;

extern "C" ULONG M68KEmu_HeapAlloc(struct M68KEmuContext *ctx, ULONG size, ULONG requirements)
{
    ULONG at = ctx->rgn[RGN_CHIP].free;

    heap_asked = size;
    heap_requirements = requirements;
    if (heap_empty || at + size > ctx->rgn[RGN_CHIP].end)
        return 0;
    ctx->rgn[RGN_CHIP].free = at + ((size + 7) & ~7u);
    return at;
}

static ULONG heap_freed;
static unsigned heap_frees;

extern "C" BOOL M68KEmu_HeapFreeExact(struct M68KEmuContext *, ULONG addr, ULONG)
{
    heap_freed = addr;
    ++heap_frees;
    return TRUE;
}

/* The native structure of a screen's ViewPort, and a ColorMap of words as a
   program makes one by hand */
static ULONG native_port;

extern "C" void *shadow_lookup(struct M68KEmuContext *ctx, ULONG addr)
{
    return native_port && addr == native_port ? ctx : nullptr;
}

extern "C" LONG m68k_colormap_get(struct M68KEmuContext *ctx, ULONG cm, ULONG n)
{
    if (!cm || n >= m68k_read16(ctx, cm + 2))
        return -1;
    return m68k_read16(ctx, m68k_read32(ctx, cm + 4) + n * 2);
}

/* No check here writes where a thunk may not. */
extern "C" void m68k_low_write_trap(struct M68KEmuContext *, ULONG, const char *) { std::abort(); }

using u8 = UBYTE;
using u16 = UWORD;
using u32 = ULONG;
using i64 = long long;

struct MemoryCallbacks
{
    virtual u8 read8(u32) const = 0;
    virtual u16 read16(u32) const = 0;
    virtual void write8(u32, u8) const = 0;
    virtual void write16(u32, u16) const = 0;
};

/* The interpreter's core: an instruction is what a check makes of it, and
   its last cycles pass after everything it did. */
struct Moira
{
    i64 clock = 0;
    i64 tail = 0;
    std::function<void()> instruction;

    i64 getClock() const { return clock; }
    void execute()
    {
        if (instruction)
            instruction();
        clock += tail;
    }
};

struct AROSMoira : Moira, MemoryCallbacks
{
    M68KEmuContext *ctx;
    u32 pc0 = 0;
    bool nested = false, nested_done = false, nested_returned = false;
    M68KTaskState task_state = {};
    M68KTaskState *ts = &task_state;
    mutable const char *input_failure = nullptr;
    mutable i64 chips_clock = 0;

    explicit AROSMoira(M68KEmuContext *context) : ctx(context) {}
    void failInput(const char *reason) const { if (!input_failure) input_failure = reason; }
    u32 getPC0() const { return pc0; }

#include "chips_methods.inc"
};

/* The engine's library, which no program of this fixture may reach. */
static unsigned engine_opens;
static const char *eng_open(struct M68KEmuContext *)
{
    ++engine_opens;
    return nullptr;
}

extern "C" {
#include "chips_view.inc"
#include "chips_library.inc"
#include "chips_launch.inc"
#include "chips_engine.inc"
}

#define RAM_SIZE  0x100200u
#define CHIP_END  0x200000u

/* A program's context as M68KEmu_CreateContext leaves its memory. */
struct Program
{
    std::unique_ptr<M68KEmuContext> ctx = std::make_unique<M68KEmuContext>();
    std::vector<UBYTE> ram = std::vector<UBYTE>(RAM_SIZE);

    Program()
    {
        ctx->mem = ram.data();
        ctx->mem_size = RAM_SIZE;
        ctx->heap_start = M68KEMU_HEAP_BASE;
        ctx->rgn[RGN_CHIP].start = ctx->rgn[RGN_CHIP].free = M68KEMU_HEAP_BASE;
        ctx->rgn[RGN_CHIP].end = CHIP_END;
        ctx->rgn[RGN_CHIP].avail = CHIP_END - M68KEMU_HEAP_BASE;
        m68k_write32(ctx.get(), M68KEMU_HEAP_BASE + FB_SIZE, CHIP_END - M68KEMU_HEAP_BASE);
        ctx->running = TRUE;
    }
    M68KEmuContext *operator->() { return ctx.get(); }
    M68KEmuContext *get() { return ctx.get(); }
};

static void fixture_reset()
{
    fake = {};
    fake.answer = {&fake_handle, 0x100000, 3546895};
    fake.next.deadline = 1000;
    fake.next.intena = 0x4000;
    fake_ops = {sizeof(fake_ops), M68KCHIPS_INTERFACE, fake_open, fake_close, fake_advance, fake_read, fake_write};
    fake_table = &fake_ops;
    library_present = true;
    library_opens = library_closes = 0;
    library_asked.clear();
    chipset_setting = "rigel";
    cpu_setting = nullptr;
    invalidations = 0;
    gfx_base = 0;
    engine_opens = 0;
    heap_empty = false;
    heap_asked = heap_requirements = 0;
    program_log.clear();
    host_now = 5000;
    host_hz = 1000000;
}

/* A request that cannot be met: the program is not run, and nothing is left open. */
static void test_refused(const char *label, const std::function<void(Program &)> &arrange,
                         const char *line, unsigned closes_expected)
{
    Program program;

    fixture_reset();
    arrange(program);
    dos_error = 42;
    check(label, m68k_chipset_select(program.get()) == -1);
    check("a refused program keeps its own chips and all its memory",
          !program->chips && !program->chipset_bus && !program->chipset_ram && !program->chipset_behind &&
          program->rgn[RGN_CHIP].end == CHIP_END &&
          m68k_read32(program.get(), M68KEMU_HEAP_BASE + FB_SIZE) == CHIP_END - M68KEMU_HEAP_BASE);
    check("the library is closed again when it was opened",
          library_closes == (library_present ? 1u : 0u) && library_opens == 1);
    check("chips that were opened are closed, others are not", fake.closes == closes_expected);
    expect_log("the line says why", line);
}

static void test_refusals()
{
    test_refused("no library", [](Program &) { library_present = false; },
        "M68KEMU_CHIPSET is \"rigel\" and chipset.library is not there; the program is not run\n", 0);
    check("the library asked for is chipset.library", library_asked == "chipset.library");
    test_refused("a library without the interface", [](Program &) { fake_table = nullptr; },
        "M68KEMU_CHIPSET is \"rigel\" and chipset.library has no chips for interface 1; the program is not run\n", 0);
    test_refused("a table of another interface", [](Program &) { fake_ops.interface ^= 1; },
        "M68KEMU_CHIPSET is \"rigel\" and the library's table is not one of interface 1; the program is not run\n", 0);
    test_refused("a shorter table", [](Program &) { fake_ops.size_of -= 1; },
        "M68KEMU_CHIPSET is \"rigel\" and the library's table is not one of interface 1; the program is not run\n", 0);
    test_refused("a table without open", [](Program &) { fake_ops.open = nullptr; },
        "M68KEMU_CHIPSET is \"rigel\" and the library's table is not one of interface 1; the program is not run\n", 0);
    test_refused("a table without close", [](Program &) { fake_ops.close = nullptr; },
        "M68KEMU_CHIPSET is \"rigel\" and the library's table is not one of interface 1; the program is not run\n", 0);
    test_refused("a table without advance", [](Program &) { fake_ops.advance = nullptr; },
        "M68KEMU_CHIPSET is \"rigel\" and the library's table is not one of interface 1; the program is not run\n", 0);
    test_refused("a table without read", [](Program &) { fake_ops.read = nullptr; },
        "M68KEMU_CHIPSET is \"rigel\" and the library's table is not one of interface 1; the program is not run\n", 0);
    test_refused("a table without write", [](Program &) { fake_ops.write = nullptr; },
        "M68KEMU_CHIPSET is \"rigel\" and the library's table is not one of interface 1; the program is not run\n", 0);
    test_refused("memory already allocated from", [](Program &program) { program->rgn[RGN_CHIP].free += 64; },
        "M68KEMU_CHIPSET is \"rigel\" and the program's memory is already in use; the program is not run\n", 0);
    check("chips are not opened over memory in use", fake.opens == 0);
    test_refused("memory partly given away", [](Program &program) { program->rgn[RGN_CHIP].avail -= 64; },
        "M68KEMU_CHIPSET is \"rigel\" and the program's memory is already in use; the program is not run\n", 0);
    test_refused("a name the library does not have", [](Program &) { fake.open_status = M68KCHIPS_ERR_NAME; },
        "M68KEMU_CHIPSET is \"rigel\" and the library has no chips of that name; the program is not run\n", 0);
    test_refused("chips without memory", [](Program &) { fake.open_status = M68KCHIPS_ERR_NOMEM; },
        "M68KEMU_CHIPSET is \"rigel\" and the chips have no memory; the program is not run\n", 0);
    test_refused("chips that cannot use the memory", [](Program &) { fake.open_status = M68KCHIPS_ERR_RAM; },
        "M68KEMU_CHIPSET is \"rigel\" and the chips cannot use the program's memory; the program is not run\n", 0);
    test_refused("an unknown failure", [](Program &) { fake.open_status = 99; },
        "M68KEMU_CHIPSET is \"rigel\" and the chips failed; the program is not run\n", 0);
    test_refused("no chips in the answer", [](Program &) { fake.answer.chips = nullptr; },
        "M68KEMU_CHIPSET is \"rigel\" and the chips' answer is not one of interface 1; the program is not run\n", 0);
    test_refused("no clock in the answer", [](Program &) { fake.answer.clock_hz = 0; },
        "M68KEMU_CHIPSET is \"rigel\" and the chips' answer is not one of interface 1; the program is not run\n", 1);
    test_refused("a first time other than zero", [](Program &) { fake.next.time = 1; },
        "M68KEMU_CHIPSET is \"rigel\" and the chips' answer is not one of interface 1; the program is not run\n", 1);
    test_refused("less Chip RAM than a program can have", [](Program &) { fake.answer.ram_size = 0x7FFFF; },
        "M68KEMU_CHIPSET is \"rigel\" and the chips' answer is not one of interface 1; the program is not run\n", 1);
    test_refused("more Chip RAM than was offered", [](Program &) { fake.answer.ram_size = CHIP_END + 1; },
        "M68KEMU_CHIPSET is \"rigel\" and the chips' answer is not one of interface 1; the program is not run\n", 1);
}

static bool call_is(size_t at, char op, UQUAD time, ULONG addr = 0, ULONG size = 0, ULONG value = 0)
{
    if (at >= fake.calls.size())
        return false;
    const Call &c = fake.calls[at];
    return c.op == op && c.time == time && c.addr == addr && c.size == size && c.value == value;
}

static void test_opened(ULONG ram_size)
{
    Program program;

    fixture_reset();
    fake.answer.ram_size = ram_size;
    fake.next.intena = 0x4008;
    fake.next.intreq = 0x0020;
    dos_error = 42;
    check("a library that has the chips is accepted", m68k_chipset_select(program.get()) == 0);
    check("an accepted request preserves IoErr", dos_error == 42);
    expect_log("an accepted request is silent", "");
    check("the library is opened once and kept", library_opens == 1 && library_closes == 0 &&
          library_asked == "chipset.library");
    check("the chips are asked for by the name in the variable", fake.opens == 1 && fake.name == "rigel");
    check("they are lent the program's memory from address 0, up to where Chip RAM may end",
          fake.host.size_of == sizeof(M68KChipsHost) && fake.host.host == program.get() &&
          fake.host.ram == program->mem && fake.host.ram_size == CHIP_END && fake.host.ram_written);
    const M68KHeapRegion &ram = program->rgn[RGN_CHIP];
    check("Chip RAM ends where the chips said", ram.end == ram_size && program->chipset_ram == ram_size &&
          ram.start == M68KEMU_HEAP_BASE && ram.free == M68KEMU_HEAP_BASE);
    check("and its free list is that long", ram.avail == ram_size - M68KEMU_HEAP_BASE &&
          m68k_read32(program.get(), M68KEMU_HEAP_BASE + FB_SIZE) == ram_size - M68KEMU_HEAP_BASE);
    const M68KChipsetBus *bus = m68k_chipset_bus(program.get());
    check("the program's set is the library's", program->chips && program->chipset_bus == bus &&
          bus != &m68k_chipset_internal && bus->start && bus->read8 && bus->write8 && bus->read16 &&
          bus->write16 && bus->clock && bus->close && bus->ack && bus->enable && bus->cycles && !bus->parked);
    check("the dispatcher has the chips' first INTENA and INTREQ",
          program->chipset.intena == 0x4008 && program->chipset.intreq == 0x0020);
    check("nothing was asked of the chips yet", fake.calls.empty() && !program->chipset_behind);

    fake.host.ram_written(fake.host.host, 0x1234, 0x40);
    check("memory the chips wrote is reported to the engine",
          invalidations == 1 && invalidated_addr == 0x1234 && invalidated_size == 0x40);

    m68k_chipset_close(program.get());
    check("the end closes the chips and then the library", fake.closes == 1 && library_closes == 1 &&
          !program->chips && !program->chipset_bus);
    m68k_chipset_close(program.get());
    check("a second end closes nothing", fake.closes == 1 && library_closes == 1);
}

/* The display registers nobody reads back, as a PAL Workbench leaves them. */
static bool display_started()
{
    static const UWORD wanted[][2] = {
        { 0x08E, 0x2C81 }, { 0x090, 0x2CC1 }, { 0x092, 0x003C }, { 0x094, 0x00D4 },
        { 0x100, 0x0200 }, { 0x102, 0x0000 }, { 0x104, 0x0024 }, { 0x108, 0x0000 }, { 0x10A, 0x0000 },
    };

    if (!call_is(0, 'r', 0, 0xDFF002, 2))
        return false;
    for (size_t i = 0; i < 9; i++)
        if (!call_is(i + 1, 'w', 0, 0xDFF000 + wanted[i][0], 2, wanted[i][1]))
            return false;
    return true;
}

static void test_start()
{
    Program program;

    fixture_reset();
    fake.answer.ram_size = 0x80000;
    m68k_chipset_select(program.get());
    program->m68k_sysbase = 0x20000;
    m68k_chipset_bus(program.get())->start(program.get());
    check("start ends the Chip RAM of the program's ExecBase where the chips' does",
          m68k_read32(program.get(), 0x20000 + 62) == 0x80000 && m68k_read32(program.get(), 0x20000 + 58) == 0 &&
          m68k_read32(program.get(), 0x20000 + 66) == 0);
    check("and sets the registers of a machine the system has set up",
          fake.calls.size() == 19 && display_started() &&
          call_is(10, 'w', 0, 0xDFF080, 2, fake.calls[10].value) && call_is(11, 'w', 0, 0xDFF082, 2, fake.calls[11].value) &&
          call_is(12, 'w', 0, 0xDFF084, 2, fake.calls[12].value) && call_is(13, 'w', 0, 0xDFF086, 2, fake.calls[13].value) &&
          call_is(14, 'w', 0, 0xDFF096, 2, 0x83F0) && call_is(15, 'w', 0, 0xDFF09A, 2, 0xE02C) &&
          call_is(16, 'w', 0, 0xBFE201, 1, 0x03) && call_is(17, 'w', 0, 0xBFE001, 1, 0x00));
    check("and the frames are long ones", fake.calls.size() == 19 && call_is(18, 'w', 0, 0xDFF02A, 2, 0x8000));
    {
        ULONG list = fake.calls.size() == 19 ? (fake.calls[10].value << 16) | fake.calls[11].value : 0;
        ULONG second = fake.calls.size() == 19 ? (fake.calls[12].value << 16) | fake.calls[13].value : 0;
        ULONG sprite = list - 8;
        bool moves = list != 0;

        for (ULONG i = 0; moves && i < 8; i++)
            moves = m68k_read16(program.get(), list + i * 8) == 0x120 + i * 4 &&
                    m68k_read16(program.get(), list + i * 8 + 2) == (sprite >> 16) &&
                    m68k_read16(program.get(), list + i * 8 + 4) == 0x122 + i * 4 &&
                    m68k_read16(program.get(), list + i * 8 + 6) == (sprite & 0xFFFF);
        check("the copper starts on a list in the chips' Chip RAM", list >= 8 && list + 76 <= 0x80000 && !(list & 1));
        check("the idle sprite and both lists ask for the high end of Chip RAM",
              heap_asked == 84 && heap_requirements == (MEMF_CHIP | MEMF_REVERSE));
        check("which sets the eight sprite pointers to an empty sprite",
              moves && m68k_read32(program.get(), sprite) == 0 && m68k_read32(program.get(), sprite + 4) == 0);
        check("and jumps to the second list, as the system's does",
              list && m68k_read32(program.get(), list + 64) == 0x008A0000 &&
              m68k_read32(program.get(), list + 68) == 0xFFFFFFFE);
        check("the second list, where a program may put only its own, waits for ever",
              second == list + 72 && m68k_read32(program.get(), second) == 0xFFFFFFFE);
    }
    check("m68kemu's own registers are not started", program->chipset.dmacon == 0);
    m68k_chipset_close(program.get());
}

/* Without memory for the list the copper has nothing of the system's to
   run, and the display's DMA stays off with it. */
static void test_start_without_list()
{
    Program program;

    fixture_reset();
    fake.answer.ram_size = 0x80000;
    m68k_chipset_select(program.get());
    program->m68k_sysbase = 0x20000;
    heap_empty = true;
    m68k_chipset_bus(program.get())->start(program.get());
    check("without memory for the lists the copper and the display stay off",
          fake.calls.size() == 15 && display_started() &&
          call_is(10, 'w', 0, 0xDFF096, 2, 0x8240) && call_is(11, 'w', 0, 0xDFF09A, 2, 0xE02C) &&
          call_is(12, 'w', 0, 0xBFE201, 1, 0x03) && call_is(13, 'w', 0, 0xBFE001, 1, 0x00) &&
          call_is(14, 'w', 0, 0xDFF02A, 2, 0x8000));
    m68k_chipset_close(program.get());
}

/* A program with a library's chips owns all of low memory: m68kemu's own 68k
   code is in the ROM area for it, chosen before any of it is written. The
   creation of the context has left the address of the fault stub in the
   program's ExecBase and Process, and those two follow. */
static void test_stubs()
{
    const ULONG exec_trap = 0x20000 + M68K_EXECBASE_TASKTRAPCODE, task_trap = 0x21000 + M68K_TC_TRAPCODE;
    const ULONG low_stub = M68KEMU_LOW_STUBS + 0x88, rom_stub = M68KEMU_ROM_STUBS + 0x88;
    auto arrange = [&](Program &program, ULONG proc, ULONG exec_value) {
        fixture_reset();
        program->m68k_sysbase = 0x20000;
        program->m68k_proc = proc;
        m68k_write32(program.get(), exec_trap, exec_value);
        m68k_write32(program.get(), task_trap, low_stub);
        m68k_write32(program.get(), M68K_TC_TRAPCODE, low_stub);
        m68k_write32(program.get(), exec_trap + 4, low_stub);
        m68k_write32(program.get(), task_trap + 4, low_stub);
    };
    {
        Program program;
        struct M68KEmuContext *ctx = program.get();

        arrange(program, 0x21000, low_stub);
        check("a new program has m68kemu's code in low memory",
              !program->stubs_in_rom && M68KEMU_STUBS == 0x100 && M68KEMU_FAULT_STUB == low_stub);
        check("a library's chips are accepted", m68k_chipset_select(ctx) == 0);
        check("and m68kemu's code is in the ROM area from then on",
              program->stubs_in_rom == TRUE && M68KEMU_STUBS == 0xF81000 && M68KEMU_FAULT_STUB == rom_stub);
        check("the default trap code of the program's ExecBase and Process follows it",
              m68k_read32(ctx, exec_trap) == rom_stub && m68k_read32(ctx, task_trap) == rom_stub);
        check("and nothing beside those two",
              m68k_read32(ctx, exec_trap + 4) == low_stub && m68k_read32(ctx, task_trap + 4) == low_stub &&
              m68k_read32(ctx, M68K_TC_TRAPCODE) == low_stub);
        m68k_chipset_close(ctx);
    }
    {
        Program program;
        struct M68KEmuContext *ctx = program.get();

        arrange(program, 0, 0x30000);
        m68k_chipset_select(ctx);
        check("a trap code that is not the stub stays, and so does memory when there is no Process",
              program->stubs_in_rom == TRUE && m68k_read32(ctx, exec_trap) == 0x30000 &&
              m68k_read32(ctx, task_trap) == low_stub && m68k_read32(ctx, M68K_TC_TRAPCODE) == low_stub);
        m68k_chipset_close(ctx);
    }
    {
        Program program;
        struct M68KEmuContext *ctx = program.get();

        arrange(program, 0x21000, low_stub);
        library_present = false;
        check("a library that is not there is refused", m68k_chipset_select(ctx) == -1);
        check("and the code of a refused program stays in low memory",
              !program->stubs_in_rom && m68k_read32(ctx, exec_trap) == low_stub &&
              m68k_read32(ctx, task_trap) == low_stub);
    }
    {
        Program program;
        struct M68KEmuContext *ctx = program.get();

        arrange(program, 0x21000, low_stub);
        fake.answer.ram_size = 0x1000;
        check("chips that take too little Chip RAM are refused", m68k_chipset_select(ctx) == -1);
        check("and the code stays in low memory then too",
              !program->stubs_in_rom && m68k_read32(ctx, exec_trap) == low_stub &&
              m68k_read32(ctx, task_trap) == low_stub);
    }
    {
        Program program;
        struct M68KEmuContext *ctx = program.get();

        arrange(program, 0x21000, low_stub);
        chipset_setting = "internal";
        check("m68kemu's own chips are accepted", m68k_chipset_select(ctx) == 0);
        check("and leave the code in low memory",
              !program->stubs_in_rom && m68k_read32(ctx, exec_trap) == low_stub &&
              m68k_read32(ctx, task_trap) == low_stub);
        m68k_chipset_close(ctx);
    }
}

static void test_time()
{
    Program program;
    AROSMoira cpu(program.get());

    fixture_reset();
    fake.next.deadline = 10;
    m68k_chipset_select(program.get());

    cpu.clock = 1000;
    cpu.tail = 7;
    cpu.execute();
    check("three and a half clocks of cycles do not reach the deadline: the chips are left behind",
          fake.calls.empty() && program->chipset_behind);
    cpu.tail = 1;
    cpu.execute();
    check("the half clock is kept: one more cycle makes four", fake.calls.empty() && program->chipset_behind);
    cpu.tail = 11;
    cpu.execute();
    check("still short of the deadline at nine and a half", fake.calls.empty());
    fake.next.deadline = 30;
    fake.next.intena = 0x4020;
    fake.next.intreq = 0x0020;
    cpu.tail = 1;
    cpu.execute();
    check("at the deadline the chips are brought to the program's time",
          fake.calls.size() == 1 && call_is(0, 'a', 10) && !program->chipset_behind);
    check("and their INTENA and INTREQ reach the dispatcher",
          program->chipset.intena == 0x4020 && program->chipset.intreq == 0x0020);
    check("which finds the request", m68k_chipset_poll_irq(program.get(), FALSE, 0) == 3);

    /* a clock that the core did not advance asks for nothing */
    fake.calls.clear();
    cpu.tail = 0;
    cpu.execute();
    check("an instruction without cycles tells the chips nothing", fake.calls.empty());

    /* chips that cannot tell their deadline follow every instruction */
    fake.next.follow = 1;
    cpu.tail = 2;
    cpu.execute();
    check("the next instruction is before the deadline", fake.calls.empty() && program->chipset_behind);
    m68k_chipset_poll_irq(program.get(), TRUE, 0);
    check("a poll with the clock brings them to the program's time", fake.calls.size() == 1 && call_is(0, 'a', 11));
    cpu.tail = 2;
    cpu.execute();
    check("chips that say follow are advanced after every instruction",
          fake.calls.size() == 2 && call_is(1, 'a', 12) && !program->chipset_behind);
    m68k_chipset_poll_irq(program.get(), TRUE, 0);
    check("chips at the program's time are not asked again", fake.calls.size() == 2);
    m68k_chipset_close(program.get());
}

static void test_registers()
{
    Program program;
    AROSMoira cpu(program.get());
    u16 word = 0;
    u8 byte = 0;

    fixture_reset();
    m68k_chipset_select(program.get());

    /* a register read in the middle of an instruction: six cycles in, two more after it */
    fake.read_value = 0xBEEF;
    fake.next.intena = 0x6000;
    fake.next.intreq = 0x2000;
    fake.next.deadline = 1000;
    cpu.clock = 500;
    cpu.tail = 2;
    cpu.instruction = [&] { cpu.clock += 6; word = cpu.read16(0xDFF01E); };
    cpu.execute();
    check("a word read asks the chips at the time of the access, not of the instruction's start or end",
          fake.calls.size() == 1 && call_is(0, 'r', 3, 0xDFF01E, 2) && word == 0xBEEF);
    check("the state after the access reaches the dispatcher",
          program->chipset.intena == 0x6000 && program->chipset.intreq == 0x2000);
    check("the rest of the instruction leaves the chips one clock behind", program->chipset_behind);

    fake.calls.clear();
    fake.read_value = 0x1A5;
    cpu.instruction = [&] { cpu.clock += 4; byte = cpu.read8(0xBFE001); };
    cpu.execute();
    check("a CIA byte read is one byte at its own address",
          fake.calls.size() == 1 && call_is(0, 'r', 6, 0xBFE001, 1) && byte == 0xA5);

    fake.calls.clear();
    cpu.instruction = [&] { cpu.clock += 2; cpu.write16(0xDFF180, 0x0F0F); cpu.clock += 2; cpu.write8(0xBFD100, 0x7F); };
    cpu.execute();
    check("word and byte writes reach the chips, each at its time",
          fake.calls.size() == 2 && call_is(0, 'w', 8, 0xDFF180, 2, 0x0F0F) &&
          call_is(1, 'w', 9, 0xBFD100, 1, 0x7F));
    check("m68kemu's own registers saw none of it",
          program->chipset.dmacon == 0 && program->chipset.cia[1].ddra == 0);

    fake.calls.clear();
    cpu.instruction = nullptr;
    m68k_chipset_bus(program.get())->ack(program.get(), 0x8028);
    m68k_chipset_bus(program.get())->enable(program.get(), 0x8020, TRUE);
    m68k_chipset_bus(program.get())->enable(program.get(), 0x8008, FALSE);
    check("Exec's acknowledge and its enables are writes to INTREQ and INTENA",
          fake.calls.size() == 3 && call_is(0, 'w', 10, 0xDFF09C, 2, 0x0028) &&
          call_is(1, 'w', 10, 0xDFF09A, 2, 0x8020) && call_is(2, 'w', 10, 0xDFF09A, 2, 0x0008));
    m68k_chipset_close(program.get());
}

static void test_blitter_priority()
{
    Program program;
    AROSMoira cpu(program.get());

    fixture_reset();
    m68k_chipset_select(program.get());
    fake.busy_until = 18;
    cpu.write16(0xDFF096, 0x8240);
    cpu.clock += 2;
    check("the blitter is busy without priority", cpu.read16(0xDFF002) == 0x4240);
    cpu.write16(0xDFF180, 0x0123);
    cpu.read8(0xBFE001);
    check("without BLTPRI the accesses cost no extra read or time",
          fake.calls.size() == 4 && call_is(0, 'w', 0, 0xDFF096, 2, 0x8240) &&
          call_is(1, 'r', 1, 0xDFF002, 2) && call_is(2, 'w', 1, 0xDFF180, 2, 0x0123) &&
          call_is(3, 'r', 1, 0xBFE001, 1));

    fake.calls.clear();
    cpu.write16(0xDFF096, 0x8400);
    cpu.write16(0x400, 0x1234);
    check("setting BLTPRI and accessing plain memory do not wait",
          cpu.read16(0x400) == 0x1234 && fake.calls.size() == 1 && call_is(0, 'w', 1, 0xDFF096, 2, 0x8400));
    cpu.clock += 3;
    cpu.write16(0xDFF096, 0x0400);
    check("the write that clears BLTPRI reaches the chips only when BBUSY drops",
          fake.calls.size() == 5 && call_is(1, 'r', 2, 0xDFF002, 2) && call_is(2, 'r', 10, 0xDFF002, 2) &&
          call_is(3, 'r', 18, 0xDFF002, 2) && call_is(4, 'w', 18, 0xDFF096, 2, 0x0400));
    cpu.clock += 1;
    cpu.write16(0xDFF180, 0x0456);
    check("the next cycle completes the half clock left before the wait",
          fake.calls.size() == 6 && call_is(5, 'w', 19, 0xDFF180, 2, 0x0456));

    fake.busy_until = 30;
    cpu.write16(0xDFF096, 0x8400);
    fake.calls.clear();
    cpu.write16(0xDFF058, 0x0041);
    check("the next blit starts at the first check after the last one ended",
          fake.calls.size() == 4 && call_is(0, 'r', 19, 0xDFF002, 2) && call_is(1, 'r', 27, 0xDFF002, 2) &&
          call_is(2, 'r', 35, 0xDFF002, 2) && call_is(3, 'w', 35, 0xDFF058, 2, 0x0041));

    fake.busy_until = ~UQUAD(0);
    fake.calls.clear();
    cpu.write16(0xDFF096, 0x0400);
    check("even a blitter that stays busy lets the write through at the limit",
          program->running && !program->faulted && fake.calls.size() == 0x100000 / 8 + 2 &&
          call_is(fake.calls.size() - 2, 'r', 35 + 0x100000, 0xDFF002, 2) &&
          call_is(fake.calls.size() - 1, 'w', 35 + 0x100000, 0xDFF096, 2, 0x0400));
    m68k_chipset_close(program.get());
}

static void test_blitter_dma()
{
    Program program;
    AROSMoira cpu(program.get());

    fixture_reset();
    m68k_chipset_select(program.get());
    fake.busy_until = 8;
    cpu.write16(0xDFF096, 0x8440);
    check("without master DMA a busy blitter cannot hold the bus",
          cpu.read16(0xDFF002) == 0x4440 && call_is(1, 'r', 0, 0xDFF002, 2));
    cpu.write16(0xDFF096, 0x0040);
    cpu.write16(0xDFF096, 0x8200);
    fake.calls.clear();
    cpu.write16(0xDFF096, 0x8040);
    check("without blitter DMA the write that enables it can go through",
          fake.calls.size() == 2 && call_is(0, 'r', 0, 0xDFF002, 2) && call_is(1, 'w', 0, 0xDFF096, 2, 0x8040));
    fake.calls.clear();
    check("the program's DMACONR read gets the last poll once both enables are set",
          cpu.read16(0xDFF002) == 0x0640 && fake.calls.size() == 2 &&
          call_is(0, 'r', 0, 0xDFF002, 2) && call_is(1, 'r', 8, 0xDFF002, 2));
    m68k_chipset_close(program.get());
}

static void test_copper_priority()
{
    Program program;
    AROSMoira cpu(program.get());

    fixture_reset();
    fake.next.deadline = 4;
    m68k_chipset_select(program.get());
    cpu.write16(0xDFF096, 0x82C0);
    fake.calls.clear();
    cpu.clock += 6;
    cpu.write16(0xDFF180, 1);
    fake.next.deadline = 100;
    cpu.clock += 2;
    cpu.write16(0xDFF180, 2);
    cpu.write16(0xDFF180, 3);
    check("with Copper DMA and no BLTPRI only the first access after the deadline checks DMACONR",
          fake.calls.size() == 5 && call_is(0, 'w', 3, 0xDFF180, 2, 1) && call_is(1, 'a', 4) &&
          call_is(2, 'r', 4, 0xDFF002, 2) && call_is(3, 'w', 4, 0xDFF180, 2, 2) &&
          call_is(4, 'w', 4, 0xDFF180, 2, 3));

    fake.next.follow = 1;
    cpu.write16(0xDFF180, 4);
    fake.calls.clear();
    /* The Copper sets BLTPRI and stops during the next advance. */
    fake.dmacon |= 0x0400;
    fake.busy_until = 13;
    fake.next.follow = 0;
    fake.read_value = 0x1234;
    cpu.clock += 2;
    check("a read waits for a blit given priority by the Copper",
          cpu.read16(0xDFF006) == 0x1234 && fake.calls.size() == 4 && call_is(0, 'a', 5) &&
          call_is(1, 'r', 5, 0xDFF002, 2) && call_is(2, 'r', 13, 0xDFF002, 2) &&
          call_is(3, 'r', 13, 0xDFF006, 2));
    m68k_chipset_close(program.get());
}

/* Exec's functions on a program whose chips are the library's. */
static void test_exec_side()
{
    Program program;
    struct M68KEmuContext *ctx = program.get();
    const ULONG server = 0x20000;

    fixture_reset();
    m68k_chipset_select(program.get());
    program.ram[server + IRQ_NODE_PRI] = 0;
    m68k_write32(program.get(), server + IRQ_IS_CODE, 0x30000);
    m68k_chipset_add_int_server(program.get(), INTB_VERTB, server);
    check("AddIntServer enables its source in the chips",
          fake.calls.size() == 1 && call_is(0, 'w', 0, 0xDFF09A, 2, 0x8020));
    m68k_chipset_rem_int_server(program.get(), INTB_VERTB, server);
    check("RemIntServer of the last server disables it there",
          fake.calls.size() == 2 && call_is(1, 'w', 0, 0xDFF09A, 2, 0x0020));

    /* an audio request nobody of the program takes: switched off and acknowledged */
    fake.calls.clear();
    fake.next.intena = 0x4080;
    fake.next.intreq = 0x0080;
    m68k_chipset_bus(program.get())->read16(program.get(), 0x01E);
    fake.calls.clear();
    check("the vector of a level nobody owns returns at once",
          m68k_chipset_irq_vector(program.get(), 24 + 4, M68KEMU_IRQ_STUB) == M68KEMU_RTE_ADDR);
    check("after its source was switched off and acknowledged in the chips",
          fake.calls.size() == 2 && call_is(0, 'w', 0, 0xDFF09A, 2, 0x0080) &&
          call_is(1, 'w', 0, 0xDFF09C, 2, 0x0080));

    /* a blitter request the program enabled and left to the system, where
       graphics.library owns its vector: acknowledged, and still enabled */
    fake.calls.clear();
    fake.next.intena = 0x4040;
    fake.next.intreq = 0x0040;
    m68k_chipset_bus(program.get())->read16(program.get(), 0x01E);
    fake.calls.clear();
    check("a blitter request nobody of the program takes does not stop it",
          m68k_chipset_irq_vector(program.get(), 24 + 3, M68KEMU_IRQ_STUB) == M68KEMU_RTE_ADDR);
    check("and is acknowledged in the chips",
          fake.calls.size() == 1 && call_is(0, 'w', 0, 0xDFF09C, 2, 0x0040));
    /* a source of the same kind that no part of the system owns still stops it */
    fake.calls.clear();
    fake.next.intena = 0x4800;
    fake.next.intreq = 0x0800;
    m68k_chipset_bus(program.get())->read16(program.get(), 0x01E);
    check("a serial request nobody takes still takes the fault path",
          m68k_chipset_irq_vector(program.get(), 24 + 5, M68KEMU_IRQ_STUB) == M68KEMU_FAULT_STUB);
    m68k_chipset_close(program.get());
}

/* graphics.library's part of a real machine: the system's two lists in
   the program's GfxBase, and at each vertical blank the list of the frame
   from there to COP2LC. */
static void test_graphics_side()
{
    Program program;
    struct M68KEmuContext *ctx = program.get();
    const ULONG gb = 0x30000, later = 0x31000, own = 0x45678;
    ULONG list, second;

    fixture_reset();
    fake.answer.ram_size = 0x80000;
    m68k_chipset_select(ctx);
    ctx->m68k_sysbase = 0x20000;
    gfx_base = gb;
    m68k_chipset_bus(ctx)->start(ctx);
    list = fake.calls.size() == 19 ? (fake.calls[10].value << 16) | fake.calls[11].value : 0;
    second = fake.calls.size() == 19 ? (fake.calls[12].value << 16) | fake.calls[13].value : 0;
    check("a GfxBase the program has at the start holds the system's two lists",
          list && m68k_read32(ctx, gb + 38) == list && m68k_read32(ctx, gb + 50) == second &&
          m68k_read32(ctx, gb + 54) == second);
    const ULONG free_after_start = ctx->rgn[RGN_CHIP].free;
    m68k_chipset_bus(ctx)->gfxbase(ctx, later);
    check("a GfxBase opened later reuses both lists without allocating more Chip RAM",
          ctx->rgn[RGN_CHIP].free == free_after_start && list &&
          m68k_read32(ctx, later + 38) == list && m68k_read32(ctx, later + 50) == second &&
          m68k_read32(ctx, later + 54) == second);

    for (int round = 0; round < 4; round++)
    {
        static const char *const what[] = {
            "the vertical blank left to the system puts the list of the frame in COP2LC",
            "a list the program stored in GfxBase->LOFlist goes there at the next one",
            "no list there is the system's own again",
            "and so it is for a program without a GfxBase",
        };
        ULONG wanted = round == 1 ? own : second;

        if (round == 1)
            m68k_write32(ctx, gb + 50, own);
        else if (round == 2)
            m68k_write32(ctx, gb + 50, 0);
        else if (round == 3)
            gfx_base = 0;
        fake.calls.clear();
        fake.next.intena = 0x4020;
        fake.next.intreq = 0x0020;
        m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
        fake.calls.clear();
        check(what[round],
              m68k_chipset_irq_vector(ctx, 24 + 3, M68KEMU_IRQ_STUB) == M68KEMU_RTE_ADDR &&
              fake.calls.size() == 3 && call_is(0, 'w', 0, 0xDFF084, 2, wanted >> 16) &&
              call_is(1, 'w', 0, 0xDFF086, 2, wanted & 0xFFFF) && call_is(2, 'w', 0, 0xDFF09C, 2, 0x0020));
    }

    /* The program's level 3 handler jumps to the vector it saved. */
    gfx_base = gb;
    m68k_write32(ctx, gb + 50, own);
    fake.request = 0x0020;
    fake.next.intena = 0x4020;
    fake.next.intreq = fake.request;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    fake.calls.clear();
    check("a jump to the old vector loads COP2LC and acknowledges the vertical blank",
          m68k_chipset_irq_chain(ctx, 3) == M68KEMU_IRQ_EXIT &&
          fake.calls.size() == 3 && call_is(0, 'w', 0, 0xDFF084, 2, own >> 16) &&
          call_is(1, 'w', 0, 0xDFF086, 2, own & 0xFFFF) && call_is(2, 'w', 0, 0xDFF09C, 2, 0x0020));
    fake.calls.clear();
    check("a second jump with nothing pending leaves the chips alone",
          !ctx->chipset.intreq && m68k_chipset_irq_chain(ctx, 3) == M68KEMU_IRQ_EXIT &&
          fake.calls.empty() && !ctx->chipset.irq_active);
    m68k_chipset_close(ctx);
}

/* A program that never opens graphics.library takes GfxBase from the data
   of Exec's blitter vector, at $9C of ExecBase, and stores its list there. */
static void test_blitter_vector_data()
{
    Program program;
    struct M68KEmuContext *ctx = program.get();
    const ULONG sysbase = 0x20000, gb = 0x30000, own = 0x45678;
    ULONG found;

    fixture_reset();
    fake.answer.ram_size = 0x80000;
    m68k_chipset_select(ctx);
    ctx->m68k_sysbase = sysbase;
    gfx_base = 0;
    gfx_base_made = gb;
    m68k_chipset_bus(ctx)->start(ctx);
    found = m68k_read32(ctx, sysbase + 0x9C);
    check("the data of Exec's blitter vector is GfxBase for a program that has not opened it",
          found == gb && m68k_read32(ctx, gb + 50) != 0);
    check("the other vectors' data are left alone",
          m68k_read32(ctx, sysbase + 0x90) == 0 && m68k_read32(ctx, sysbase + 0xA8) == 0);
    m68k_write32(ctx, found + 50, own);
    fake.next.intena = 0x4020;
    fake.next.intreq = 0x0020;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    fake.calls.clear();
    check("a list stored through it is the next frame's",
          m68k_chipset_irq_vector(ctx, 24 + 3, M68KEMU_IRQ_STUB) == M68KEMU_RTE_ADDR &&
          fake.calls.size() == 3 && call_is(0, 'w', 0, 0xDFF084, 2, own >> 16) &&
          call_is(1, 'w', 0, 0xDFF086, 2, own & 0xFFFF));
    gfx_base = gfx_base_made = 0;
    m68k_chipset_close(ctx);
}

/* Without the lists there is nothing of the system's to point to. */
static void test_graphics_side_without_lists()
{
    Program program;
    struct M68KEmuContext *ctx = program.get();
    const ULONG gb = 0x30000;

    fixture_reset();
    fake.answer.ram_size = 0x80000;
    m68k_chipset_select(ctx);
    ctx->m68k_sysbase = 0x20000;
    heap_empty = true;
    gfx_base = gb;
    m68k_write32(ctx, gb + 50, 0x12345678);
    m68k_chipset_bus(ctx)->start(ctx);
    fake.calls.clear();
    fake.next.intena = 0x4020;
    fake.next.intreq = 0x0020;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    fake.calls.clear();
    check("without the system's lists GfxBase is left alone and the vertical blank only acknowledged",
          m68k_read32(ctx, gb + 50) == 0x12345678 &&
          m68k_chipset_irq_vector(ctx, 24 + 3, M68KEMU_IRQ_STUB) == M68KEMU_RTE_ADDR &&
          fake.calls.size() == 1 && call_is(0, 'w', 0, 0xDFF09C, 2, 0x0020));
    heap_empty = false;
    m68k_chipset_close(ctx);
}

/* The two CIAs are the library's and cia.resource is m68kemu's: its half
   of a real machine goes through the bus. */
static void test_cia_resource()
{
    Program program;
    struct M68KEmuContext *ctx = program.get();
    const ULONG is = 0x20000;
    struct M68KIrqCall call;

    fixture_reset();
    m68k_chipset_select(ctx);
    m68k_write32(ctx, is + 14, 0x1234);
    m68k_write32(ctx, is + 18, 0x30000);

    /* without a vector the chip's ICR is the program's own */
    fake.next.intena = 0x6000;
    fake.next.intreq = 0x2000;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    fake.calls.clear();
    check("an EXTER request with no vector and no server is only acknowledged",
          m68k_chipset_irq_vector(ctx, 24 + 6, M68KEMU_IRQ_STUB) == M68KEMU_RTE_ADDR);
    check("and the CIA's ICR is not read for it",
          fake.calls.size() == 1 && call_is(0, 'w', 0, 0xDFF09C, 2, 0x2000));

    fake.calls.clear();
    fake.next.intreq = 0;
    check("AddICRVector of CIA-B's timer A is taken", m68k_cia_vector(ctx, 1, 0, is, TRUE) == 0);
    check("and enables the flag in the chip's mask",
          fake.calls.size() == 1 && call_is(0, 'w', 0, 0xBFDD00, 1, 0x81));

    /* the timer's interrupt: the resource reads the flags and calls the vector */
    fake.next.intreq = 0x2000;
    fake.read_value = 0x81;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    fake.calls.clear();
    check("the CIA's interrupt enters Exec's dispatcher",
          m68k_chipset_irq_vector(ctx, 24 + 6, M68KEMU_IRQ_STUB) == M68KEMU_IRQ_STUB);
    check("after the resource read the chip's ICR",
          fake.calls.size() == 1 && call_is(0, 'r', 0, 0xBFDD00, 1, 0));
    fake.read_value = 0;
    m68k_chipset_irq_start(ctx, 6);
    check("the vector of the flag is called",
          m68k_chipset_irq_next(ctx, 6, 0, &call) && call.code == 0x30000 && call.data == 0x1234);
    fake.calls.clear();
    check("and nothing else", !m68k_chipset_irq_next(ctx, 6, 0, &call) && !ctx->chipset.irq_active);
    check("the request is acknowledged, and the ICR read once more for what came meanwhile",
          fake.calls.size() == 2 && call_is(0, 'w', 0, 0xDFF09C, 2, 0x2000) &&
          call_is(1, 'r', 0, 0xBFDD00, 1, 0));

    /* a flag that came while the vector ran is requested again */
    fake.next.intreq = 0x2000;
    fake.read_value = 0x81;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    check("the next interrupt enters too", m68k_chipset_irq_vector(ctx, 24 + 6, M68KEMU_IRQ_STUB) == M68KEMU_IRQ_STUB);
    m68k_chipset_irq_start(ctx, 6);
    check("and calls the vector", m68k_chipset_irq_next(ctx, 6, 0, &call) && call.code == 0x30000);
    fake.calls.clear();
    check("which ends", !m68k_chipset_irq_next(ctx, 6, 0, &call));
    check("a flag read after the acknowledgement sets the request in the chips again",
          fake.calls.size() == 3 && call_is(1, 'r', 0, 0xBFDD00, 1, 0) &&
          call_is(2, 'w', 0, 0xDFF09C, 2, 0xA000));
    fake.read_value = 0;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    check("that flag has its interrupt", m68k_chipset_irq_vector(ctx, 24 + 6, M68KEMU_IRQ_STUB) == M68KEMU_IRQ_STUB);
    m68k_chipset_irq_start(ctx, 6);
    check("and its call", m68k_chipset_irq_next(ctx, 6, 0, &call) && call.code == 0x30000 &&
          !m68k_chipset_irq_next(ctx, 6, 0, &call));

    /* a flag of the chip that no vector has: read, kept, and the request only acknowledged */
    fake.next.intreq = 0x2000;
    fake.read_value = 0x82;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    check("a flag no vector has does not enter the dispatcher",
          m68k_chipset_irq_vector(ctx, 24 + 6, M68KEMU_IRQ_STUB) == M68KEMU_RTE_ADDR);
    fake.read_value = 0;
    fake.next.intreq = 0;
    fake.calls.clear();
    check("SetICR reads the chip and answers the flags the resource holds", m68k_cia_set(ctx, 1, 0x02) == 0x02);
    check("through the bus", fake.calls.size() == 1 && call_is(0, 'r', 0, 0xBFDD00, 1, 0));

    /* the same while the program sleeps: Exec's own level 6 vector, which a parked CPU may serve */
    m68k_write32(ctx, (24 + 6) * 4, M68KEMU_IRQ_STUB);
    fake.next.intreq = 0x2000;
    fake.read_value = 0x81;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    check("a CIA with a vector is a source to wait for", m68k_chipset_wait_source(ctx, 0, 0));
    check("a wait starts the CIA's interrupt for the resource's vector", m68k_chipset_wait_irq(ctx, 0, 0) == 6);
    fake.read_value = 0;
    fake.next.intreq = 0;
    check("and calls it", m68k_chipset_irq_next(ctx, 6, 0, &call) && call.code == 0x30000 &&
          !m68k_chipset_irq_next(ctx, 6, 0, &call));
    fake.next.intreq = 0x2000;
    fake.read_value = 0x82;
    m68k_chipset_bus(ctx)->read16(ctx, 0x01E);
    fake.calls.clear();
    check("a wait starts nothing for a flag no vector has", m68k_chipset_wait_irq(ctx, 0, 0) == 0);
    check("and acknowledges its request", fake.calls.size() >= 2 && call_is(0, 'r', 0, 0xBFDD00, 1, 0) &&
          call_is(1, 'w', 0, 0xDFF09C, 2, 0x2000));
    fake.read_value = 0;
    fake.next.intreq = 0;
    m68k_cia_set(ctx, 1, 0x02);

    fake.calls.clear();
    m68k_cia_vector(ctx, 1, 0, is, FALSE);
    check("RemICRVector disables the flag in the chip's mask",
          fake.calls.size() == 1 && call_is(0, 'w', 0, 0xBFDD00, 1, 0x01));
    m68k_chipset_close(ctx);
}

/* A request that is there when the program goes to sleep starts in its
   wait, whichever chips made it. */
static void test_waits(bool library)
{
    Program program;
    struct M68KEmuContext *ctx = program.get();
    const ULONG server = 0x20000;

    fixture_reset();
    if (library)
        m68k_chipset_select(program.get());
    else
        m68k_chipset_start(program.get());
    program.ram[server + IRQ_NODE_PRI] = 0;
    m68k_write32(program.get(), server + IRQ_IS_CODE, 0x30000);
    m68k_chipset_add_int_server(program.get(), INTB_VERTB, server);
    /* Exec's own level 3 vector, which a parked CPU may serve */
    program.ram[(24 + 3) * 4 + 1] = M68KEMU_IRQ_STUB >> 16;
    program.ram[(24 + 3) * 4 + 2] = (M68KEMU_IRQ_STUB >> 8) & 0xFF;
    program.ram[(24 + 3) * 4 + 3] = M68KEMU_IRQ_STUB & 0xFF;
    program->chipset.intena = INTF_INTEN | INTF_VERTB;
    program->chipset.intreq = INTF_VERTB;
    check(library ? "a pending request of the library's chips lets no wait sleep"
                  : "a pending request of m68kemu's own chips lets no wait sleep",
          m68k_chipset_wait_us(program.get(), 0, 0) == 0);
    check("it is a source to wait for", m68k_chipset_wait_source(program.get(), 0, 0));
    check("and its interrupt starts in the wait",
          m68k_chipset_wait_irq(program.get(), 0, 0) == 3 && program->chipset.irq_active == (1U << 3));
    if (library)
        check("with no call to chips that are at the program's time",
              fake.calls.size() == 1 && call_is(0, 'w', 0, 0xDFF09A, 2, 0x8020));
    m68k_chipset_rem_int_server(program.get(), INTB_VERTB, server);
    m68k_chipset_close(program.get());
}

#define CLOCK_HZ 3546895u
#define LINE     (CLOCK_HZ / 15625)

/* The program sleeps: its lock is let go, and taken again that much later. */
static void sleep_for(Program &program, long long us)
{
    m68k_chips_asleep(program.get());
    host_now += us;
    m68k_chips_awake(program.get());
}

static bool read_is_at(Program &program, UQUAD time)
{
    fake.calls.clear();
    m68k_chipset_bus(program.get())->read16(program.get(), 0x01E);
    return fake.calls.size() == 1 && call_is(0, 'r', time, 0xDFF01E, 2);
}

/* The time all tasks of the program sleep is the host's, and the program's. */
static void test_sleep()
{
    Program program;
    AROSMoira cpu(program.get());

    fixture_reset();
    m68k_chipset_select(program.get());
    sleep_for(program, 20000);
    check("a sleep alone asks the chips nothing", fake.calls.empty());
    cpu.tail = 2;
    cpu.execute();
    check("the next instruction is 20 ms later, in the chips' clocks, and one clock of its own",
          fake.calls.size() == 1 && call_is(0, 'a', 70938));
    sleep_for(program, 1);
    check("a microsecond is three and a half clocks: four with what the first sleep left",
          read_is_at(program, 70942));
    sleep_for(program, 1);
    check("and three the next time", read_is_at(program, 70945));
    host_now += 1000;
    m68k_chips_awake(program.get());
    check("time in which a task held the lock is not counted again", read_is_at(program, 70945));
    sleep_for(program, -5);
    check("a host clock that went back is no time", read_is_at(program, 70945));
    sleep_for(program, 10000000);
    check("of a long sleep a tenth of a second is the program's", read_is_at(program, 70945 + CLOCK_HZ / 10));

    /* an interrupt in service keeps the rest of a sleep for after it */
    sleep_for(program, 1000);
    program->chipset.irq_active = 1U << 3;
    check("a handler that a wait started runs at the time of its request",
          read_is_at(program, 70945 + CLOCK_HZ / 10));
    fake.calls.clear();
    cpu.execute();
    check("and so do its instructions", fake.calls.size() == 1 && call_is(0, 'a', 70946 + CLOCK_HZ / 10));
    program->chipset.irq_active = 0;
    check("the rest of the sleep passes after it", read_is_at(program, 70946 + CLOCK_HZ / 10 + 3546));

    /* every way of the program to its chips finds them after the sleep */
    sleep_for(program, 100);
    fake.calls.clear();
    m68k_chipset_bus(program.get())->ack(program.get(), 0x0008);
    check("a write of Exec's after a sleep is at the later time",
          fake.calls.size() == 1 && call_is(0, 'w', 70946 + CLOCK_HZ / 10 + 3546 + 355, 0xDFF09C, 2, 0x0008));
    sleep_for(program, 100);
    fake.calls.clear();
    m68k_chipset_bus(program.get())->clock(program.get());
    check("and so is a look at their requests",
          fake.calls.size() == 1 && call_is(0, 'a', 70946 + CLOCK_HZ / 10 + 3546 + 710));
    m68k_chipset_close(program.get());

    /* a host without a clock: version 1, the chips stand still */
    fixture_reset();
    host_hz = 0;
    {
        Program still;

        m68k_chipset_select(still.get());
        sleep_for(still, 20000);
        check("without a host clock a sleep is no time", read_is_at(still, 0));
        check("and no wait is timed for the chips", m68k_chipset_wait_us(still.get(), 0, 0) == 0xFFFFFFFFu);
        m68k_chipset_close(still.get());
    }
}

/* A program with a vertical blank server, asleep with the level 3 vector as
   given: Exec's, or its own. */
static void sleeper(Program &program, bool server, ULONG vector)
{
    struct M68KEmuContext *ctx = program.get();
    const ULONG node = 0x20000;

    fake.next.intena = 0x4020;
    fake.request = 0x0020;
    m68k_chipset_select(ctx);
    if (server)
    {
        program.ram[node + IRQ_NODE_PRI] = 0;
        m68k_write32(ctx, node + IRQ_IS_CODE, 0x30000);
        m68k_chipset_add_int_server(ctx, INTB_VERTB, node);
    }
    m68k_write32(ctx, (24 + 3) * 4, vector ? vector : M68KEMU_IRQ_STUB);
    fake.calls.clear();
}

/* The server chain of a level a wait started, to its end */
static bool serve(Program &program, UQUAD time)
{
    struct M68KEmuContext *ctx = program.get();
    struct M68KIrqCall call;
    bool ok = m68k_chipset_irq_next(ctx, 3, 0, &call) && call.code == 0x30000;

    ok = ok && read_is_at(program, time);
    fake.calls.clear();
    ok = ok && !m68k_chipset_irq_next(ctx, 3, 0, &call) && !ctx->chipset.irq_active;
    return ok && !fake.calls.empty() && call_is(fake.calls.size() - 1, 'w', time, 0xDFF09C, 2, 0x0020);
}

/* In a wait the chips go through the time the program slept, and their
   requests are served where they came up. */
static void test_sleep_served()
{
    {
        Program program;
        struct M68KEmuContext *ctx = program.get();

        fixture_reset();
        fake.next.follow = 1;
        sleeper(program, true, 0);
        check("chips that cannot tell their deadline are looked at every millisecond",
              m68k_chipset_wait_us(ctx, 0, 0) == 1000 && m68k_chipset_wait_source(ctx, 0, 0));
        fake.requests = {1000, 3000};
        sleep_for(program, 1000);
        check("time that was slept is due at once", m68k_chipset_wait_us(ctx, 0, 0) == 0);
        check("the wait takes the chips line by line to the first request",
              m68k_chipset_wait_irq(ctx, 0, 0) == 3 && ctx->chipset.irq_active == (1U << 3) &&
              fake.calls.size() == 5 && call_is(0, 'a', LINE) && call_is(4, 'a', 5 * LINE));
        check("its server runs there and Exec acknowledges it there", serve(program, 5 * LINE));
        fake.calls.clear();
        check("the second request of the same sleep is a second interrupt",
              m68k_chipset_wait_irq_next(ctx, 0, 0) == 3 && fake.calls.size() == 9 &&
              call_is(8, 'a', 14 * LINE));
        check("served at its own time", serve(program, 14 * LINE));
        fake.calls.clear();
        check("then the rest of the sleep passes and nothing starts",
              m68k_chipset_wait_irq_next(ctx, 0, 0) == 0 && !ctx->chipset.irq_active &&
              fake.calls.size() == 2 && call_is(0, 'a', 15 * LINE) && call_is(1, 'a', 3546));
        check("and the wait may sleep again", m68k_chipset_wait_us(ctx, 0, 0) == 1000);
        ctx->chipset.intena = 0x0020;
        check("with the master enable off nothing of the chips can interrupt a wait",
              m68k_chipset_wait_us(ctx, 0, 0) == 20000 && !m68k_chipset_wait_source(ctx, 0, 0));
        ctx->chipset.intena = 0x4020;
        ctx->disable = 1;
        check("nor with interrupts disabled",
              m68k_chipset_wait_us(ctx, 0, 0) == 20000 && !m68k_chipset_wait_source(ctx, 0, 0));
        ctx->disable = 0;
        m68k_chipset_close(ctx);
    }
    {
        Program program;
        struct M68KEmuContext *ctx = program.get();

        fixture_reset();
        fake.period = 1000;
        sleeper(program, true, 0);
        check("chips that tell their deadline are looked at then: 1000 clocks are 282 microseconds",
              m68k_chipset_wait_us(ctx, 0, 0) == 282);
        fake.requests = {2500};
        sleep_for(program, 1000);
        check("and the wait takes them from deadline to deadline",
              m68k_chipset_wait_irq(ctx, 0, 0) == 3 && fake.calls.size() == 3 &&
              call_is(0, 'a', 1000) && call_is(1, 'a', 2000) && call_is(2, 'a', 3000));
        check("to the request, which is served", serve(program, 3000));
        fake.calls.clear();
        check("the rest of the sleep ends before their next deadline: one step",
              m68k_chipset_wait_irq_next(ctx, 0, 0) == 0 && fake.calls.size() == 1 &&
              call_is(0, 'a', 3546));
        check("the wait sleeps what is left to that deadline: 454 clocks are 128 microseconds",
              m68k_chipset_wait_us(ctx, 0, 0) == 128);
        fake.period = 10000000;
        sleep_for(program, 100);
        fake.calls.clear();
        check("a short sleep passes in one step, with the part of a clock the first one left",
              m68k_chipset_wait_irq_next(ctx, 0, 0) == 0 && fake.calls.size() == 1 &&
              call_is(0, 'a', 3546 + 355));
        check("the wait of chips with a far deadline sleeps a frame at most",
              m68k_chipset_wait_us(ctx, 0, 0) == 20000);
        m68k_chipset_close(ctx);
    }
    {
        Program program;
        struct M68KEmuContext *ctx = program.get();

        fixture_reset();
        fake.next.follow = 1;
        sleeper(program, false, 0);
        check("with no handler of the program a wait sleeps a frame at most",
              m68k_chipset_wait_us(ctx, 0, 0) == 20000 && !m68k_chipset_wait_source(ctx, 0, 0));
        fake.requests = {500};
        sleep_for(program, 1000);
        check("the chips go through the sleep all the same",
              m68k_chipset_wait_irq(ctx, 0, 0) == 0 && !ctx->chipset.irq_active &&
              fake.calls.size() == 16 && call_is(15, 'a', 3546));
        check("and their request is left to the running program", (ctx->chipset.intreq & 0x0020) != 0);
        m68k_chipset_close(ctx);
    }
    {
        Program program;
        struct M68KEmuContext *ctx = program.get();

        fixture_reset();
        fake.next.follow = 1;
        sleeper(program, true, 0x40000);
        check("a level whose vector is the program's own arms no wait",
              m68k_chipset_wait_us(ctx, 0, 0) == 20000 && !m68k_chipset_wait_source(ctx, 0, 0));
        fake.requests = {500};
        sleep_for(program, 1000);
        check("no interrupt of it starts in one",
              m68k_chipset_wait_irq(ctx, 0, 0) == 0 && !ctx->chipset.irq_active && call_is(15, 'a', 3546));
        check("nor in the next wait, where it is pending from the start",
              (ctx->chipset.intreq & 0x0020) && m68k_chipset_wait_irq(ctx, 0, 0) == 0 &&
              !ctx->chipset.irq_active);
        check("the program takes it when it runs again", m68k_chipset_poll_irq(ctx, FALSE, 0) == 3);
        m68k_chipset_close(ctx);
    }
}

/* The chips' DMA reads what was in memory until the program's time. */
static void test_memory()
{
    Program program;
    AROSMoira cpu(program.get());

    fixture_reset();
    fake.next.deadline = 1000;
    m68k_chipset_select(program.get());
    fake.watch = &program.ram[0x400];
    program.ram[0x400] = 0x11;

    cpu.clock = 0;
    cpu.tail = 8;
    cpu.execute();
    check("the chips are behind", program->chipset_behind && fake.calls.empty());
    cpu.write8(0x100000, 0x66);
    check("a write past their Chip RAM does not concern them",
          fake.calls.empty() && program.ram[0x100000] == 0x66 && program->chipset_behind);
    cpu.write8(0xFFFFF, 0x55);
    check("a byte written at the end of Chip RAM first brings them to the program's time",
          fake.calls.size() == 1 && call_is(0, 'a', 4) && program.ram[0xFFFFF] == 0x55 &&
          !program->chipset_behind);
    cpu.write8(0x400, 0x22);
    check("chips at the program's time are not asked again",
          fake.calls.size() == 1 && program.ram[0x400] == 0x22);

    cpu.tail = 4;
    cpu.execute();
    cpu.write16(0x400, 0x4455);
    check("a word written into Chip RAM is seen by the chips only after they caught up",
          fake.calls.size() == 2 && call_is(1, 'a', 6) && fake.calls[1].watched == 0x22 &&
          program.ram[0x400] == 0x44 && program.ram[0x401] == 0x55);
    cpu.execute();
    cpu.write8(0x400, 0x77);
    check("and so is a byte",
          fake.calls.size() == 3 && call_is(2, 'a', 8) && fake.calls[2].watched == 0x44 &&
          program.ram[0x400] == 0x77);
    m68k_chipset_close(program.get());
}

static void test_failure()
{
    Program program;
    AROSMoira cpu(program.get());

    fixture_reset();
    fake.next.deadline = 1000000;
    m68k_chipset_select(program.get());
    fake.status = M68KCHIPS_ERR_ACCESS;
    fake.read_value = 0x1234;
    check("a register the chips do not have reads as zero", cpu.read16(0xDFF1FE) == 0);
    check("and stops the program as a fault does", !program->running && program->faulted);
    expect_log("with a line that names the chips and the reason",
        "M68KEMU_CHIPSET is \"rigel\" and the program used a register the chips do not have; "
        "the program is stopped\n");
    fake.status = M68KCHIPS_OK;
    cpu.write16(0xDFF180, 1);
    cpu.clock += 4000;
    cpu.chipsTime();
    m68k_chipset_bus(program.get())->clock(program.get());
    check("failed chips are told no time and no write", fake.calls.empty() && !program->chipset_behind);
    check("and are read as zero without being asked",
          cpu.read16(0xDFF006) == 0 && cpu.read8(0xBFE001) == 0 && fake.calls.empty());
    expect_log("and the line is written once", "");
    m68k_chipset_close(program.get());
    check("they are still closed at the end", fake.closes == 1 && library_closes == 1);

    static const struct { LONG status; const char *line; } other[] =
    {
        { M68KCHIPS_ERR_TIME,  "M68KEMU_CHIPSET is \"rigel\" and the chips refused the program's time; the program is stopped\n" },
        { M68KCHIPS_ERR_FAULT, "M68KEMU_CHIPSET is \"rigel\" and the chips reached outside their memory; the program is stopped\n" },
    };
    for (const auto &o : other)
    {
        Program second;
        AROSMoira core(second.get());

        fixture_reset();
        fake.next.deadline = 2;
        m68k_chipset_select(second.get());
        fake.status = o.status;
        core.tail = 8;
        core.execute();
        check("a failed advance stops the program too", !second->running && second->faulted);
        expect_log("and says which failure it was", o.line);
        m68k_chipset_close(second.get());
    }
}

/* Chips are where the call asked, or they are no longer the program's. */
static void test_astray(long long astray)
{
    Program program;
    AROSMoira cpu(program.get());

    fixture_reset();
    fake.next.deadline = 2;
    m68k_chipset_select(program.get());
    fake.astray = astray;
    cpu.tail = 8;
    cpu.execute();
    check("chips that answer another time than the program's stop it as a fault",
          fake.calls.size() == 1 && !program->running && program->faulted);
    expect_log("with their own line",
        "M68KEMU_CHIPSET is \"rigel\" and the chips are not at the program's time; the program is stopped\n");
    m68k_chipset_close(program.get());
}

static void test_stop()
{
    Program program;
    AROSMoira cpu(program.get());

    fixture_reset();
    fake.next.deadline = 2;
    m68k_chipset_select(program.get());
    fake.next.stop = 1;
    cpu.tail = 8;
    cpu.execute();
    check("chips that ask for the end stop the program without a fault",
          !program->running && !program->faulted);
    expect_log("and without a line", "");
    m68k_chipset_close(program.get());
}

/* M68KEMU_CPU with chips that keep the program's time. */
static void test_engine(const char *cpu, bool library, LONG expected, bool opened)
{
    Program program;

    fixture_reset();
    cpu_setting = cpu;
    if (!library)
        chipset_setting = nullptr;
    m68kemu_host_engine_say_calls = 0;
    check("the chips are chosen first", m68k_chipset_select(program.get()) == 0);
    check("the engine's answer", eng_select(program.get()) == expected);
    check("the engine's library is opened only for m68kemu's own chips", engine_opens == (opened ? 1u : 0u));
    check("the engine runs only then", !program->eng_run == !opened);
    check("a refusal has its line", m68kemu_host_engine_say_calls == (expected < 0 ? 1u : 0u));
    if (library && cpu && !std::strcmp(cpu, "auto"))
        check("auto says why the interpreter runs the program",
              program->eng_why && !std::strcmp(program->eng_why, "the program's chips need the interpreter"));
    m68k_chipset_close(program.get());
}

#include "test_chips_view.inc"

int main()
{
    test_refusals();
    test_opened(0x100000);
    test_opened(0x080000);
    test_opened(CHIP_END);
    test_start();
    test_start_without_list();
    test_stubs();
    test_time();
    test_registers();
    test_blitter_priority();
    test_blitter_dma();
    test_copper_priority();
    test_exec_side();
    test_graphics_side();
    test_blitter_vector_data();
    test_graphics_side_without_lists();
    test_views();
    test_cia_resource();
    test_waits(true);
    test_waits(false);
    test_sleep();
    test_sleep_served();
    test_memory();
    test_failure();
    test_astray(-1);
    test_astray(1);
    test_stop();
    test_engine("jit", true, -1, false);
    test_engine("auto", true, 0, false);
    test_engine("interpreter", true, 0, false);
    test_engine(nullptr, true, 0, false);
    test_engine("jit", false, 0, true);
    test_engine("auto", false, 0, true);
    std::printf("%u/%u chips library checks passed\n", checks - failures, checks);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
