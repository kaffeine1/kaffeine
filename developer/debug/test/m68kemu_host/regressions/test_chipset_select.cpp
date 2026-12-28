/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    M68KEMU_CHIPSET and the table of a program's custom chips: what the
    variable selects, refuses or passes on to a library of chips, and
    which calls go through the table.
*/
#include <aros/debug.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include "m68kemu_intern.h"
#include "m68kemu_offsets.h"

static const char *chipset_setting;
static LONG dos_error;
static std::string program_log;
static unsigned checks, failures;
static unsigned setting_reads;

[[maybe_unused]] static LONG select_get_var(CONST_STRPTR name, STRPTR buffer, LONG size, ULONG flags)
{
    const char *value = nullptr;

    if (flags != 0)
        std::abort();
    if (std::strcmp(reinterpret_cast<const char *>(name), "M68KEMU_CHIPSET") == 0)
    {
        ++setting_reads;
        value = chipset_setting;
    }
    else if (std::strcmp(reinterpret_cast<const char *>(name), "M68KEMU_TRACE_CHIPSET") != 0)
        std::abort();
    dos_error = 123;
    if (!value)
        return -1;
    if (size <= 0)
        std::abort();
    /* as DOS: what fits, with its end */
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

/* The library's debug lines, which no check here reads. */
static void debug_print(const char *, ...) __attribute__((format(printf, 1, 2)));
static void debug_print(const char *, ...) {}

#undef GetVar
#define GetVar select_get_var
#undef bug
#define bug debug_print
#define IoErr() (dos_error)
#define SetIoErr(error) (dos_error = (error))
#define M68KEMU_HOST_WITH_MOIRA
#define M68KEMU_HOST_CUSTOM_LOG
#include "m68kemu_host_stubs.inc"

using u8 = UBYTE;
using u16 = UWORD;
using u32 = ULONG;

struct MemoryCallbacks
{
    virtual u8 read8(u32) const = 0;
    virtual u16 read16(u32) const = 0;
    virtual void write8(u32, u8) const = 0;
    virtual void write16(u32, u16) const = 0;
};

struct AROSMoira : MemoryCallbacks
{
    M68KEmuContext *ctx;
    u32 pc0 = 0;
    bool nested = false, nested_done = false, nested_returned = false;
    /* The program's own CPU: the input handler guards let every access through. */
    M68KTaskState task_state = {};
    M68KTaskState *ts = &task_state;
    mutable const char *input_failure = nullptr;

    explicit AROSMoira(M68KEmuContext *context) : ctx(context) {}
    void failInput(const char *reason) const { if (!input_failure) input_failure = reason; }
    u32 getPC0() const { return pc0; }
    void setPC0(u32 pc) { pc0 = pc; }

#include "select_methods.inc"
};

#include "select_engine.inc"

/* The library's side (m68kemu_chips.c), which test_chips_library.cpp checks. */
static std::string library_name;
static LONG library_answer;
static unsigned library_calls;

extern "C" LONG m68k_chips_select(struct M68KEmuContext *, const char *name)
{
    ++library_calls;
    library_name = name;
    return library_answer;
}

extern "C" {
#include "select_launch.inc"
}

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

/* A second set of chips, which only records what reaches it. */
struct Recorder
{
    unsigned starts = 0, clocks = 0, closes = 0;
    unsigned reads8 = 0, writes8 = 0, reads16 = 0, writes16 = 0;
    ULONG last_addr = 0, last_pc = 0;
    UWORD last_reg = 0, last_word = 0;
    UBYTE last_byte = 0;
};

static Recorder recorder;

static void rec_start(M68KEmuContext *) { ++recorder.starts; }
static void rec_clock(M68KEmuContext *) { ++recorder.clocks; }
static void rec_close(M68KEmuContext *) { ++recorder.closes; }
static void rec_ack(M68KEmuContext *, UWORD) { std::abort(); }
static void rec_enable(M68KEmuContext *, UWORD, BOOL) { std::abort(); }

static BOOL rec_read8(M68KEmuContext *, ULONG addr, ULONG pc, UBYTE *value)
{
    ++recorder.reads8;
    recorder.last_addr = addr;
    recorder.last_pc = pc;
    *value = 0x5A;
    return TRUE;
}

static BOOL rec_write8(M68KEmuContext *, ULONG addr, UBYTE value, ULONG pc)
{
    ++recorder.writes8;
    recorder.last_addr = addr;
    recorder.last_pc = pc;
    recorder.last_byte = value;
    return TRUE;
}

static UWORD rec_read16(M68KEmuContext *, UWORD reg)
{
    ++recorder.reads16;
    recorder.last_reg = reg;
    return 0xC0DE;
}

static void rec_write16(M68KEmuContext *, UWORD reg, UWORD value)
{
    ++recorder.writes16;
    recorder.last_reg = reg;
    recorder.last_word = value;
}

static const M68KChipsetBus recording_bus =
{
    .name = "recorder",
    .start = rec_start,
    .read8 = rec_read8,
    .write8 = rec_write8,
    .read16 = rec_read16,
    .write16 = rec_write16,
    .clock = rec_clock,
    .close = rec_close,
    .ack = rec_ack,
    .enable = rec_enable,
    .cycles = nullptr,
    .idle = nullptr,
    .sleep_us = nullptr,
    .gfxbase = nullptr,
    .vblank = nullptr,
    .parked = TRUE
};

static void test_accepted(const char *setting)
{
    auto ctx = std::make_unique<M68KEmuContext>();

    chipset_setting = setting;
    setting_reads = 0;
    library_calls = 0;
    dos_error = 42;
    check("the request is accepted", m68k_chipset_select(ctx.get()) == 0);
    check("the variable is read once", setting_reads == 1);
    check("an accepted request preserves IoErr", dos_error == 42);
    check("the program has m68kemu's own chips",
          !ctx->chipset_bus && m68k_chipset_bus(ctx.get()) == &m68k_chipset_internal);
    check("no library is asked", library_calls == 0);
    expect_log("an accepted request is silent", "");
}

/* Any other name is one a library of chips may know. */
static void test_named(const char *setting, const char *name, LONG answer)
{
    auto ctx = std::make_unique<M68KEmuContext>();

    chipset_setting = setting;
    library_calls = 0;
    library_name.clear();
    library_answer = answer;
    dos_error = 42;
    check("the library's answer is the request's", m68k_chipset_select(ctx.get()) == answer);
    check("the library is asked once, for the name without its line end",
          library_calls == 1 && library_name == name);
    check("IoErr is preserved when the library has the chips, and only then",
          answer == 0 ? dos_error == 42 : dos_error == 123);
    expect_log("the library's side writes the lines", "");
}

static void test_refused(const char *setting, const char *message)
{
    auto ctx = std::make_unique<M68KEmuContext>();

    chipset_setting = setting;
    library_calls = 0;
    check("the request is refused", m68k_chipset_select(ctx.get()) == -1);
    check("a refused program gets no other chips", !ctx->chipset_bus);
    check("no library is asked", library_calls == 0);
    expect_log("the refusal names the value", message);
}

static void test_internal_default()
{
    auto ctx = std::make_unique<M68KEmuContext>();
    AROSMoira cpu(ctx.get());

    chipset_setting = nullptr;
    recorder = {};
    check("the table of m68kemu's own chips is complete",
          !std::strcmp(m68k_chipset_internal.name, "internal") && m68k_chipset_internal.start &&
          m68k_chipset_internal.read8 && m68k_chipset_internal.write8 &&
          m68k_chipset_internal.read16 && m68k_chipset_internal.write16 &&
          m68k_chipset_internal.clock && !m68k_chipset_internal.close &&
          m68k_chipset_internal.ack && m68k_chipset_internal.enable &&
          !m68k_chipset_internal.cycles && m68k_chipset_internal.parked);
    m68k_chipset_bus(ctx.get())->start(ctx.get());
    const UWORD dmacon = ctx->chipset.dmacon;
    check("start is that of m68kemu's own chips", dmacon == 0x03F0);
    cpu.write16(0xDFF096, 0x8002);
    check("a word write reaches m68kemu's own DMACON", ctx->chipset.dmacon == (dmacon | 0x0002));
    check("a word read answers from it", cpu.read16(0xDFF002) == (dmacon | 0x0002));
    cpu.write8(0xBFE201, 0x39);
    check("a byte write and read reach m68kemu's own CIA-A", cpu.read8(0xBFE201) == 0x39);
    m68k_chipset_close(ctx.get());
    check("nothing reached the other set", !recorder.starts && !recorder.clocks && !recorder.closes &&
          !recorder.reads8 && !recorder.writes8 && !recorder.reads16 && !recorder.writes16);
}

static void test_other_set()
{
    auto ctx = std::make_unique<M68KEmuContext>();
    AROSMoira cpu(ctx.get()), child(ctx.get());
    UBYTE ram[64] = {};
    ULONG value = 0;

    ctx->mem = ram;
    ctx->mem_size = sizeof(ram);
    chipset_setting = nullptr;
    m68k_chipset_start(ctx.get());      /* the dispatcher's own state, as before any set */
    const UWORD dmacon = ctx->chipset.dmacon;
    const UBYTE ddra = ctx->chipset.cia[0].ddra;
    recorder = {};
    ctx->chipset_bus = &recording_bus;
    check("the program's set is the one chosen", m68k_chipset_bus(ctx.get()) == &recording_bus);

    cpu.setPC0(0x1234);
    cpu.write16(0xDFF096, 0x8002);
    check("a custom word write goes to the chosen set",
          recorder.writes16 == 1 && recorder.last_reg == 0x096 && recorder.last_word == 0x8002);
    check("m68kemu's own DMACON is left alone", ctx->chipset.dmacon == dmacon);
    check("a custom word read comes from the chosen set",
          cpu.read16(0xDFF002) == 0xC0DE && recorder.reads16 == 1 && recorder.last_reg == 0x002);
    cpu.write8(0xBFE201, 0x39);
    check("a CIA byte write goes to the chosen set, with the address and the PC",
          recorder.writes8 == 1 && recorder.last_addr == 0xBFE201 && recorder.last_byte == 0x39 &&
          recorder.last_pc == 0x1234);
    check("m68kemu's own CIA-A is left alone", ctx->chipset.cia[0].ddra == ddra);
    check("a CIA byte read comes from the chosen set",
          cpu.read8(0xBFD100) == 0x5A && recorder.reads8 == 1 && recorder.last_addr == 0xBFD100);
    check("a custom byte read comes from the chosen set",
          cpu.read8(0xDFF007) == 0x5A && recorder.reads8 == 2 && recorder.last_addr == 0xDFF007);
    cpu.write8(0xDFF180, 0x0F);
    check("a custom byte write goes to the chosen set",
          recorder.writes8 == 2 && recorder.last_addr == 0xDFF180 && recorder.last_byte == 0x0F);

    check("an engine word write goes to the chosen set",
          M68KEmu_EngineWrite(ctx.get(), &child, 0xDFF09A, 2, 0xC020, 0x2000) == 0 &&
          recorder.writes16 == 2 && recorder.last_reg == 0x09A && recorder.last_word == 0xC020);
    check("an engine byte read comes from the chosen set",
          M68KEmu_EngineRead(ctx.get(), &child, 0xBFE001, 1, 0x2000, &value) == 0 &&
          value == 0x5A && recorder.reads8 == 3 && recorder.last_addr == 0xBFE001);

    cpu.write8(0x20, 0x16);
    check("ordinary RAM stays with m68kemu", cpu.read8(0x20) == 0x16 && ram[0x20] == 0x16 &&
          recorder.writes8 == 2 && recorder.reads8 == 3);

    m68k_chipset_poll_irq(ctx.get(), FALSE, 0);
    check("a poll without the clock leaves the chosen set alone", recorder.clocks == 0);
    m68k_chipset_poll_irq(ctx.get(), TRUE, 0);
    check("a poll with the clock brings the chosen set to the present", recorder.clocks == 1);
    check("the dispatcher still reads its own requests", ctx->chipset.intreq == 0);
    ctx->chipset.intena = INTF_INTEN | INTF_VERTB;
    ctx->chipset.intreq = INTF_VERTB;
    check("a request the set latched reaches the dispatcher",
          m68k_chipset_poll_irq(ctx.get(), TRUE, 0) == 3 && recorder.clocks == 2);
    ctx->chipset.intreq = 0;

    m68k_chipset_close(ctx.get());
    check("the end closes the chosen set once", recorder.closes == 1 && !ctx->chipset_bus);
    m68k_chipset_close(ctx.get());
    check("a second end does not close it again", recorder.closes == 1);
    check("the set was never started by a register access", recorder.starts == 0);
    expect_log("the calls are silent", "");
}

int main()
{
    test_accepted(nullptr);
    test_accepted("");
    test_accepted("internal");
    test_accepted("internal\n");
    test_accepted("internal \r\n");
    test_accepted(" \n");
    test_named("rigel", "rigel", 0);
    test_named("rigel \r\n", "rigel", 0);
    test_named("Internal", "Internal", -1);
    test_refused("internal-and-then-far-too-many-letters",
                 "M68KEMU_CHIPSET starts \"internal-and-then-far-too-many-\" and is too long; "
                 "the program is not run\n");
    test_internal_default();
    test_other_set();
    std::printf("%u/%u chipset selection checks passed\n", checks - failures, checks);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
