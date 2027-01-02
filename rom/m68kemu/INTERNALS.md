# m68kemu Internals

**Author:** Fabian Schmieder ([@metaneutrons](https://github.com/metaneutrons))

Deep technical reference for the m68kemu.library implementation. For an overview,
see [README.md](README.md). Every number below names the constant or table it
comes from; the source files are in `rom/m68kemu/`.

## Table of Contents

- [Memory Model](#memory-model)
- [CPU Integration](#cpu-integration)
- [Tasks and the Program Lock](#tasks-and-the-program-lock)
- [Semaphores, Ports and Messages](#semaphores-ports-and-messages)
- [Thunk System Details](#thunk-system-details)
- [Shadow Struct Engine](#shadow-struct-engine)
- [Shadow Struct Layouts](#shadow-struct-layouts)
- [68k Libraries and Relocations](#68k-libraries-and-relocations)
- [Device I/O Path](#device-io-path)
- [Custom Chip and CIA Emulation](#custom-chip-and-cia-emulation)
- [Thunk Generator Toolchain](#thunk-generator-toolchain)
- [Diagnostics](#diagnostics)
- [Test Infrastructure](#test-infrastructure)
- [Known Bugs and Limitations](#known-bugs-and-limitations)

## Memory Model

### Containment Buffer

`M68KEmu_CreateContext()` (`m68kemu_memory.c`) allocates a single 32 MB buffer
(`M68KEMU_MEM_SIZE`) with `AllocMem(MEMF_CLEAR | MEMF_31BIT)`. All m68k addresses
are byte offsets into this buffer:

```c
host_ptr = ctx->mem + m68k_addr;    // m68k → host (m68k_to_host)
m68k_addr = host_ptr - ctx->mem;    // host → m68k (host_to_m68k)
```

`m68k_to_host()` returns NULL for address 0 and for anything at or past
`mem_size`. `m68k_to_host_or_shadow()` resolves in three steps: a native BPTR
handle (see below), then the shadow registry, then containment.

### Bounds Checking of Guest Addresses

Guest addresses are 32-bit and arrive from program data, so every accessor in
`m68kemu_intern.h` checks the whole access before adding to the base pointer:

| Accessor | Behaviour |
|----------|-----------|
| `m68k_in_mem(ctx, addr, len)` | TRUE only if `addr != 0`, `addr < mem_size` and `len <= mem_size - addr`; used by the thunks before reading a structure of `len` bytes |
| `m68k_read16/32` | 0 when the 2 or 4 bytes do not fit inside `mem_size` |
| `m68k_write16/32` | dropped when they do not fit; while `ctx->low_guard` is set, writes below 0x400 are dropped and reported by `m68k_low_write_trap()`, except to 0x10, 0x28, 0x2C, 0x6C and, while the library's stubs are in low memory, 0x140–0x18F (the emulator's own cells) |
| `m68k_write32_raw` | the unguarded form, for the emulator's own writes to low memory |

The CPU side (`AROSMoira::read8/read16/write8/write16` in `m68kemu_moira.cpp`)
checks the same way and, under `low_guard`, drops program writes to addresses
below 8 and to the library's stubs (0x100–0x1BF). A program with a library's
chips (`ctx->stubs_in_rom`) owns all of low memory: its writes below 8 are made
too, and only those to the stubs, which are in the ROM area for it, are dropped
(see the memory map). The regression `test_memory_bounds` compiles these
functions verbatim (see [Test Infrastructure](#test-infrastructure)).

### Native BPTR Handles

A native BPTR or opaque native pointer is 64 bits wide and cannot travel through
a 32-bit register. `m68k_bptr_out()` hands the program an index instead:
`M68KEMU_HANDLE_BASE` (0x7F000000) + 4 × slot, from a table of
`M68KEMU_MAX_HANDLES` (1024) entries allocated on first use; the same native
value always maps to the same handle. `m68k_bptr_in()` translates back, and
treats values outside the handle range as m68k BPTRs into containment
(`MKBADDR(m68k_to_host(v << 2))`). The dispatcher applies the same rule to every
thunk result whose upper 32 bits are neither 0 nor all ones: a pointer into
containment becomes its m68k address, anything else a handle.

That test cannot tell a pointer from a number when native memory lies below
4 GB, as on raspi-aarch64, so a thunk whose native function returns a pointer
translates it itself with `m68k_native_out()`: a pointer into containment
becomes its m68k address, anything else a handle, at any address. The
generated thunks do so for every pointer the native function returns, except
a shadow copy, a BPTR and the functions of `returns_arg_pointer()`; the
hand-written ones for `RemHead`/`RemTail` of a native list, `AllocDosObject`
(except the `DOS_FIB`, `DOS_EXALLCONTROL` and `DOS_RDARGS` shadows),
`WaitPkt`, `CxBroker` and `CreateCxObj`.

### Address Map

The ranges below show the default 64 KB root stack. A larger requested root
stack lowers `stack_bottom` and the Fast region's end together.

```plain
0x000000 - 0x0003FF   Exception vectors (M68KEMU_VECTORS_SIZE)
  0x000004              AbsExecBase (put back before the next instruction if it changes,
                        except for a program with a library's chips, whose own
                        the first eight bytes are)
  0x000028              LINEA vector (M68K_VEC_LINEA) → RTE_ADDR
  0x000064 - 0x000078   Level 1-6 autovectors → M68KEMU_IRQ_STUB
  0x000100              RTE instruction (RTE_ADDR)
  0x000108              Supervisor trampoline: ADDQ.L #8,SP; JMP (A5) (SV_TRAMP_ADDR)
  0x000140 - 0x00014F   Interrupt stub (M68KEMU_IRQ_STUB, 16 bytes):
  0x000140                movem.l d0-d7/a0-a6,-(sp)
  0x000144                NOP, the host picks the first call (M68KEMU_IRQ_FIRST)
  0x000146                jsr (a5) (M68KEMU_IRQ_CALL)
  0x000148                NOP, the host picks the next call (M68KEMU_IRQ_RETURN)
  0x00014A                movem.l (sp)+,d0-d7/a0-a6; rte (M68KEMU_IRQ_EXIT)
  0x000180              addq.l #4,2(sp); rte (M68KEMU_SKIP4_STUB)
  0x000188              A-line $A0FF, the "unhandled exception" marker (M68KEMU_FAULT_STUB)
                        For a program with a library's chips (CHIPSET.md) the eight
                        lines from 0x000100 on are at 0xF81000 instead, same
                        offsets (M68KEMU_STUBS, ctx->stubs_in_rom), and
                        0x000100 - 0x0001BF is the program's like the vectors
                        around it
0x000400 - 0x0103FF   Library base region (M68KEMU_LIBBASE_REGION, M68KEMU_LIBBASE_SIZE 64 KB)
                        Each library: num_vectors × 6 bytes (A-line + 2×NOP) below its base
0x010400 - 0x1FFFFF   Heap, "chip memory" region (M68KEMU_HEAP_BASE .. M68KEMU_CHIP_END)
0x200000 - 0x1FEFFFF  Heap, "expansion fast memory" region (M68KEMU_CHIP_END .. stack_bottom)
  0xF80000 - 0xFFFFFF   Kickstart ROM area, left out of the Fast region (M68KEMU_ROM_BASE/SIZE)
    0xF81000 - 0xF810BF   The library's stubs for a program with a library's chips (M68KEMU_ROM_STUBS)
    0xF82000              The GfxBase of such a program, jump table first (M68KEMU_ROM_GFXBASE)
0x01FF0000 - 0x01FFFFFF Supervisor stack of the program (M68KEMU_STACK_SIZE 64 KB minimum, grows downward)
0x7F000000 + 4n       Native BPTR handles (M68KEMU_HANDLE_BASE)
0xFFDEAD00            Return address of the program (SENTINEL_ADDR), outside memory
0xFFDEAE00            Return address of a nested call (NEST_SENTINEL), outside memory
```

Exception vectors 2–47, except LINEA (10) and the level 3 autovector (27), point
at `M68KEMU_FAULT_STUB`. The ROM area holds a ROM header (`0x11144ef9`,
`0x00f80002`, `0x0000ffff`, exec's `lib_Version`/`lib_Revision`), the ROM size at
`M68KEMU_ROM_END - 20` and a copy of exec's `lib_IdString` at `ROM_BASE + 0x100`,
so programs that read the Kickstart version find one.

`M68KEmu_CreateContextWithStack()` reserves the requested root stack before
any HUNK or heap allocation. Sizes below `M68KEMU_STACK_SIZE` use that minimum;
other sizes round up to eight bytes, matching the heap's chunk alignment.
The size is checked before rounding and before native allocations. The stack
must leave the ROM and a terminal free chunk of at least
`M68KEMU_HEAP_MIN_SPLIT` bytes below it. `M68KEmu_CreateContext()` retains the
old minimum for callers without a request. The root task shadow publishes
these context bounds through `tc_SPLower` and `tc_SPUpper`.

`M68KEmu_Execute()` also allocates from the heap a 16 KB user stack (USP), an
8 KB interrupt stack (`irq_stack_top`), and, on first use by `M68KEmu_Call68k()`
without a 68k caller, a 32 KB callback stack (`cb_stack_top`).

### Heap Allocator

Two regions (`ctx->rgn[RGN_CHIP]`, `ctx->rgn[RGN_FAST]`), each with its own free
list and its own 68k `MemHeader` in the ExecBase `MemList` ("chip memory",
priority -10; "expansion fast memory", priority 0). The free lists are the
MemHeaders' chunk lists, so a program that walks `MemList` sees the real state;
`heap_publish()` updates `mh_First`/`mh_Free` after every operation.

- **Free block**: an Amiga `MemChunk` (`FB_NEXT` 0, `FB_SIZE` 4)
- **Allocated block**: 8-byte header (`M68KEMU_HEAP_HDR`) holding the size
- **Alignment**: `MEM_BLOCKSIZE` (8 bytes) for chunks and ordinary allocations
- **Strategy**: The heap splits the first chunk that fits if at least
  `M68KEMU_HEAP_MIN_SPLIT` (16) bytes would remain. With `ctx->chips` set,
  Chip RAM comes from the low end unless `MEMF_REVERSE` selects the high end.
  Fast RAM and programs with internal chips always use the high end.
- **Requirements**: `MEMF_CHIP` allocates from the Chip region only, `MEMF_FAST`
  from the Fast region only, anything else tries Fast first, then Chip;
  `MEMF_CLEAR` is honoured
- **Free**: Internal callers use `M68KEmu_HeapFree()` to return a whole block.
  It ignores addresses outside the heap or in the ROM area, blocks with a bad
  header and blocks already on the free list. It inserts chunks in address
  order and coalesces in both directions.
- **Program FreeMem**: `M68KEmu_HeapFreeMem()` rounds the length up to eight
  bytes. At the original address, zero or a length covering the request frees
  the whole block including padding. A partial free must start on an eight-byte
  boundary and stay within one unpinned allocation. A tail shortens the block.
  A head or middle free uses its last eight bytes for the surviving right
  block's header, so an eight-byte middle free leaves no space on the free list.
  An eight-byte free chunk holds a complete `MemChunk` and can coalesce later.
- **Pins**: `m68k_heap_pin()` keeps the one live block that holds a span
  allocated while native code writes there and an interrupt handler of the
  program can run. A free of that block is remembered and carried out by the
  last `m68k_heap_unpin()`. A free that only touches it is ignored. The pin
  covers the allocation as a whole. It does not follow parts that a program
  hands out of the block itself with its own `MemHeader`, `Allocate()` and
  `Deallocate()`: a part reused during the write is overwritten
- **AvailMem**: `M68KEmu_HeapAvail()` handles `MEMF_CHIP`, `MEMF_FAST`,
  `MEMF_TOTAL` and `MEMF_LARGEST`
- **AllocAbs**: `M68KEmu_HeapAllocAbs()` carves an aligned block spanning a fixed
  address and its requested bytes, then returns that exact address
- **Allocate/Deallocate**: `thunk_exec_Allocate_m`/`thunk_exec_Deallocate_m`
  work on a `MemHeader` in the program's memory
- **Pools**: `CreatePool` returns a 12-byte header in containment
  (`requirements, 'POOL', first`); every `AllocPooled` block carries a 16-byte
  header (`POOL_HDR`) linking it into the pool, so `DeletePool` frees them all

### Limits

| Resource | Limit | Constant / location |
|----------|-------|---------------------|
| Containment memory | 32 MB | `M68KEMU_MEM_SIZE` |
| Root program stack | Requested size, 64 KB minimum | `M68KEMU_STACK_SIZE` |
| Chip RAM region | 0x010400–0x1FFFFF | `M68KEMU_CHIP_END` |
| Library bases | 64 | `M68KEMU_MAX_LIBS` |
| LVOs per library | 512 | `M68KEMU_MAX_LVO` |
| Shadow entries | 1024 | `M68KEMU_MAX_SHADOWS` |
| Native BPTR handles | 1024 | `M68KEMU_MAX_HANDLES` |
| Tasks in the fixed table | 32, further ones on `more_tasks` | `M68KEMU_MAX_TASKS` |
| Nested 68k calls per task | 8 | `M68KEMU_MAX_NEST` |
| Methods in flight per task | 16 | `M68KTaskState.msgstack` |
| Gadget map | 256 | `M68KEMU_MAX_GADGETS` |
| Menu/MenuItem map | 512 | `M68KEMU_MAX_MENUITEMS` |
| Live `CreateMenusA` results, including item chains | 32 | `M68KEMU_MAX_GTMENUS` |
| IORequests | 64 | `M68KEMU_MAX_IOREQS` |
| BOOPSI objects / classes / lists | 512 / 64 / 64 | `M68KEMU_MAX_BOBJS`, `M68KEMU_MAX_BCLASSES`, `M68KEMU_MAX_BLISTS` |
| Class libraries | 32 | `M68KEMU_MAX_CLIBS` |
| Classes written in 68k code | 1024 (32 blocks of 32, the first in the context) | `M68KEMU_CLASS_BLOCK`, `M68KEMU_CLASS_BLOCKS` |
| Registered 68k libraries | Grows on demand up to 65535 records | `ctx->m68klibs` |
| Public 68k semaphores | 16 | `ctx->pubsems` |
| Native processes started from seglists | 8 | `ctx->native_procs` |
| ReadArgs result blocks | 16 | `M68KEMU_MAX_RDARGS` |
| Pattern-match anchors / FIBs | 16 / 16 | `ctx->anchors`, `ctx->fibs` |
| File notifications | 64 | `ctx->notify` |
| Icons in 68k layout | 64 | `ctx->icons` |
| Grown windows | 32 | `M68KEMU_MAX_GROWN` |
| Tracked graphics pens | 256 | `M68KEMU_MAX_PENS` |
| Hunks per file | 100 | `M68KEmu_LoadHunksFromMemory()` |
| PC history / library call history | 512 / 2048 | `ctx->pc_ring`, `ctx->callring` |

## CPU Integration

### Moira Subclass

`AROSMoira` (`m68kemu_moira.cpp`) extends `moira::Moira` with:

- **Memory callbacks**: `read8/read16/write8/write16` intercept the CIA range,
  the custom chip range (`CUSTOM_BASE` $DFF000, `CUSTOM_MASK` $FFF000), the two
  sentinel addresses and out-of-bounds accesses; `write8/write16` also call
  `m68k_planar_touch()` while a program screen has bitplanes in containment
- **`read16OnReset` / `read16Dasm`**: plain bounds-checked reads. Once a
  program that owns low memory runs, `read16OnReset` answers 0 for addresses
  0–7: the reset of a CPU made for a callback or a task does not start from
  what the program keeps there, and its maker sets every register anyway
- **Exception dispatch**: `willExecute()` handles LINEA (thunk dispatch) and the
  other exceptions (below)
- After `DIVU.W` or `DIVS.W`, `executeInsn()` clears C and, if V is clear,
  sets Z for a zero quotient and takes N from bit 15 of the destination.
  `DIVS.W` of the most negative dividend by -1 becomes an overflow with
  the register as it was. X and every other result keep the core's
  values. `willExecute()` and `willInterrupt()` cancel the correction on
  exception or interrupt entry, including division by zero (vector 5).
- **`didChangeCACR`**: keeps only bits 31 and 15 of CACR, as a 68040 does
- **Halt handler**: `cpuDidHalt()` calls `m68k_program_stop(ctx, TRUE)`

The CPU model is `Model::M68LC040` for every CPU the emulator creates: Moira
executes no FPU instructions, so F-line instructions trap as on an LC040 and a
program's own FPU emulator can take them. With an engine that has the FPU
profile (The Optional Engine, below), the engine executes them instead and
only the instructions it declines trap. Once root CPU selection
is final, `M68KEmu_Execute()` sets `AttnFlags` once for the program.
The active FPU profile gives `M68K_ATTNFLAGS_040FPU` (0x007F, 68010 through
68040 plus `AFF_68881`, `AFF_68882` and `AFF_FPU40`). The interpreter and
BASE alone give `M68K_ATTNFLAGS_LC040` (0x000F).

### Run Loop

```plain
M68KEmu_Execute(ctx):
  1. Start the watchdog if M68KEMU_TRACE is set; m68k_ts_main() makes this task tasks[0]
  2. Construct AROSMoira on the stack, model M68LC040
  3. Write stack_top → vector 0, entry_point → vector 4; cpu.reset()
  4. Restore AbsExecBase at address 4; clear the interrupt mask in SR
  5. Allocate a 16 KB user stack and set USP
  6. Plant RTE at 0x100, the Supervisor trampoline at 0x108, LINEA vector → 0x100
     (at M68KEMU_STUBS: 0xF81000 and 0xF81008 with a library's chips)
  7. Push SENTINEL_ADDR as the program's return address
  8. A0 = argptr, D0 = argsize, A6 = m68k SysBase
  9. Plant the SKIP4 (0x180) and FAULT (0x188) stubs, point vectors 2–47
     (except 10) at the FAULT stub, then plant the interrupt stub (0x140) and
     point the level 1–6 autovectors (25–30) at it; allocate the 8 KB interrupt stack
  10. running = TRUE, low_guard = TRUE, m68k_gil_obtain(); attach engine if
      selected; set AttnFlags; if still running, bind the main Process with m68k_process_of()
      if its shadow exists and the running task is a Process, then use
      m68k_wbstartup_queue() to put wb_startup on pr_MsgPort (after all host
      setup DOS calls such as watchdog and chipset settings have finished)
  11. while (ctx->running):
        record PC in pc_ring[512]
        raise the vertical blank (level 3) when due and not Disable()d
        put AbsExecBase back if it was overwritten, unless the program owns
          low memory (ctx->stubs_in_rom)
        stop with a message if PC is outside memory
        cpu.execute()
        every 65536 instructions (1024 with input handlers): m68k_gil_yield()
  12. exit_code = D0; m68k_chipset_irq_task_drop();
      m68k_ibase_task_end(); m68k_input_task_end(); m68k_ts_drop();
      m68k_gil_release(); stop the watchdog
```

`setup_and_execute()` in `m68kemu_run.c` runs this either inline (`stackSize ==
0`) or in a child process created with `CreateNewProc(NP_Synchronous)`, named
"m68kemu", inheriting Input/Output, current directory, `PROGDIR:` (RunFile) and
the caller's CLI status. `stackSize` retains that launch-mode choice and is
also forwarded to context creation to reserve the root 68k stack before
loading code. The native process stack and the separately allocated user,
interrupt, callback and child stacks are unchanged.

### Other CPUs

- `M68KEmu_RunTask()` runs a process the program created on a CPU of its own
  (heap-allocated `AROSMoira`), returning to `NEST_SENTINEL`, yielding the
  program lock every 65536 instructions, until its code returns, `Exit()` is
  called or the program faults.
- `M68KEmu_Call68k()` calls 68k code from native code (hooks, BOOPSI
  dispatchers, the library-init tail of a 68k library). Each task keeps one CPU
  per nesting level (`nest_cpu[M68KEMU_MAX_NEST]`), made once; the code runs on a
  stack 256 bytes below the calling CPU's SP, or on the callback stack when there
  is no 68k caller, with D0–D7/A0–A6 from `regs[15]` and D0 as the result.
- `M68KEmu_StopCpu()` implements dos `Exit()`: a nested CPU finishes, the main
  CPU stops the program.

### The Optional Engine

`M68KEMU_CPU` can put an engine under the interpreter: a separate library that
implements the interface of `m68kemu_engine.h`, which `ENGINE.md` specifies.
`m68kemu_engine.c` names the library it looks for (`m68kjit.library`) and
has the selection, the engine's map of the program's memory and the end; the
slice is in `m68kemu_moira.cpp`. Without the variable none of it runs.

Only standalone aarch64, riscv64 and x86_64 builds install `ENVARC:M68KEMU_CPU`
containing `auto` alongside `m68kjit.library`. Setting `M68KEMU_CPU` to
`interpreter` selects the interpreter.

- **Selection** (`m68k_engine_select()`, called by `RunHunk` and `RunFile` before
  the loader, local variable first, then global): unset or empty is the
  interpreter and nothing else, the caller's `IoErr()` included; `interpreter`
  says so in a line; `jit` is the engine, or the call returns -1 with
  `ERROR_INVALID_RESIDENT_LIBRARY` and a line, before any 68k instruction;
  `auto` is the engine when the library opens and takes the program, the
  interpreter otherwise, with the reason in the line; anything else, or a value
  of 31 characters or more, is -1. The engine's domain is made with the
  MC68040 FPU profile when the engine offers it (`ENGINE.md`, section 2),
  otherwise with the base profile, and with the delivery of the enabled
  arithmetic FPU exceptions (interface 1.2) when the engine offers that
  too.
- **Every CPU stays an `AROSMoira`.** It keeps the registers the thunks use and
  takes every exception, interrupt and library call. With the engine it also has
  an engine CPU (`eng_cpu`), made by the task that holds the program lock. Child
  tasks (`M68KEmu_RunTask()`) and callbacks (`call68k()`) attach their engine
  CPU lazily on their first engine slice or FPU instruction rather than at
  entry. Ordinary integer callbacks and child startup can run on the
  interpreter while another task is blocked inside an engine MMIO write.
  A callback keeps a pointer to its suspended caller on the same task's stack
  only for the duration of `call68k()` (cleared on return or fault), and walks
  past intermediate callbacks whose FP state has yet to be set up. A same-task
  caller with no engine CPU has reset FP state. Its callback starts with a
  fresh engine CPU and a null frame, replacing any engine CPU in the reused
  slot. A callback without a same-task caller keeps any engine CPU in its
  slot and imports an all-zero register bank and controls.
  A failed optional create is retried once when an FPU instruction needs it.
- **The slice** (`AROSMoira::engSlice()`), tried by the three loops before
  `execute()`: only when nothing is pending in the core (`flags == 0`), no
  interrupt level is asserted or raised and not yet taken, SR is supervisor
  without trace and master bit, the PC is even, at or above 0x1000 and inside
  memory, and the task holds the program lock. D0-D7, A0-A7, SR and PC go to the
  engine, it runs with a budget of 1024 instructions, and they come back. The PC
  comes back through `read16()`, so a return to a sentinel ends the loop as
  without the engine.
- **What the engine does not execute is the interpreter's**: an A-line opcode
  (a library call, through `willExecute` with its frame and RTE), an instruction
  the engine declines, one that raises an exception, a fetch outside memory. So
  `Supervisor()`, ordinary RTE, MOVEC, the 68040 cache instructions, PFLUSH, PTEST and
  the interrupts are the code of this chapter, unchanged.
  The exception: with the FPU profile, a taken `FTRAPcc` (vector 7, format
  2 frame) or BSUN (vector 48, format 0 frame) that the engine reports is
  entered by `engFPUException()` before `engSlice()` prefetches from the
  stopped PC, without running the instruction again.
  With the 1.2 delivery so are vectors 49 to 54: format 3 after a move out
  (the PC after it, the address written), format 0 for an exception the
  engine held from an earlier instruction (this instruction, not run).
  Without it they stop the program. `engDeliverFPU()` builds the frame for
  all of them as the 68040 does. `engEnterHandler()` uses the existing
  `vectorSlot()` lookup described below. An unset vector goes to the
  fault stub, where eligible vectors can enter `tc_TrapCode`. An odd vector
  handler address stops the program.
- **The Line-F step** (`engFallback()`): when the interpreter's Line-F
  entry reaches the host, the engine's `fpu_step` can complete the
  instruction or report an enabled arithmetic exception. The host then
  takes the Line-F entry back.
  The engine also completes its software FPU operations at this
  boundary, including `FSCALE`, `FGETEXP`, `FGETMAN`, `FMOD` and `FREM`.
  The step also completes `FETOX`, `FETOXM1`, `FTENTOX`, `FLOGN`,
  `FLOG10` and `FLOGNP1` with the same FPCR controls as `run()`.
  The same holds for the trigonometric, inverse and hyperbolic
  instructions. `FSINCOS` stores cosine before sine when it writes
  results and takes its condition codes from sine.
  `FGETEXP` and `FGETMAN` return exact extended results without setting
  INEX2.
  `FMOD` and `FREM` update the FPSR quotient byte, clearing it for an
  invalid operation or NaN propagation, as described in `ENGINE.md`.
  `FSCALE`, `FMOD` and `FREM` leave nonzero single- and double-precision
  denormal results normalized in the register. A finite `FSCALE` factor
  leaves an infinite destination with a zero significand.
  A step that reports one of vectors 49 to 54 is delivered by
  `engDeliverFPU()` after that, through the existing handler lookup.
  For format 0 nothing ran, so
  `runGuestInstructions()` counts no instruction.
  The interpreter's RTE takes a format 3 frame as a format error; inside
  this fallback, in a domain made with the 1.2 delivery
  (`ctx->eng_caps`), `engRTEFormat3()` notices it, the entry is taken back
  in the same way and `engReturnFormat3()` returns from the 12-byte
  frame. A task handler first drops the vector longword with
  `addq.l #4,sp` so RTE sees the CPU frame at SP.
  The fallback uses the existing `vectorSlot()` and
  `pokeVectorSlot()` helpers to borrow and restore slot 11 for Line-F or
  slot 14 for the format error. The writer reaches slots at VBR 0 under
  the low-memory guard and retains the protection for the reset cells
  and library stubs described below. A refused borrow leaves the format
  error in place or stops the program after a Line-F step.
  A program whose supervisor stack overlaps its vector table is not
  supported: the temporary 8-byte frame can overwrite the Line-F or
  format error vector before the interpreter reads it.
  A held exception stays in the engine CPU of the task, so it survives
  slices, interrupts, the change between slice and step, and nested
  callbacks; a callback and a child start with none.
- **Memory**: the engine reads and writes the containment buffer itself except
  in the ranges of its map, where it calls `M68KEmu_EngineRead()` and
  `M68KEmu_EngineWrite()`, which call `read8/read16/write8/write16` of that CPU:
  the first page (writes), the CIA and custom chip pages (reads and writes) and
  the bitplanes of a mirrored screen (writes; `m68k_engine_map()` follows the
  range). When an instruction that stores into a range routed for both reads
  and writes (CIA and custom chips, including ignored custom writes, CIA-page
  backing writes, and partial transfers overlapping such a range) completes
  without aborting, the engine slice ends at that instruction's boundary; a
  trapping FPU move-out delivers its synchronous FPU exception first, and
  otherwise the outer loop calls `pollChipsetIRQ()` before the next
  instruction runs. Direct RAM writes, write-only host ranges (first page and
  bitplanes), and transfers wholly outside memory do not request this stop.
- **Changed code**: `m68k_engine_invalidate()` after the loaders have written, when
  a library base or a stub is written, at exec `CacheClearU`, `CacheClearE` and
  `CacheControl`, and at CINV and CPUSH. Stores into code that already ran,
  without one of those, take effect at the next block lookup in `m68kjit`.
  A store to a translated word makes the current instruction the last
  in its block. Lookup resumes at its continuation, so a change later
  in the block takes effect on the same pass.
  Each run also checks for changes since the last run as it enters each
  block for the first time (ENGINE.md, section 8).
- **Concurrent engine busy wait**: both `ops->run()` and `ops->fpu_step()` are
  bracketed by `engEnter()`/`engLeave()` (`ctx->eng_active`, `ctx->eng_caller`).
  When a host MMIO write drops `ctx->gil` (Paula audio I/O), another task may
  run integer instructions on the interpreter; before calling into the engine
  (`cpu_create`, `fpu_get_state`, `fpu_set_state`, `fpu_step`) or entering a
  `Forbid()`/`Disable()` scope, that task waits on `ctx->eng_waiters`
  (`m68k_eng_wait_idle()`, releasing the full lock depth around
  `Wait(SIGF_M68KEMU)`). `m68k_gil_obtain()` waits before restoring a saved
  `Forbid()`/`Disable()` scope for a live task other than `ctx->eng_caller`.
  `engLeave()` clears `eng_active`/`eng_caller`, drains `eng_retired`, flushes
  `eng_invalidate_pending`, moves `eng_waiters` onto the lock queue, and sets
  `ctx->eng_yield_needed` if it moved any. The main and process loops check it
  so the caller yields at its next boundary where it may yield. A callback,
  `Forbid()`, `Disable()`, an interrupt the task serves, or a nested hold of
  the lock can delay that boundary. The waiters then get the lock in arrival
  order behind any task already queued, and the caller queues behind all of
  them. `engLeave()` also wakes chipset waiters if an interrupt was held
  back. Each interrupt level
  in service records the task that serves it (`irq[level].owner`), so a
  handler that waits does not keep another task from yielding or from
  dropping the lock across audio I/O.
  Remote removal moves a stopped AddTask runner from the engine waiter list
  to the program lock queue so it can unwind while the engine is busy.
  Stopped waiters join the queue in removal order. The remover waits with its
  saved nesting suspended until the final restore. Host read and write return
  1 when they see the stop, including after a host wait releases the lock.
  The slice and FPU wrappers discard the backend result if the runner has stopped.
- **Failure**: an engine `run()` that fails or ends with a fault stops the
  program (`m68k_program_stop(ctx, TRUE)`) with a diagnostic. The enclosing run
  returns 20 for an engine fault. A failed `run()` has no backend exit detail.
- **The end**: each runner destroys its `AROSMoira` before dropping task state.
  If another engine call is active, the backend CPU goes onto `eng_retired`
  for destruction at `engLeave()`. `M68KEmu_DestroyContext()` destroys the engine's
  domain after the last CPU and before the memory is freed, then closes the
  library.
- **Lines**: with the variable set, one line says what runs the program; after
  a run on the engine one more gives the engine's counters and the number of
  instructions the interpreter ran. `m68k_engine_note()` records both as
  Information in `log.resource` through `m68k_log_info()`.

### Termination

- **Sentinel**: an RTS to `SENTINEL_ADDR` makes `read16()` return the STOP opcode
  (`M68K_OP_STOP` 0x4E72) and clear `ctx->running`; `NEST_SENTINEL` does the same
  for a nested CPU (`nested_done`)
- **Fault**: `m68k_program_stop(ctx, TRUE)` on HALT, on an unhandled exception,
  on a jump outside memory, or on `dos Exit()` with `fault = FALSE`; a faulted
  program takes its child processes with it (`ctx->faulted`)

### A-Line Dispatch (willExecute, LINEA)

1. The LINEA slot is `vectorSlot(10)`, where the core reads it. When dispatch is
   done it is borrowed for `RTE_ADDR`, or `SV_TRAMP_ADDR` after `Supervisor()`:
   the value there is saved and put back as soon as the core has jumped through
   the vector (`didJumpToVector()`). Nothing is written when the slot already
   holds that address. A slot on the stubs (0x100–0x1BF in low memory) is not borrowed, and
   a slot inside the supervisor stack is not supported
2. If PC0 is `M68KEMU_FAULT_STUB`: log "unhandled exception N at PC", dump
   registers and the last instructions when tracing, stop the program
3. Scan `ctx->libs[]` for the jump table containing PC; LVO = `lib->m68k_addr - pc`
4. `m68k_layer_answer_call()` ends this task's answer to a depth call, unless an
   interrupt of the program makes the call (see Depth calls).
   `m68k_sync_windowptr()` copies the program's `pr_WindowPtr` to the native process
   unless this task has a file packet out. In that case `packetWaitAllows()`
   checks the call before either table, including calls to saved original entries.
5. Search the manual table (`lib->thunks[]`), then the generated one
   (`lib->gen_thunks[]`); the first entry with that LVO and a non-NULL function wins
6. Pop the JSR return address, record `ts->cur_cpu`, call the thunk, record the
   call in `callring` when `M68KEMU_TRACE=end`
7. If `ts->sv_redirect` is set: `dispatchSupervisor()` (below) instead of returning
8. Translate a 64-bit result (containment pointer → address, else handle); for a
   generated thunk in `returns_arg_pointer()` (FGets, FilePart, PathPart, IDtoStr,
   NextPubScreen, BumpRevision) a pointer into containment becomes its address
9. If a manual thunk sets `ts->tail_pc`, push the return address and continue at
    `tail_pc` with `tail_d0/tail_a0/tail_a6` (68k library init, character hooks),
    leaving the result and condition codes to that 68k code
10. Otherwise `setThunkResult()` sets D0 for a manual or generated thunk and
    saves the flags of `TST.L D0` on this CPU. N is bit 31, Z means all 32 bits
    are zero, V and C are clear. If `ts->ccr_valid` is set, use the thunk's
    `ts->ccr_val` for NZVC instead and clear `ccr_valid`. X is unchanged in both cases
11. Set PC0/PC for the return through RTE. Moira sampled SR before `willExecute()`,
    so `didExecute()` replaces only NZVC in the stacked SR once the frame exists.
    RTE restores that SR and the return PC
12. Unimplemented LVO: pop the return address, D0 = 0, `m68k_log()` reports
    "`<lib>` function -N is not supported yet"

Both the interpreter and the JIT use this dispatch. The input callback CPU
uses `inputThunk()` for `Signal()` and the same result rule without a task state.
A disk library or a 68k replacement installed by `SetFunction()` returns its
own flags. A call to a displaced native entry still gets the native result flags.
An LVO that reaches lookup without a matching thunk returns 0 by the same rule.

Outside the fault stub, jump tables and saved thunk entries, Moira stacks
the opcode PC in a format 0 frame and follows the program's vector 10 at
`(VBR & ~1) + 0x28`. A handler can add 2 to the PC at 2(SP) before RTE to
skip the word. For zero or the startup RTE address, the bridge borrows the
slot for `M68KEMU_FAULT_STUB` and restores it on entry. The stub reports
exception 10 at the opcode and stops the program. The separate input
callback CPU still rejects an unrecognized A-line instruction.

### Other Exceptions (willExecute, non-LINEA)

The vector is read where the core reads it, `vectorSlot()`: VBR with bit 0
clear, base 0 on a 68000 (programs may install their own table).

- In supervisor mode, a program using **68040 MMU MOVEC** reads back what it wrote
  to TC, ITT0/1, DTT0/1, MMUSR, URP and SRP. Enable and reserved bits read 0.
  CPU reset clears the registers. In user mode, MOVEC raises a privilege violation.
  The core runs its own MOVEC with the USP selector, and the wrapper restores USP
  and the prefetched extension if an exception or interrupt is taken instead.
- The emulator skips **MOVEC with an unsupported selector** if the program has no
  illegal instruction handler. A skipped read returns 0.
- **PFLUSH and PTEST** do nothing in supervisor mode. PTEST preserves MMUSR.
  In user mode, both raise a privilege violation.
- **CINV and CPUSH** of a line, a page or all take no exception in supervisor
  mode, whatever the program has in its Line-F vector: they drop an engine's
  translations and take the time of a NOP. In user mode, or without a scope,
  they take the Line-F entry below.
- **LINEF**: `emulate040()` executes the CINV and CPUSH that reach it as no-ops and MOVE16 as a
  16-byte copy (both the `(Ax)+,(Ay)+` and the absolute forms); other F-line
  instructions go to the program's handler, or to the fault stub. The fault
  stub is used even if an earlier emulated instruction left vector 11 pointing
  at the return stub
- For other exceptions, the bridge attempts to fill an unset vector slot
  with `M68KEMU_FAULT_STUB`. The task trap dispatch below can handle or report
  the exception at entry. Other unhandled exceptions report when the stub executes.

These stub writes (`pokeVectorSlot()`) are the emulator's own: they reach a
program's table below 0x400 while `ctx->low_guard` is set. They never touch 0–7
or the stubs (`M68KEMU_STUBS`, 0x100–0x1BF unless they are in the ROM area);
such a write is dropped and reported by `m68k_low_write_trap()`.

### The Task's Trap Code (tc_TrapCode)

When an exception reaches `M68KEMU_FAULT_STUB`, `didJumpToVector()` and the
engine's `engEnterHandler()` can enter the running task's `tc_TrapCode`.
The engine also resolves a zero vector to the stub. `m68k_task_shadow()`
finds the existing Task shadow without refreshing fields or allocating.
The handler runs in supervisor mode with the vector number pushed as a
longword above the CPU exception frame. Eligible vectors are 2 to 9, 11,
14 and 32 to 54. The core does not raise bus or address errors (2 and 3).
Vectors 49 to 54 are delivered by the engine with the 1.2 delivery capability.
Line-A (10) still dispatches thunks, and 25 to 30 are chipset autovectors.

The handler must be even, and both prefetch words must fit in program
memory outside the CIA and custom-chip pages. The bridge checks the
supervisor SP before stacking the frame. It checks room for the delivered
format (8 bytes for format 0, 12 for formats 2 and 3), the four-byte vector
and the saved stub's eight-byte Line-A frame. The full span must fit in
program memory outside the device pages and pass the program write guard. If the original SP is
inside the task's declared stack, including a child's own stack, this
span must stay at or above `tc_SPLower`. A program whose supervisor SP
was already outside the declared bounds can use a private stack,
subject to the same memory checks.

When an exception going to the stub has insufficient stack space, the
interpreter drops its frame writes and the engine skips its frame. The
bridge reports the fault directly for a live runner without stacking
another Line-A frame.
For eligible vectors other than Line-F, dispatch reports the recorded
exception and PC when there is no usable task handler, including the
default stub or a missing Task shadow. It reports with the CPU frame in
place and no vector longword pushed, before the fault stub executes.
A stopped AddTask runner can finish exception entry for an instruction already
in progress. The bridge suppresses its exception fault report and the CPU
loop leaves before executing the handler or fault stub.

While a temporary Line-F entry is pending for an engine step, the
bridge skips task-trap dispatch so it can unwind that entry. If the
bridge cannot borrow the vector slot after a completed step, the program
stops.
When the frame fits and leaves the vector slot intact, an unconsumed
Line-F with no task handler or the default task handler reports from
the stub with its original frame.
This path needs room for the original Line-F frame and the stub's
Line-A frame. Only entry to a task handler adds the vector longword.

An overlapping Line-F frame can overwrite a relocated vector slot
before the CPU reads it. If the slot becomes the faulting PC, the CPU
retries the instruction and the next Line-F skips the stack-room check
because the slot now holds a program vector.

Preflight reads the slot through `vectorSlot()`. If a relocated zero slot
overlaps reserved low memory, `pokeVectorSlot()` cannot restore the stub.
The interpreter can then jump to address 0 and bypass the task handler.

The root Process and Task or Process shadows allocated by the bridge
start with the fault stub in `tc_TrapCode`. ExecBase starts with the same
address in `TaskTrapCode`. `AddTask()` copies its current value if the program
leaves `tc_TrapCode` zero. A nonzero value is kept at creation and checked at
dispatch. A handler can chain to the saved default to reach
the fault report. The space reserved at entry covers an immediate chain.
A handler that uses stack of its own can still push the stub's Line-A
frame below the floor if it chains without restoring SP. Nested
callbacks use their calling task's shadow. Input callbacks have no task
state: an exception there fails the callback and enters no task handler.

A program starts in supervisor mode. If it switches to user mode, the
exception frame goes on the supervisor stack and the saved SR records
user mode.

### Supervisor() Support

`thunk_exec_Supervisor` stores the user function address in `ts->sv_redirect`.
After the thunk returns, `willExecute` calls `dispatchSupervisor(ret_addr)`:

1. Pushes a 68020-format frame (vector offset 0, return PC, SR = the caller's
   current SR) onto the stack; the program already runs in supervisor mode from
   reset, so an RTE into user mode would hand it the user stack pointer
2. Has the LINEA slot borrowed for `SV_TRAMP_ADDR` instead of `RTE_ADDR`
3. Sets PC0/PC to the user function, so Moira's own frame lands on the
   trampoline, which skips it (`ADDQ.L #8,SP`) and does `JMP (A5)`
4. The user function (typically `MOVE.W SR,D0; RTE`) returns through the
   manually pushed frame to the caller

`SuperState()` answers with the current stack pointer and `UserState()` does
nothing, for the same reason. `StackSwap()` exchanges SP with `stk_Pointer`.

`SetSR()` answers the caller's SR and returns with the interrupt mask and the
condition codes changed as its mask says. The caller's SR is the one Moira
stacks for the library call, so the thunk hands the new value to the CPU
(`M68KEmu_ExecSetSR()`), which writes it into that frame once it is on the
stack (`didExecute()`); the frame then keeps the caller's condition codes
where the mask leaves them, and not those of the call's result. The
supervisor and trace bits are not taken: the program stays in supervisor
state and is not traced.

### Exec Interrupts

`SetIntVector()` records one handler per Paula source and `AddIntServer()`
inserts a server, by priority, in the chain of its source
(`m68k_chipset_set_int_vector()`, `m68k_chipset_add_int_server()`); CIA
resource vectors hang off the PORTS and EXTER chains. `vbl_clock()` opens
`timer.device` (`UNIT_ECLOCK`) on first use and starts a 50 Hz grid at that
64-bit E clock reading. `m68k_vbl_due()` returns true on the first poll
at or after a boundary. A late poll advances to the last boundary crossed,
keeping the fractional E tick. `poll_vblank()` latches VERTB in INTREQ
once even if several periods elapsed. For an eligible VERTB server or
vector, `m68k_chipset_wait_us()` uses the same next boundary, rounding
the remaining E ticks up to microseconds.

The run loop advances the chipset clocks every 1024
instructions and checks the interrupt level before every instruction:
`m68k_chipset_poll_irq()` raises the IPL of the highest pending and
enabled level, excluding requests held for retry and levels at or below
one already in service (`irq_active`). A poll that reports no level also clears the CPU's previous
sample. When the CPU takes the autovector, `didJumpToVector()` asks
`m68k_chipset_irq_vector()` where to go: a guest vector stays in control; at
the stub, a level already in service or with nothing pending returns through
the RTE at `M68KEMU_RTE_ADDR`, and
a pending PORTS, COPER, VERTB or EXTER request with no handler is an empty
server chain, acknowledged before the same RTE. An unhandled SOFTINT also
gets acknowledged there. An audio request with no vector is acknowledged and
its `INTENA` bit cleared, as `audio.device` does on Amiga hardware for a
channel without a write. A program can therefore restore an empty vector
before it masks the source. Other unhandled vector sources go to the FAULT
stub. Otherwise the stub runs.

A program's handler can jump to the Exec vector it saved. At IRQ_FIRST,
if no dispatch is active for the level in SR, `m68k_chipset_irq_chain()`
applies the same rules as direct entry through the vector. Where direct
entry would return through `M68KEMU_RTE_ADDR`, the stub uses IRQ_EXIT to
restore the registers it has already saved.

During a dispatch, at IRQ_FIRST and IRQ_RETURN `stepChipsetIRQ()` asks
`m68k_chipset_irq_next()` for the next
call and loads D1 = the pending request mask, A0 = $DFF000, A1 = `is_Data`,
A5 = `is_Code`, A6 = SysBase before `jsr (a5)`. As in Exec, a server returning
with the Z flag clear ends its chain. The dispatcher acknowledges a chain
at the end. A `SetIntVector()` handler sees its bit set in `INTREQR` and
clears it by writing `INTREQ`. If it clears other channels too, the dispatcher
skips their sole handlers. Clearing a bit also cancels its retry. The
stub jumps to IRQ_EXIT when no call is left or when another task owns the
level in service. A task parked in a native `Wait()` runs handlers and
chains on a nested CPU (`M68KEmu_ServiceWaitIRQs()`).
`m68k_chipset_wait_irq()` starts a pass and `m68k_chipset_wait_irq_next()`
selects further requests in that pass. A sole handler that leaves its
request set gets a positive retry delay in a native wait. A different
deliverable request still gives an immediate deadline. The waiter checks
level 3 ownership again after polling audio, which can release the program
lock. ExecBase's
`VBlankFrequency` and `PowerSupplyFrequency` read 50.

A parked task takes a new enabled audio request (AUD0 to AUD3, level 4) as
soon as it is pending, also when the program set the bit in `INTREQ` itself
and the library holds no audio allocation of its own (`paula_wait_pending()`
in `m68kemu_chipset.c`).

VERTB and SOFTINT initially read enabled in INTENAR. Only a successful
`AddIntServer()` or an INTENA write takes over the selected startup bit.
`SetIntVector()` alone leaves the enable unchanged. Clearing VERTB masks
delivery to the chain while INTREQ still latches frames. Removing the
last server masks the source unless a vector owns it or it is PORTS or EXTER.
A startup bit the program had left set then reads enabled in INTENAR again,
as on an Amiga, where the system's own servers keep the chain enabled.
`Cause()` calls the software interrupt synchronously, independent of the
SOFTINT enable and request. It neither sets nor clears INTREQ.

If a task ends in a handler, its active shared request is acknowledged and
the rest of its chain is skipped. The request of a `SetIntVector()` handler
stays set if the handler had not cleared it, and another task can take it
again. Other pending requests can still be served,
including CIA sources. A nested call drops only levels it took and still owns.

No interrupt service starts while another task's engine call is out (see
the engine section): `m68k_chipset_poll_irq()` and `m68k_chipset_wait_irq()`
report nothing and leave the request pending, a server chain that gave up
the lock waits before it takes its next server, and `Cause()` and the
QBlit/QBSBlit callbacks wait before they start. `engLeave()` wakes the tasks
that wait on the chipset, so a request held back is taken at once.

## Tasks and the Program Lock

A program is no longer one task: it may `CreateNewProc()` processes of its own,
and native code may call back into it (hooks, dispatchers). Every task that runs
the program's code has a `struct M68KTaskState` (`m68kemu_intern.h`,
`m68kemu_tasks.c`):

| Field | Purpose |
|-------|---------|
| `task` | the native task; NULL marks a free slot |
| `cur_cpu`, `nest_cpu[8]`, `nest_depth` | the CPU whose library call is running, and the CPUs for nested calls into 68k code |
| `file_reply` | private DOS reply port allocated on first use and released at task teardown |
| `file_packet_out` | set from private send through exact reply collection, including drain |
| `msgstack[16]`, `msgdepth` | BOOPSI methods passed to 68k dispatchers, so a superclass call gets the native method back |
| `tail_pc`, `tail_d0/a0/a6` | 68k code to run after a thunk, as if the caller had called it |
| `ccr_valid`, `ccr_val` | condition codes set by a thunk |
| `sv_redirect` | pending `Supervisor()` user function |
| `forbid`, `disable` | the task's Forbid()/Disable() nesting while it does not hold the lock |
| `cia_port`, `cia_req`, `delay_req` | native timers for chipset deadlines and Delay waits |
| `running` | cleared by remote AddTask removal. The main CPU uses `ctx->running`. |
| `exec_task` | identifies the task state of an AddTask runner |
| `ibase_locks` | `LockIBase()` calls of this task that it has not unlocked |
| `stash[16]`, `nstash` | tag data translated for a BOOPSI object not made yet |

Normal runner return and self-removal use nested CPU flags.

`m68k_ts_drop()` drains
eligible device requests before freeing the task's nested CPUs, timer requests,
private DOS reply port and stash (see [Device I/O Path](#device-io-path)).
It also releases any chipset interrupt levels the task still owns.
Idle task timer requests have a zero message node type after setup or reply collection.

`m68k_ts()` returns the calling task's state, creating it on first use. Setup
uses `tasks[0]` while `emu_task` is NULL and `main_task_reused` is clear. The
first task takes over that slot. Other tasks use a free slot from index 1,
or an `AllocMem()`ed state on
`more_tasks`, or `ctx->orphan` when even that fails.
When a [process creation call](#processes-of-the-program) records reuse,
it clears `emu_task` and sets `main_task_reused`, keeping slot 0 reserved.
Engine and nested callback checks use `ctx->running` only for a non-NULL
`emu_task` match. Other states use their own `running`, including the orphan.

The timer and private DOS reply ports belong to the native task in
that state and use the Exec-reserved `SIGB_M68KEMU`. Program semaphore
handovers use the same bit and check the queued request for the grant.
Native Exec semaphores use `SIGB_SINGLE` independently.

### The Program Lock

The emulator's state (memory, shadow registry, maps) is shared, so a CPU runs
68k code only while its task holds `ctx->gil`. Its FIFO wait queue uses
`SIGF_M68KEMU`. Each waiter checks its own grant after a wake because chipset
timers, private DOS replies and program semaphore handovers share the bit.
Program calls to `Signal`, `SetSignal`, `Wait` and `CheckSignal` mask the
bit at the thunk boundary.

The private file packet sender allocates a reply port on first use and
keeps it in the task state until `m68k_ts_timers_free()`, even if timer
setup fails. The port shares the private signal bit. A wake is only a
reason to check its queue. Collection requires the original message,
its link to the packet and the packet's link back. A fault, removal or
missing timer switches to a drain without interrupt service. Even one
foreign message ends interrupt service for the rest of this call. The
collector discards it without replying and drains until the exact reply
arrives. The handler must reply exactly once. A missing reply can keep
the task alive indefinitely.

The program lock stays with the sending task until the reply has been
collected, as during a native call. `m68k_file_packet()` holds it a
second time, so a release in `wait_until()` or in an interrupt handler
that waits only changes the depth. `ctx->packet_held` keeps
`paula_drop_gil()` from giving up the whole depth. Interrupt handlers run
on the waiting task. The other tasks of the program and its input
handlers wait for the lock.

Signal waits, timer-backed `Delay()`, pending timer device waits and
private `WaitForChar()` and `Read()` calls with a timer share
`wait_until()`. It tests the caller's condition under the GIL before
sleep and after each wake unless a fault or removal ends the wait. A
private wake alone cannot satisfy a program signal mask.

Chipset waits register under the GIL before releasing it for native `Wait()`.
An arming change or the release of an abandoned interrupt level detaches and
signals those waiters once. After taking the GIL again they serve any due IRQ
and recompute the deadline. The native wait mask includes the private bit even
when there is no timer deadline.

The wait services chipset interrupt servers. A server can call `Cause()`
to run a software interrupt synchronously.

Device replies on the twin of a program's `PA_SOFTINT` port share the
private bit. Signal waits, private DOS waits and `WaitPort()` on such a
port set `soft_replies`, so `wait_until()` looks for a reply interrupt under
the lock before the first sleep and after each wake, including a wake for a
program signal. After it has run one it signals the private bit again,
because more replies can already be queued. A `Delay()` that waits on the
bridge timer does the same. `Delay()` and `WaitTOF()` take that timer while
a request of the task on a soft port still has its interrupt to run, also
without a chipset interrupt. `WaitTOF()` then lasts one tick. With the chips
of a library it lasts until their next frame (`m68k_chips_wait_line()`). If
the timer cannot be opened, both stay native. Such a native wait, `WaitIO()`
and `DoIO()` on the timer device and native calls that block leave these
interrupts to the outer loops.

`WaitPort()` on a native port waits in the bridge on the port's signal bit,
also when the port signals another task or none. When it resumes, the same
program address must still name the same native port. A missing or replaced
binding returns zero before the queue is read. Deleting a port does not
wake a waiter that sleeps on the port's own signal. The binding is then
checked only once that signal arrives. The check compares the
two addresses. If a port from `CreateMsgPort()` is deleted and created again
with both the program block and the native port at the same addresses, the
new port cannot be told from the old one. A freed twin stays allocated until
the context ends, so this cannot happen to a port the program built.

The server runs on the waiting task with the program lock held. A
blocking DOS thunk would keep the server from ending, and the wait from
serving other interrupts. A second private wait would share the first
wait's port and could discard its reply as foreign, leaving the first
wait stuck forever. A native DOS packet uses the separate Process port.
The guard checks only `dos.library` vectors on the sending task until
collection, including nested callbacks and saved entries. Other tasks
cannot call DOS before the wait gives the lock back. The guard does not
refuse `OpenLibrary()`, `OpenDiskFont()` or other library calls that
perform DOS I/O in native code. They can still block with the program lock
held.

`packetWaitAllows()` admits local operations such as process field
access, buffer changes, conversions, list traversal, nonblocking list
locks and memory management. The private wait owns the packet and port,
and no longer needs the stream buffer or the Process's selected handles.
A private `Read()` still lends its destination to the handler: the pin on
that heap block delays a free by a server, which may see the data arrive.
`FreeArgs` releases parse storage. `FreeDosObject` is local except for
`DOS_CLI`, whose command path can require `UnLock` packets. `ReplyPkt`
can queue a native reply without waiting. Its thunk still rejects a
packet in program memory. `AbortPkt` is a no-op on AROS.

`Delay` has its own timer path. Its release only changes the depth here, so
the lock stays with the waiting task. The same holds for every wait in a
server and in a device reply interrupt. A wait that a device or a timer
ends returns. A wait that only another task of the program or one of its
input handlers can end never returns, and the DOS call does not return
either:

- `Wait()`, `WaitPort()`, `WaitIO()`, `DoIO()` and socket calls for a
  signal, message, reply or data that such a task must send;
- an `ADCMD_ALLOCATE` or an open of audio.device that waits for channels such
  a task holds, without `ADIOF_NOWAIT`;
- `ObtainSemaphore()`, its shared and list forms, and `OwnBlitter()` while
  such a task is the owner;
- `WaitBlit()`, and `OwnBlitter()` with nodes in the blit queue, when a blit
  has no DMA and only such a task turns it on.

AmigaOS does not allow interrupt code to wait. It runs above all tasks, on
whichever task was interrupted, so the other task could not run there either.
A native call runs no server until DOS returns, and a wait in the server then
gives the lock to the other task.

`Signal()`, `Cause()`, `PutMsg()`, `ReplyMsg()`, `GetMsg()`, `CheckIO()`,
`AbortIO()`, `SendIO()`, `BeginIO()`, `Disable()`, `Forbid()`,
`AttemptSemaphore()`, `QBlit()`, `QBSBlit()`, `DisownBlitter()` and accesses to
the custom chips and CIAs do not wait for another task of the program.
The blit calls leave their nodes for the end of the DOS call. If a blit has no
DMA then, the call returns only when another task has enabled it, and never if
only the waiting task would do so afterwards. See **Blit queue** under
"Blitter and Paula Audio".
`RemTask()` of another task is refused in a server. A command for
clipboard.device is refused with `IOERR_UNITBUSY` until the reply is
collected: the device does DOS I/O on the sending task and waits for a unit
that another task can hold. `CBD_CURRENTREADID` and `CBD_CURRENTWRITEID` with
a request that has no room for the ID still report `IOERR_BADLENGTH`.

`SendPkt` still requires a nonzero, unshadowed packet address in program
memory and passes through the usual packet checks. The guard also lets
`PutMsg()` through. If either call sends a file packet to a projected file
port on the waiting task, `m68k_fh_putmsg()` answers it with -1 and
`ERROR_OBJECT_IN_USE` before any native DOS call. That call would wait on
the Process port and could take a device reply queued there. Messages to
other ports are not affected.

For other DOS calls, `m68k_refuse_packet_call` sets `IoErr()` to
`ERROR_OBJECT_IN_USE` and logs the first refusal per context. Call
tracing records each refusal. The dispatcher returns the failure value
through the normal call frame. A program cannot detect a refused void
call from its result. Only an explicit error check before another call
overwrites it can expose the refusal. The outer reply sets its error last.

- `m68k_gil_obtain()` takes the lock and moves the task's saved Forbid()/Disable()
  nesting into `ctx->forbid/disable`; `m68k_gil_release()` saves it back. Exec
  keeps a task's own nesting while it waits; the program's nesting travels with
  the task that owns it, so the other tasks are not forbidden by it. If a task
  other than `ctx->eng_caller` has saved `Forbid()`/`Disable()` nesting while
  an engine call is out on a host MMIO wait, `m68k_gil_obtain()` waits on
  `ctx->eng_waiters` (releasing only the raw lock so `ts->forbid/disable` stay
  intact and `ctx->forbid/disable` stay zero) before restoring them.
- `m68k_gil_yield()` releases and re-obtains the lock between instructions
  (every 65536, or every 1024 while an input handler is installed) when
  another task is queued and the program
  has not called Forbid() or Disable().
- `m68k_gil_try_hold()` takes a free lock for a native task outside the
  program (the input.device task running a 68k input handler): the lock
  alone, as `m68k_gil_hold()`, without nesting, `ThisTask` or a wait. It is
  given back with `m68k_gil_unhold()`. On failure the queue guard protects
  the owner while the bridge reads its Intuition wait and native stack bounds.
  When a bid is possible, `m68k_gil_hold_until()` waits in the FIFO queue
  for a handoff, withdrawing on timeout or on seeing the owner wait for
  input. A separate timer wakes the bidder to recheck the owner under
  the guard without changing the bid's place or deadline. A
  grant that races the timeout is handed on to the next waiter.
- Calls that wait release the lock around the native call: `Wait`, `WaitPort` on
  a native port, `Delay`, `DoIO`, `WaitIO`, `ObtainSemaphore` on a native
  semaphore, and the 68k semaphore and port waits.
  A serviced timer request releases the lock for each sleep. The completed
  reply of any request is collected under the lock.
  A private `WaitForChar()` or `Read()` keeps the lock, as the native call
  does.
  `RemTask` of another AddTask runner releases the lock while waiting for
  teardown or detachment.
- `Forbid`/`Permit` count `ctx->forbid`; `Disable`/`Enable` count both
  `ctx->forbid` and `ctx->disable`. `Disable()` also suspends the vertical blank.
  Native interrupts are never turned off for the program.
  A program that takes the machine over may call `Disable()` and then set the
  master bit of `INTENA` itself: on an Amiga it has its interrupts from there
  on, for `Disable()` is only a clear of that bit and a count. The write sets
  `chipset.disable_open`, and `m68k_irqs_disabled()` is false. The next
  `Disable()`, or a switch back to a task inside one, clears it. The nesting
  counts and the hold on the other tasks stay.
- `IDNestCnt` and `TDNestCnt` in the program's ExecBase follow these counts
  (`m68k_nest_counts()`): -1 with no nesting, `Disable()` and `Forbid()` shown
  apart. The four calls write them, and `m68k_gil_obtain()` writes them for the
  task that takes the lock.
- `ThisTask` follows the task that runs guest code. A handoff publishes its
  existing shadow without refreshing the Task fields. A task whose shadow
  is still missing gets zero until its shadow is created. The same task
  can release and reacquire the lock without rewriting `ThisTask`.

### Processes of the Program

Before the first instruction, the native process running the program takes
over the main Process published in `SysBase->ThisTask`. Its `pr_MsgPort` is
registered against the running process's native port, so a direct read of
`ThisTask` gives the program a port it can use without calling `FindTask()`.

`m68k_dos_CreateNewProc` (`m68kemu_tasks.c`) reads the tag list from the
program's memory (up to 12 tags are passed on):

- `NP_Entry`: 68k code. A native process (stack 65536, `child_entry`) obtains the
  lock, gives itself an m68k Process stand-in (`m68k_process_of`) and runs the
  entry on its own CPU with `M68KEmu_RunTask()`, on a 68k stack from the heap
  (`NP_StackSize` rounded up to 16, at least 16384). `NP_ExitCode`/`NP_ExitData`
  run as 68k code afterwards unless the program faulted.
  The child gives up its chipset dispatches before its exit code runs.
- `NP_Seglist`: a seglist the program got from `LoadSeg()`. If
  `GetSegListInfo(GSLI_68KHUNK)` says it is a hunk file, `M68KEmu_LoadHunks()`
  copies it into this program's memory and it runs as above. The copy is given
  back at once when the child cannot be started, and inside the call when the
  child is cancelled (below). Otherwise the child owns it when the first active
  `NP_FreeSeglist` is TRUE, the one dos goes by (`FindTagItem`), and
  `CreateNewProc` defaults to TRUE: `child_entry` gives it back after the entry
  and the exit code, still holding the program lock, before its stack. With
  `NP_FreeSeglist` FALSE, and always for `CreateProc`, the copy stays in the
  program's memory until the arena is freed, since the program may have
  published addresses inside it (an interrupt server, a timer vector, a
  semaphore). The native seglist itself is not unloaded on this path.
  If the child itself leaves a device request outstanding at exit (a drain
  that timed out, a binding retained on its Process port, or a queued
  submission task exit leaves in place, such as one on a private queue, on
  a `PA_IGNORE` or peer-signaling port, on an input handler request, or
  already marked `waiting` or `draining`), its owned copy, owned seglist
  record and stack are held on `ctx->held_children` until those slots are
  collected, released or resubmitted after completion, or until context
  teardown. Requests kept in flight by other tasks do not hold back an
  exiting child's storage.
  Otherwise it is a native program (Directory Opus starting the WBStartup programs): it is started
  natively with `NP_Seglist`, a stack of at least 65536, `NP_ExitCode =
  m68k_native_proc_exit`, and recorded in `ctx->native_procs[8]`.
- `NP_Name` is copied; `NP_Input/Output/Error/CurrentDir/HomeDir` are translated
  with `m68k_bptr_in()`; `NP_Priority`, `NP_Close*`, `NP_Cli` and
  `NP_FreeSeglist` pass through (every `NP_FreeSeglist`, in its order; only the
  first active one decides who owns a copied 68k seglist).

While the parent holds the program's lock, `create_proc` also writes
`NP_ExitCode` and `NP_ExitData` to `pr_ExitCode` and `pr_ExitData` in the
68k Process of a child running 68k code. The program can read both fields as
data from its first instruction, with or without an exit code. The bridge
uses the values saved in its child record for the exit call, so later changes
to either field by the program have no effect on that call. Native children
receive the bridge's own exit hook and context data.

The parent counts the child in `ctx->num_children` before it runs and takes a
hold on the context (below). `Cli()` decodes the caller's guest `pr_CLI` BPTR
to the byte address of its CLI structure. `FindTask()` returns one m68k
Process stand-in per native task, re-synced
on every call, with `pr_MsgPort` registered as a shadow of the native port and a
68k CLI structure when the task has one. For a task still registered by `AddTask()`
it returns the program's own `Task`, which is not re-synced.

The library's `CreateProc` and `CreateNewProc` calls confirm reuse when the
new process takes the first task's native address and slot 0 is empty.
This covers wrappers that call these entries, 68k entry code, and 68k or
native seglists. A shell from `System` or `Execute`, a task added natively,
or a process created outside these calls can still be mistaken for the
first task if it takes the address.

When `m68k_process_forget` records reuse, the first Process and its port
remain available by saved 68k address while their registry entries remain.
`FindTask()`, `ThisTask` and `CurrentDir()` use the new child's shadow when
it is published. Native port lookup can still select a separate port shadow
ahead of the child's embedded port.

An inline `RunHunk` caller that stays alive keeps its task and port bindings.
On reuse of a later child's native address, its Process and port entries are
forgotten. The ended one's structure
stays in the program's memory. `GetArgStr` and `SetArgStr` act on the m68k
Process of the task that calls them. A child's argument field starts NULL:
`NP_Arguments` is not passed on.

When no m68k Process can be made for a new 68k child (no room in the program's
memory or in the registry), `CreateNewProc` returns 0 although its native
process exists already. `create_proc` then cancels the child while it still
waits for the lock: its entry and its exit code are cleared, and `child_entry`
runs nothing of the program for it, makes no m68k Process for it, and gives
back its stack, its count in `ctx->num_children` and its hold on the context.
A 68k seglist copied for it is given back inside the call, before
`CreateNewProc` returns.
Publishing a fresh Process and its port needs two free registry rows and
space for the Process in the program's heap. If a native-seglist launch
reuses the first task's address without that room, the launch goes ahead.
The call keeps the first task identity and returns the first Process if
one exists (`CreateProc` returns its port), or zero if projection fails.

`AddTask()` starts a 68k `Task` in a native runner process (`exec_task_entry`)
sharing the program lock, counted in `ctx->num_children` with a hold on the
context. `AddTask()` leaves `tc_TrapData` and any nonzero `tc_TrapCode` untouched,
fills a zero `tc_TrapCode` from the current 68k ExecBase, copies its current
`TaskTrapAlloc`, and clears `tc_TrapAble`. The 68k `Task` is then registered as the runner's
shadow (`exec_task` flag set) until the runner leaves or is detached.
On ordinary exit, after dropping the CPU, task state and shadow, the runner collects
blocks from `tc_MemEntry` that match live program heap records by exact
address and requested size. A structurally invalid list or a chain with
more than 64 MemLists frees nothing. A MemList with more than 256 entries
or without an exact allocation is skipped, as are individual entries
without an exact record. At most 512 spans are collected. A growing
snapshot can stop early if allocation fails. Direct frees through the
published MemHeader can leave stale records. The record establishes
allocation identity and size only.

An accepted `RemTask(other)` marks the program's registered AddTask runner
stopped under the program lock and signals it with `SIGF_M68KEMU`. A runner awaiting its
first turn skips its entry. A live runner without an allocated task state
can still run with the CPU loop's fallback state. A stopped runner executes
no further 68k instructions, including inside a callback. Native frames
unwind before the CPU and task state are dropped. A stopped runner skips
an unstarted `finalPC`.
A callback retaining a nested lock hold across a native wait can keep a peer
from starting removal.

The private signal wakes the bridge wait after a full lock release and
scheduling of the target. This covers `Wait()`, timer-backed `Delay()`, and
`WaitPort()` on a program port or a native port. A stopped timer-backed Delay reaps its timer request.
A serviced timer request also wakes, then resumes the device's native stop
and collection path.
An AddTask runner with its own task state normally uses its `UNIT_MICROHZ`
timer even without a chipset deadline and checks for removal between fallback
ticks. On the orphan task state, Delay can take the older native route and
wait its full duration. A stopped runner leaves a sliced `WaitSelect()` on
an internal timeout instead of retrying.
The program lock queue grants the stopped runner the lock so it can unwind.
An engine waiter moves to the lock queue for that grant. Paula detaches a
waiter at wakeup or the stopped runner unlinks it. The blitter ownership
waiter unlinks its pending request. A 68k semaphore waiter withdraws its
request or returns an unreported grant. Polling `WaitIO()` aborts when
eligible and collects the request before teardown.

The remover drops the lock while waiting for cleanup and normally returns
after the runner publishes completion. Teardown normally drops the task
state, removes the shadow and frees validated allocations under the lock.
The runner publishes completion before releasing its context hold and
exiting the native process. Peers pin the same record until completion or
detachment, even if the Task address is reused.
A remover abandons the wait if it is itself removed or
the program faults. Its target stays marked to exit when it can unwind.
As with other bridge waits, restoring the remover's saved Forbid or Disable
nesting can wait for an active engine call even after detachment.

An ended address or an address outside the program's AddTask registry
keeps the existing unsupported-target log and returns. The bridge logs a
refusal and leaves the target's state unchanged if the caller lacks task
state or sole program-lock ownership at depth one, is in a callback or
interrupt, or has raised IPL. The remover counts 50 one-tick native delays
from samples taken under the program lock. It resets the count on samples
before CPU entry, after CPU exit, in a known bridge wait or on the lock queue.
A full plain release marks a native call as countable even after the runner
retook the lock following an earlier call. A full bridge-wait release marks
the wait as exempt. On timeout the bridge logs the native wait and
detaches the runner. A call returning at the last
sample can still be reported before the runner registers for the lock.
Native device I/O and native semaphore acquisition can ignore the private
signal.

At either this bound or the polling `WaitIO()` bound, the bridge removes
the shadow and clears the runner's Task address under the lock. `RemTask()`
returns and the program can call `AddTask()` at that address again. The old
runner stays stopped. Its record on `ctx->detached` keeps the stop flag
available by native Task even on the orphan state. The runner keeps its
task state, child count and context hold until it unwinds, possibly
indefinitely. Late teardown never reads or frees through `tc_MemEntry`.
Even saved addresses and sizes could match replacement allocations.
Those blocks remain allocated until the program frees them or the arena
is released. Keep any stack still used by exception entry and any native
I/O buffers live until their users finish.

The main task can return while an AddTask runner keeps the context alive.
When the main task's native process exits, its Task and Process port
mappings can still point to that process. The same applies to a DOS child
that outlives the main task. A native port that still signals an ended
task can retain its native Task pointer. This also applies to the program's
other tasks.
A task that ends can leave a semaphore held, including grants already
obtained in an unfinished `ObtainSemaphoreList()`. The program must release
its semaphores before ending the task. IntuitionBase's lock is the exception:
it is the native one, and the input handler and every window of the system wait
for it, so `LockIBase()` is counted in the task's state and
`m68k_ibase_task_end()` gives back what is left. It runs before
`m68k_input_task_end()`, whose requests the input task could not serve while
it waits for the lock. `UnlockIBase()` of a task that holds none is not passed
on. While the program runs and holds the lock the system waits, as it does on
an Amiga. An interrupted blitter drain can leave
queued blit nodes and skip the current node's remaining callbacks.
A native audio allocation can complete without a Paula attachment. An audio
close can defer while Paula still holds the request and leave the attachment
in place. A Paula stop already reclaiming native I/O can continue to issue
native reclaims and `CMD_FLUSH` as it unwinds.

A program fault wakes tasks registered in the bridge's `Wait()` and
`WaitPort()` loops, which exit when they see the fault. A normal stop of
the main task leaves those waits registered and lets its runners
continue. A running engine slice stops when its host memory callback
returns to it after seeing the fault.

### Context Lifetime

`ctx->alive` counts the users of a context: the caller of `RunHunk`/`RunFile`
(taken by `M68KEmu_CreateContext()`), each process of the program and each native
program it started. `m68k_context_hold()` increments it and the library's
`lib_OpenCnt`; `m68k_context_release()` decrements, and the last release calls
`M68KEmu_DestroyContext()`, which drains and closes eligible device requests
before it closes the VBL timer. It frees all CPUs and task
states, frees the system requesters the program left open (`FreeSysRequest`,
then their converted texts), frees the ASL requesters it left allocated
(`m68k_asl_cleanup()`), ends file notifications, frees FIBs, pattern-match
anchors (`MatchEnd`), releases still-held graphics pens on open screens
(`m68k_pens_cleanup()` under `LockIBase(0)`), frees handles, BOOPSI state, the `gfx_owned` list, native
RastPort twins. It frees the memory buffer if neither the engine nor a
device request still holds the arena. The library stays open while any of them
runs, so a child process can still execute the library's code after `RunHunk`
has returned.

## Semaphores, Ports and Messages

### 68k Semaphores

The manual Exec thunks for `InitSemaphore`, `ObtainSemaphore`,
`ObtainSemaphoreShared`, `ReleaseSemaphore`, `ObtainSemaphoreList`,
`ReleaseSemaphoreList`, `AddSemaphore` and `RemSemaphore` return the program's
D0 to the dispatcher. A library can keep its base in D0 across these calls.
`AttemptSemaphore` and `AttemptSemaphoreShared` still return success or
failure in D0.

A `SignalSemaphore` the program initialises lives in its memory in 68k layout
(`ss_NestCount` 14, `ss_WaitQueue` 16, `ss_Owner` 40, `ss_QueueCount` 44) and is
operated on there by `m68k_sem_init/obtain/release/list()` in `m68kemu_tasks.c`,
under the program lock, so the fields change as if in Forbid(). `sem_native()`
decides: an address that is inside containment and not a shadow is a 68k
semaphore; anything else (a shadow or a handle) is a native semaphore and is
used natively, with the lock released while waiting.

- `ObtainSemaphore`/`ObtainSemaphoreShared`: taken at once when free, owned by
  the caller, or shared with no owner and no queue; otherwise a 12-byte
  `SemaphoreRequest` (`sr_Waiter` = the caller's 68k Task or Process, bit 0 set for a
  shared request) is queued and the task waits on `SIGF_M68KEMU` with the lock
  released until the request is granted. `AttemptSemaphore` and
  `AttemptSemaphoreShared` return FALSE instead.
  A removed AddTask runner unlinks its pending request or releases a grant
  that arrived before it could return to 68k code.
- `ReleaseSemaphore`: when the nest count reaches 0, `sem_handover()` grants the
  head of the queue (one exclusive request, or every shared request in a row)
  and signals those tasks.
- `ObtainSemaphoreList`/`ReleaseSemaphoreList` walk the program's list (guard 1024).
- `AddSemaphore`/`RemSemaphore` keep up to 16 public 68k semaphores
  (`ctx->pubsems`) for `FindSemaphore`, which looks there by `ln_Name` first and
  then returns a native `FindSemaphore()` result as a handle.

### Ports and Messages

A message the program makes lives in its memory in 68k layout. `m68k_deliver()`
(`PutMsg`, `ReplyMsg`) distinguishes two kinds of port:

- a **native port** (a shadow: `CreateMsgPort`, a window's `UserPort`, a process's
  `pr_MsgPort`): the message travels in a small native carrier
  (`struct M68KCarrier`, `ln_Name` "m68kemu carrier") holding the m68k address and
  type; `m68k_msg_from_native()` unwraps it in `GetMsg`
- a **port in the program's memory** (`m68k_port_is_68k()`: inside containment,
  no shadow): the message is queued on `mp_MsgList` as exec queues it and the
  port's task (found through the shadow of `mp_SigTask`) is signalled when
  `mp_Flags` says `PA_SIGNAL`; `WaitPort` waits on `1 << mp_SigBit` with the lock
  released

A port the program built itself and passes to a native call (a reply port for
`OpenDevice`, a commodities `CX_SEND` object) gets a native twin on the same task
and signal bit (`m68k_port_twin()`), registered as its shadow under tag 19
(`SHADOW_PORT_TWIN`). While a device request names it with a `PA_SOFTINT`
action, the twin signals the submitting task on the private wake bit instead.
When `M68KEmu_HeapFree()` frees the block holding
such a port, `m68k_port_twins_freed()` drops its shadow entry and atomically
disarms the old native port (`PA_IGNORE`, `mp_SigTask = NULL`) so a later port
at that address gets a fresh twin for the new task while any in-flight reply
still lands safely without signalling the old task; unpinned retired twins stay
on `ctx->retired_twins` until `M68KEmu_DestroyContext()` frees those no longer
named by an open `IORequest`, while twins adopted by untracked native holders
(`Window->UserPort`, commodities objects, `WBStartup`, `SendPkt`) stay pinned.
For a broker or sender, the bridge pins a twin only when native creation
succeeds. A failed call leaves any existing pin in place.
A sender with a NULL destination needs no native port.
A binding retained on a departed Process port refuses submission.
An open device request picks up the new twin the next time it is submitted
(see Device I/O Path). `ctx->num_port_twins` counts the twin entries, so
`M68KEmu_HeapFree()` walks `shadow_map[]` for them only when there are some.
Each walk recounts them, so a twin a plain `shadow_remove()` dropped leaves
the count too high until then, never too low.

A `WBStartup`
message sent to a native program the program started is rebuilt natively with
its lock, segment and up to 64 `WBArg`s (`deliver_wbstartup()`), and the reply
comes back as the program's own message.

For a 68k program started from Workbench, `RunHunk()` takes the `WBStartup`
message from the caller. The emulator queues it on the running process's
native port after binding the main Process shadow. `WaitPort()` on the port
from `SysBase->ThisTask` sees the pending message, `GetMsg()` projects it in
68k layout, and `ReplyMsg()` returns the original message to Workbench.

The exec list functions (`Insert`, `AddHead`, `AddTail`, `Remove`, `RemHead`,
`RemTail`, `Enqueue`, `FindName`) operate on 32-bit big-endian links in the
program's memory, unless the list is a shadow of a native list, which is left to
exec. `GetMsg` on a native port also recognises replied I/O requests
(`m68k_ioreq_of`), file notifications (`NotifyMessage`) and IntuiMessages.

## Thunk System Details

### Calling Convention

A thunk has the signature `IPTR thunk(struct M68KEmuContext *ctx, void *cpu)` and
is registered as `struct M68KThunkEntry { ULONG lvo; thunk }` (`m68kemu_thunks.h`).
Register access macros:

| Macro | Purpose |
|-------|---------|
| `THUNK_D(n)` | Read data register Dn as ULONG |
| `THUNK_A(n)` | Read address register An as ULONG (raw m68k address) |
| `THUNK_PTR(n)` | Read An and translate via `m68k_to_host_or_shadow` |
| `THUNK_DPTR(n)` | Read Dn and translate via `m68k_to_host_or_shadow` |
| `THUNK_SET_D(n, v)` | Write data register Dn |
| `THUNK_SET_A(n, v)` | Write address register An |

The return value is placed in D0 by the dispatcher, after the handle/address
translation described under [A-Line Dispatch](#a-line-dispatch-willexecute-linea).
`M68KEmu_GetSR/SetSR/SetPC` exist for the few thunks that need them.

### Library Registration

`exec.library` (lib_id 0) and `dos.library` (lib_id 1) are set up before the
program starts, with `M68KEMU_MAX_LVO` vectors each. Every other base is made on
the program's first `OpenLibrary()` by `M68KEmu_OpenLibrary()`
(`m68kemu_thunks.c`), in this order:

1. an existing base of that name (`M68KEmu_FindLibBase`)
2. `workbench.library`, `rexxsyslib.library` and the six math libraries: manual
   tables only
3. one of the 17 generated libraries (`m68kemu_all_gen_libs[]`), paired with its
   manual table where one exists (intuition, graphics, gadtools, diskfont,
   utility, icon, locale, layers, commodities, iffparse, asl)
4. a native BOOPSI class library (`.class`, `.gadget`, `.image`;
   `m68k_open_class_library`)
5. a 68k library already loaded from disk (re-opened through its own Open vector)
6. a 68k library loaded from disk (`M68KEmu_LoadM68KLibrary`)

`M68KEmu_SetupLibBase()` sizes the jump table from the highest LVO in both tables
(`m68k_lib_vectors()`: `max/6 + 4`, capped at `M68KEMU_MAX_LVO`), fills every slot
with `A-line, NOP, NOP`, reports the native library's `lib_Version`/`lib_Revision`,
and gives `graphics.library`, `intuition.library` and `dos.library` their full
m68k base layout synced from the native base (`GfxBase`, `IntuitionBase`,
`DosLibrary`), since programs read `ActiView`, `DefaultFont`, `FirstScreen` and
`dl_Root` from them. For `graphics.library`, `m68k_publish_gfxbase()` opens
`GfxBase->DefaultFont` via `OpenFont()` under `Forbid()`/`Permit()`, creates a
68k `TextFont` shadow for it, and holds that reference until
`M68KEmu_DestroyContext()` releases it via `m68k_gfxbase_cleanup()`.
A program with a library's chips gets this base at the start, and its address
in `ExecBase->IntVects[INTB_BLIT].iv_Data` (see `CHIPSET.md`).
On each `shadow_sync()` of `GfxBase`, the program's `DisplayFlags` has
`PAL` and `REALLY_PAL` set and `NTSC` clear. The other flags are the native ones.
`m68k_publish_base()` names the base and links it into the ExecBase
`LibList`, `DeviceList` or `ResourceList`. Devices get a base with 16 vectors at
`OpenDevice()`, class libraries one with 24, the BOOPSI pseudo-library one with 8.
The base of a device or of a CIA resource is built by
`M68KEmu_SetupDeviceOrResource()`, which never opens the name as a library:
a device is not on `LibList`, and the search would load a file of that name
found next to the program. Both CIA resources read version 0 and revision 0.
Each successful open copies `lib_Version` and `lib_Revision` from the native
`io_Device` to the new or reused 68k base when both exist. If no 68k base can
be set up, the open can still succeed with the program's `io_Device` zero.

### Guest library patches

The Exec `SetFunction` thunk (LVO -420) installs a `JMP abs.l` at a
valid negative vector offset in the supplied guest base. A 68k library
returns the address from its previous jump instruction. The first patch
of a projected vector returns a callable A-line entry in a per-library
table of original thunks. The dispatcher uses that entry to reach the
same original thunk even after subsequent patches of the vector.

The patch and the guest checksum update run under `Forbid()`. As in
`SumLibrary()`, a library with `LIBF_SUMUSED` and no `LIBF_SUMMING`
gets a new `lib_Sum` and has `LIBF_CHANGED` cleared. The engine
invalidates the modified guest code ranges.

68k calls through the guest base use the patched vector. Calls from native
code into the native library are not redirected. The guest decides when
to restore its patch and must do so before freeing the replacement code.
The guest base and the original thunk entries are released with the emulation
context.

### Manual Thunk Priority

When both tables hold the same LVO, the manual thunk wins: `willExecute` searches
`lib->thunks[]` before `lib->gen_thunks[]`. Within a table the first matching
entry wins (dos registers LVO -198 twice; the first entry, `thunk_dos_Delay_m`,
is used).

### Manual Thunk Tables

Counts exclude the `{ 0, NULL }` terminators, which the dispatcher skips.

| Table | Library | Entries | File |
|-------|---------|---------|------|
| `m68kemu_thunks_exec` | exec.library | 99 | `m68kemu_thunks.c` |
| `m68kemu_thunks_dos` | dos.library | 84 | `m68kemu_thunks.c` |
| `m68kemu_thunks_intuition_manual` | intuition.library | 61 | `m68kemu_thunks.c` |
| `m68kemu_thunks_graphics_manual` | graphics.library | 48 | `m68kemu_thunks.c` |
| `m68kemu_thunks_gadtools_manual` | gadtools.library | 17 | `m68kemu_thunks.c` |
| `m68kemu_thunks_utility_manual` | utility.library | 22 | `m68kemu_thunks.c`, `m68kemu_tags.c` |
| `m68kemu_thunks_locale_manual` | locale.library | 5 | `m68kemu_thunks.c` |
| `m68kemu_thunks_layers_manual` | layers.library | 28 | `m68kemu_thunks.c` |
| `m68kemu_thunks_diskfont_manual` | diskfont.library | 4 | `m68kemu_thunks.c` |
| `m68kemu_thunks_iffparse_manual` | iffparse.library | 38 | `m68kemu_thunks.c` |
| `m68kemu_thunks_asl_manual` | asl.library | 8 | `m68kemu_thunks.c` |
| `m68kemu_icon_manual` | icon.library | 15 | `m68kemu_icon.c` |
| `m68kemu_cx_manual` | commodities.library | 2 | `m68kemu_math.c` |
| `wb_tab` | workbench.library | 15 | `m68kemu_math.c` |
| `rexx_tab` | rexxsyslib.library | 10 | `m68kemu_rexx.c` |
| `ffp_tab`, `sb_tab`, `db_tab` | mathffp, mathieeesingbas, mathieeedoubbas | 12 each | `m68kemu_math.c` |
| `fft_tab`, `st_tab`, `dt_tab` | mathtrans, mathieeesingtrans, mathieeedoubtrans | 17 each | `m68kemu_math.c` |
| `dev_std_tab`, `dev_timer_tab`, `dev_console_tab` | device bases | 2, 7, 3 | `m68kemu_devices.c` |
| `boopsi_tab` | "boopsi" pseudo-library | 1 | `m68kemu_boopsi.c` |
| `clib_plain`, `clib_layout`, `clib_nodes`, `clib_listbrowser` | class libraries | 1, 3, 5, 6 | `m68kemu_boopsi.c` |

The library tables together hold 513 entries.
The manual DOS entry at -204 takes precedence over the generated
`WaitForChar()` entry.

### Handling Families

**exec.library** (`m68kemu_thunks.c`, `m68kemu_tasks.c`, `m68kemu_devices.c`)

- Memory: `AllocMem`/`FreeMem`/`AllocVec`/`FreeVec`/`AllocAbs`/`AvailMem` on the
  containment heap; `Allocate`/`Deallocate` on a program `MemHeader`;
  `AllocEntry`/`FreeEntry`; pools as described above; `TypeOfMem` answers from
  the region's `MemHeader` attributes (0 for the ROM area and outside memory);
  `CopyMem` and `CopyMemQuick` within the program's memory: both spans must
  lie wholly in it, or the copy is refused with a line in the log (a shadow is
  copied as the program's own copy, a handle is refused); under `low_guard` the
  destination follows the rule of the program's own writes
  (`m68k_guest_write_guarded()`, the ranges the CPU's `write8`/`write16`
  drop): a span that touches the reset vectors (0-7) or the emulator's stubs
  and cells (0x100-0x1BF), or only 0xF81000-0xF810BF for a program with a
  library's chips, is refused whole, any other is copied to, so a vector
  the program may write with `MOVE.L` it may also copy to;
  `CacheClearU` no-op;
  `CacheControl` keeps the bits in `ctx->cacr`;
  `InitStruct` clears the number of bytes in the low word of D0, as the 68k
  exec does, then applies the init table with the routine that reads a 68k
  library's init table (`M68KEmu_InitStruct()`, `m68k_init_struct`), which may
  write up to the end of the program's memory; under `low_guard` a structure
  below 0x400 is refused and reported by `m68k_low_write_trap()`
- Lists: `Insert`..`Enqueue`, `NewMinList`, `FindName` in the program's memory (`FindName` on
  the ExecBase `LibList` first compares the whole name, case sensitive as exec
  does, with the node names of the 68k libraries the program loaded from disk
  or added with `AddLibrary()`, and returns a matching base without opening it:
  no open count, no init; with no match it falls back to `M68KEmu_OpenLibrary()`,
  the lookup `OpenLibrary` uses, which returns the thunked base of a library the
  bridge provides, set up on first use, or 0; on
  `DeviceList`/`ResourceList` it returns 0, since those have no m68k base; on
  `PortList` it is the `FindPort` thunk and on `SemaphoreList` the
  `FindSemaphore` thunk: the program's own first, then exec's, which take
  exec's locks; `IntrList`, `TaskReady` and `TaskWait` are empty lists)
- Tasks: `FindTask`, `Forbid`/`Permit`/`Disable`/`Enable`, `Wait`, `SetSignal`,
  `SetExcept`, `AllocSignal`, `FreeSignal`, `Signal`, `SetTaskPri`, `StackSwap`, `SuperState`/`UserState`,
  `Supervisor`, `SetSR` (interrupt mask and condition codes),
  `AllocTrap`/`FreeTrap` (on the task's own mask, see Missing Structs);
  `AddTask` validates the 68k `Task` and stack in program memory (defaulting a
  cleared `ln_Type` to `NT_TASK`), sets up its trap defaults, and runs it in
  a native runner process, where a normal return of the entry goes on to
  `finalPC` if supplied and the runner is still eligible to execute it;
  `RemTask` of the calling task or NULL ends that task as `Exit()` does.
  An accepted `RemTask` of another registered AddTask runner stops its 68k code
  and returns after teardown or detachment at the native call or polling
  `WaitIO()` bound. A program fault or the remover's own removal ends the
  wait early. The bridge logs a refusal and leaves the target's
  state unchanged if the caller lacks task state or sole lock ownership at
  depth one, is in a callback or interrupt, or has raised IPL.
- Messages: `PutMsg`, `GetMsg`, `ReplyMsg`, `WaitPort`; `AddPort` makes the
  message list of a port in the program's memory empty and names the port in
  `ctx->pubports[16]`, where `FindPort` looks before the system's ports;
  a shadow of the `MsgPort` layout, as `CreateMsgPort()` gives, is named
  there too, by the name the program put in its copy, and its native message
  list is left alone (native `FindPort()` callers do not see it: that would
  need a native copy of the name); a port registered by hand (type 4: a
  window's `UserPort`, the twin of a reply port) is left alone; `RemPort`
  takes it out
- Semaphores: 11 functions (see above)
- Libraries: `OpenLibrary`, `OldOpenLibrary`, `CloseLibrary` (no-op),
  `OpenResource` (only a base that already has thunks; a native resource base
  cannot be called from 68k code); `MakeFunctions` and `MakeLibrary` build the
  jump table and the base in the program's memory, as exec does, and the
  library's init runs as 68k code
- Per-source interrupt servers via `AddIntServer`/`RemIntServer`
- Devices: `OpenDevice`, `CloseDevice`, `DoIO`, `SendIO`, `CheckIO`, `WaitIO`,
  `AbortIO` (see [Device I/O Path](#device-io-path))
- `RawDoFmt`: the m68k datastream is repacked by specifier
  (`translate_fmt_args`); flags, width, precision and `l` are accepted; the result
  is formatted into a 1024-byte buffer and copied to the `PutChData` buffer (A3).
  The `PutChProc` (A2) is not called.
- `AVL_AddNode`, `AVL_RemNodeByAddress`, `AVL_RemNodeByKey`, `AVL_FindNode`,
  `AVL_FindPrevNodeByKey`, `AVL_FindNextNodeByKey`: stubs returning 0

**dos.library** (`m68kemu_thunks.c`, `m68kemu_tasks.c`)

- File handles, locks and seglists travel as native BPTR handles
  (`Open`, `Close`, `Read`, `Write`, `Seek`, `Lock`, `UnLock`, `CurrentDir`,
  `LoadSeg`, `UnLoadSeg`, `NewLoadSeg`, `Input`, `Output`)
- `WaitForChar()` and `Read()` resolve D1 once. A live Process can wait
  privately on a projected file, its opaque alias or a selected input or
  output stream.
  It must be on its current CPU with the program lock held once, outside
  callbacks, `Cause()` and interrupt service. Its native port must signal
  that task on `SIGB_DOS` and `pr_PktWait` must be null.
  `m68k_chipset_peer_out()` must find no other task inside native audio I/O,
  an engine call or an input handler command. The last one holds the
  `input_control` semaphore, and `ctx->input_controls` also counts the tasks
  that wait for it. An interrupt handler that needs any of them would have to
  give up the lock until that task is done.
- `IsInteractive()` tests the handle's interactive flag. `WaitForChar()`
  waits privately only on streams that report interactive. `Read()` does not
  ask: native DOS sends the same `ACTION_READ` to every handler, so files,
  consoles, pipes and other streams are treated alike.
- `Read()` takes the private port while `m68k_chipset_wait_source()` finds
  an armed chipset interrupt with a program handler that a wait could
  start, or while a request of the reading task on a `PA_SOFTINT` port still
  has its interrupt to run. Music goes on while a file loads or a console
  waits for a line.
  The choice is made once per call, with the interrupt mask of the reading
  task. If that task has raised its level to the handler's or above, or any
  level for a device reply interrupt, the call stays
  native and no handler runs, even when another task could take the
  interrupt. A handler armed after a native read has begun waits for its end.
- AROS `PIPE:` sets the flag on open and on open from a lock, so eligible
  pipe waits go through the private port. Its handler takes the default
  case for `ACTION_WAIT_CHAR`. Both paths give the program zero in D0 and
  `ERROR_ACTION_NOT_KNOWN` in `IoErr()`.
- For a stopped or faulted caller or a task with a private packet out,
  the thunk returns zero, or -1 for `Read()`, without sending or changing
  `IoErr()`. The dispatcher refuses a second call before it reaches the thunk.
  Otherwise the thunk uses native DOS for null handles, streams without
  a handler and callers ineligible for a private wait.
- `m68k_file_packet()` sends `ACTION_WAIT_CHAR` to the native `fh_Type`
  with signed D2 in microseconds, including zero. The handler decides
  readiness and timeout. The wait consumes no input. The sender leaves
  the Process queue alone and never dereferences the FileHandle after
  submission. The busy flag still belongs to program packets.
- `Read()` sends `ACTION_READ` with `fh_Arg1`, the host address of the
  buffer and the length. The handler writes to program memory while
  interrupt handlers of the program run, so the whole span must lie in the
  fixed root stack or in one live heap block, which `m68k_heap_pin()` keeps
  allocated until the reply is collected. Loaded hunks, pool blocks and the
  stacks of other tasks are heap blocks. Any other buffer and a negative
  length keep the native call. So does a heap block without a record,
  because the allocation table could not grow when the block was
  allocated. A zero length needs no pin.
- Only interrupt handlers run during a private wait. Another task that
  calls DOS, on this stream or another, gets the lock after the wait, so
  the program has at most one private DOS wait at a time.
- The console handler sends CTRL-C to the task whose `Open()`, `Read()` or
  `Write()` it saw last. It takes that task from the reply port of the
  packet, so a private `Read()` names the waiting task, as a native one does,
  and no other task of the program can replace it before the reply. CTRL-C
  does not end the read: the signal stays pending until the line is there.
  `WaitForChar()` does not change that task, on the private or on the native
  path. If another task of the program wrote last and ended before such a
  wait began, CTRL-C can signal a task that no longer exists.
- A bad port or failed packet allocation returns zero with the old
  `IoErr()`. Failure to create the private port releases the unsent
  packet, restores the old error and makes the native call.
  After submission there is no retry. The reply supplies D0 and
  `IoErr()`. Missing timer service is logged once per context.
- After checking for a `LoadSeg()` or `NewLoadSeg()` record, `UnLoadSeg()`
  leaves the image with m68kemu and logs an Information entry only for a
  nonzero BPTR below `M68KEMU_HANDLE_BASE` with room for its four-byte
  link in the program's memory. For other nonzero values without a record
  or a live aligned native BPTR handle, including released or misaligned
  handles and BPTRs outside program memory, it logs an Error entry.
- `FileInfoBlock` translation: `Examine`, `ExNext`, `ExamineFH` keep a native FIB
  behind the program's (`ctx->fibs[16]`); `ExAll`/`ExAllEnd` with an
  `ExAllControl` shadow and per-type record sizes; `AllocDosObject(DOS_FIB)`
  returns a shadow
- Pattern matching: `MatchFirst`/`MatchNext`/`MatchEnd` with native `AnchorPath`s
  (`ctx->anchors[16]`)
- `DosList` entries: `NextDosEntry`/`FindDosEntry` hand out 44-byte m68k copies
  (one per native entry) including `FileSysStartupMsg` and `DosEnvec`; `Info`
- Notifications: `StartNotify`/`EndNotify` with a native `NotifyRequest` copy;
  the `NotifyMessage` arrives as a shadow through `GetMsg`
- Processes: `CreateNewProc`, `CreateProc`, `Cli`, `Exit`, `Delay`,
  `GetProgramName`, `SetProgramName`, `SetPrompt`, `SetCurrentDirName`,
  `CliInitNewcli`/`CliInitRun`, `Execute`, `SystemTagList`, `RunCommand`
- Formatting: `VPrintf`, `VFPrintf`, `VFWritef` through
  `m68k_to_native_fmt_stream()`; `FPuts`, `PutStr`; `StrToLong`
- Dates: `DateStamp`, `CompareDates`, `DateToStr`, `StrToDate`, `SetFileDate`
- `ReadArgs`/`FreeArgs`: the result array is built natively and copied into a
  containment block (`rdargs_blocks[M68KEMU_MAX_RDARGS]`); strings and arrays are
  copied by template kind, for as many entries as the template has. Each
  live result is keyed by the handle returned when D3 is zero or by the
  address of the `RDArgs` the program supplied.
  `AllocDosObject(DOS_RDARGS)` returns a writable 32-byte shadow. A program
  can also supply its own structure. Both forms return the same address
  on success. Native DOS reads the supplied `CSource` or the command line
  when `CS_Buffer` is NULL. The bridge passes `RDA_ExtHelp` and the public
  flags, keeps `RDA_DAList` private and writes back `CS_CurChr` and
  `RDA_Flags` even on a parse error, preserving native `IoErr()`.
  `FreeArgs` releases the result and leaves a supplied structure reusable.
  `FreeDosObject(DOS_RDARGS)` releases any live result before freeing the
  shadow and native object. A later `FreeArgs` finds no result to release.
- Packets: `DoPkt`, `SendPkt`, `WaitPkt`, `ReplyPkt`, `GetDeviceProc`/`FreeDeviceProc`.
  `SendPkt`, `ReplyPkt` and `FreeDosObject` (for types other than
  `DOS_FIB`, `DOS_EXALLCONTROL` and `DOS_RDARGS`) hand native DOS only native objects (a
  handle or a 68k copy); an object, packet or port in the program's memory
  has the 68k layout, so the call is refused with a line in the log. The
  one exception is `SendPkt` of a packet that lives in the program's
  memory and is not a copy of a native one (`m68k_sendpkt_program()`): it
  is checked, prepared as native `SendPkt` prepares it, and goes on as
  `PutMsg` of its message would. A packet for the port of an `Open()`
  FileHandle is served on the caller before `SendPkt` returns
  (`ACTION_READ`, `ACTION_WRITE`, `ACTION_SEEK` and
  `ACTION_SET_FILE_SIZE`; any other action is answered with
  `ERROR_ACTION_NOT_KNOWN`). One for a port that lives only in the
  program's memory, a native port from the program's own `CreateMsgPort`
  or a port of its own with a device twin is queued there. A packet for
  any other native port (a handler's, a process's `pr_MsgPort`), and a
  native packet with a port in the program's memory, are refused with a
  line in the log. `SendPkt` also refuses a process's `pr_MsgPort` as the
  reply port, because `WaitPkt` there would take the carrier. A file
  packet sent with `PutMsg` may name the program's own `pr_MsgPort` as
  its reply port, as before; the program collects the reply with
  `WaitPort` and `GetMsg` before that process calls DOS again, because
  `WaitPkt` there returns the carrier's name instead of the packet. For
  both calls a native reply port that would signal a task outside the
  program is refused; one that signals no task is accepted.

**intuition.library** (`m68kemu_thunks.c`, `m68kemu_boopsi.c`)

- Screens and windows: `OpenScreen`/`OpenScreenTagList`/`CloseScreen`,
  `OpenWindow`/`OpenWindowTagList`/`CloseWindow`, `ModifyIDCMP`, `MoveWindow`,
  `SizeWindow`. The bridge takes the native size and depth from the default
  public screen when one is available. With a source mode ID other than
  `INVALID_ID`, the bridge tries an explicit `SA_DisplayID` first, including
  an ID on another display. Without a usable explicit ID it asks
  `BestModeIDA()` once if both requested dimensions are positive and the
  size differs from the public screen's. It accepts the result only if it
  has the exact nominal size and belongs to the source display. Both choices
  require an available mode with complete display and dimension data, support
  for the public screen's depth, and a nominal size of 1 to 32767 per axis.
  The bridge asks for a different mode at its nominal size and uses the public
  screen's mode and size as fallback before opening. If Intuition refuses the
  request, the bridge returns failure without a retry. It omits
  `SA_DisplayID` if there is no public screen or its mode is `INVALID_ID`.
  Intuition can adjust the requested size and depth. The bridge reads
  `NewScreen.Font` only when the full 32-byte structure fits in program
  memory. `SA_Font` can override it
  or supply a font on its own. A zero `SA_Font` selects the fallback.
  A plain 8-byte `TextAttr` and its nonempty, NUL-terminated name must fit
  in program memory. The bridge clears `FSF_TAGGED` and tries `OpenFont()`
  before `OpenDiskFont()`. It requests the font's registered name and holds
  its reference through the native open, or requests `topaz.font` at size 8
  if no font opens.
  The screen gets a 346-byte shadow with registered ViewPort
  and RastPort, an `sc_BitMap` with up to eight real planes sized from the
  program request (writes are mirrored onto the native screen by
  `m68k_planar_touch()`), and is noted in
  `IntuitionBase->ActiveScreen/FirstScreen` and `GfxBase->ActiView`.
  `IntuitionBase->Seconds/Micros` follow the native ones
  (`m68k_intuition_clock()`) at each clock poll, every 1024 instructions, and
  after each library call, for a program that waits on them in a loop. Where
  the program has put something else there, as one that takes the machine and
  loads its data over the low bases does, they are left alone until the last
  values shown are back.
  A View in the program's memory has the 68k layout, 18 bytes, and does not
  reach native code (`native_view()`). For the one in `ActiView` that shows the
  program's screens, `MrgCop()` and `LoadView()` make the native call with
  Intuition's View. `InitView()` clears the 18 bytes and sets
  the offsets of a usual display, `DxOffset` 0x81 and `DyOffset` 0x2C. For a
  View of the program's own `MrgCop()` merges nothing, and `LoadView()` leaves
  the display as it is, with a line in the log. Limit: such a View is not shown
  on m68kemu's own chips.
  A ViewPort in the program's memory, 40 bytes in the 68k layout, does not
  reach native code either (`native_viewport()`), which gets only the one of a
  screen or a handle. `InitVPort()` clears the 40 bytes and sets
  `SpritePriorities` to 0x24, `MakeVPort()` succeeds and builds nothing, and
  `LoadRGB4()`, `LoadRGB32()`, `SetRGB4()` and `SetRGB32()` store the colours in
  the ViewPort's ColorMap. That can be one of `GetColorMap()`, where the
  native one behind it is set, or one the program built by hand, `Count` words
  0x0RGB at `ColorTable`, which native code does not get (`native_colormap()`);
  `GetRGB4()`, `GetRGB32()`, `SetRGB4CM()` and `SetRGB32CM()` work on both.
  `WaitBOVP()` waits like `WaitTOF()`, `GetVPModeID()` answers the mode of a
  native ColorMap or `INVALID_ID`, and `ScrollVPort()`, `MoveSprite()`,
  `ChangeSprite()`, `ChangeExtSpriteA()`, `CalcIVG()`, `AttachPalExtra()`,
  `CoerceMode()`, `AllocDBufInfo()` and `CVideoCtrlTagList()` do nothing and
  say so where they have an answer. `VideoControl()` refuses a ColorMap built
  by hand and does not attach a ViewPort of the program's.
  For a program with the chips of a library `MrgCop()` builds a Copper list for
  its View and `LoadView()` gives it to them (`m68kemu_chipsview.c`). The
  colour calls, `ScrollVPort()`, `FreeCprList()`, `WaitTOF()`, `WaitBOVP()`
  and `VBeamPos()` work on that display as well. `LoadView()` sets the program's
  `ActiView` and nothing of AROS, and `RemakeDisplay()` and `RethinkDisplay()`
  bring back the View of its screens (`CHIPSET.md`, section 9). When the
  program supplies a classic planar BitMap in program memory (`SA_BitMap` or
  `CUSTOMBITMAP` with `ns_CustomBitMap`), the bridge uses the opened native
  screen's size for each omitted or non-positive axis. The BitMap must have
  depth 1-8 and cover the resulting rectangle, with both axes at most 16384.
  An interleaved plane must fit the word-rounded width within its own row,
  and successive rows are read at the full stride. If the BitMap qualifies,
  `sc_Flags` includes `CUSTOMBITMAP`, `sc_BitMap` carries its header and plane
  pointers, and `GetBitMapAttr()` answers from that header. Otherwise the bridge
  uses fresh planes. `m68k_screen_bitmap_flush()` compares the planes against
  a last-shown copy at open and at the shared wait hook
  (`m68k_window_flags_in()`), pushing only changed word runs. The native screen
  keeps its own bitmap, so the bridge paints from the top left of the
  program's BitMap, within both the requested rectangle and the native
  screen. The copy can use a BitMap that native Intuition would reject for
  that display. A `CloseScreen()` that native accepts drops the copy and leaves
  the program's planes intact. A window
  gets a 148-byte shadow (`M68K_SIZEOF_WINDOW_SHADOW`) with RPort, WLayer,
  UserPort and WScreen; with `classic_borders` (default, `M68KEMU_CLASSICBORDERS=0`
  turns it off) a window sized from the outside grows by what the decoration
  takes beyond the AmigaOS 3 borders, and the program sees the size it asked for

  `setup_window_shadow()` allocates a cleared copy and fills in the native
  `IDCMPFlags`, size limits, requester count, pens, pointer dimensions and
  offsets, GZZ coordinates and dimensions, and `MoreFlags` at open.
- Gadgets: `AddGList`, `AddGadget`, `RemoveGList`, `RemoveGadget`,
  `RefreshGList`, `RefreshGadgets`, `ModifyProp`, `NewModifyProp`, `OnGadget`,
  `OffGadget`. The program's 44-byte m68k Gadgets are translated into native
  copies kept in `ctx->gadmap`, so `IntuiMessage.IAddress` names the program's own
  gadget; `GFLG_SELECTED`/`GFLG_DISABLED` and prop pots are copied back when a
  message arrives

  `NewWindow.FirstGadget`, `WA_Gadgets` and both add calls follow the
  program's `NextGadget` links. Each mapped gadget contributes one position
  plus any native children recorded by GadTools. List calls start at the
  first child, even when the program starts at the owner. Positive counts
  include the children of every requested gadget, also for the trailing
  refresh in `NewModifyProp`. Negative counts retain their Intuition meaning.
  Add positions expand on entry and add and remove positions contract on
  return. System gadgets keep their native positions in the count.
  `window_gadgets_sync()` writes only the program's addresses into its list.

  A gadget object has no copy. In a window's list it stands for itself, and
  its stand-in carries the program's `NextGadget` link. An open writes only
  `Window.FirstGadget`; the links are the program's own. After an add or a
  removal `window_gadgets_sync()` writes the links in native order. It links
  an object only if the program's old list or the added gadgets name it,
  because the address of an object that died without the bridge can belong
  to a gadget of the system's now. `message_gadget_m68k()` asks the same of
  a gadget that is in the window. One that has left it since the message was
  sent keeps its address until it is disposed; after that `IAddress` is 0.
  A list ends at an object that is there already or still in a window of the
  program. Requesters still take copies.

  `sync_gadget()` copies box, flags and ID of an object into its stand-in at
  creation and after `SetAttrs`, `SetGadgetAttrs` and `DoGadgetMethod`. It
  does not run for `SetDTAttrs`, nor for an `OM_SET` that the program sends
  with its own `DoMethod()` or to a superclass. For an object in the window,
  `gadget_state_out()` also writes two flags with a message that names it.
  `GFLG_DISABLED` is copied for an object of a native class. `GFLG_SELECTED`
  is copied with `IDCMP_GADGETDOWN` and `IDCMP_GADGETUP` of a toggle-select
  gadget, and cleared with `IDCMP_GADGETUP` of any other. An object of a
  program's class gets only the toggle: that class may have written the flags
  itself, but it does not run on the input task, where its native superclass
  takes the click.
  `user_data_out()` stores a `GA_UserData` that the class took, as the program
  gave it. Nothing else writes `UserData`, because the program may.

  The stand-in of a string gadget also has a copy of its `StringInfo`.
  `sync_gadget()` brings it up to date, and so does an `OM_SET` or `OM_UPDATE`
  that the program sends itself or that its class passes on to the superclass.
  `m68k_string_objects_out()` does it for the string gadgets in a window's
  list: when `WM_HANDLEINPUT` returns, with a message of that window when the
  program takes it, and before `CloseWindow`, `WM_CLOSE` and `WM_ICONIFY`.

  The refresh calls, `OnGadget` and `OffGadget` act on the object if it is
  in the list of the window they name, and otherwise on the copy. The new
  `GFLG_DISABLED` goes into the stand-in. `ModifyProp` and `NewModifyProp`
  work on copies and GadTools gadgets only.

  An object that the program disposes while it is in a window it has opened
  is taken out first by `m68k_gadget_detach()`, before any class sees
  `OM_DISPOSE`. If the object is active, this waits for the mouse button
  like any `RemoveGadget`.

  With a requester of the window in A2, shown or installed by
  `SetDMRequest`, and `GTYP_REQGADGET` on the first gadget, `AddGList` adds
  to the requester. It counts positions from `Requester.ReqGadget`, updates
  the program's `ReqGadget` and `NextGadget` links, and extends the sources
  the requester's twin checks when it is shown again. A null or unknown A2,
  or a first gadget without the mark, selects the window list. Both add
  calls return -1 for an A0 that is no window.
- Menus: `SetMenuStrip`, `ResetMenuStrip`, `ClearMenuStrip`, `ItemAddress`,
  `OnMenu`, `OffMenu`. The m68k Menu/MenuItem strip is copied into native
  structures (`ctx->menumap`); `MENUPICK` syncs `Flags` and `NextSelect` back
  to the mapped nodes; a copy needs room in the map for that. For a detached
  GadTools strip, Set and Reset follow the program's `NextMenu`, `FirstItem`,
  `NextItem` and `SubItem` links through the map, and a zero link clears the
  native link. They return `FALSE` for a GadTools item given as the strip, and
  restore the links if the native call fails. `ItemAddress` follows the
  program's strip with the code of the `IDCMP_MENUPICK` message: keep both
  orders identical until queued picks have been consumed.

  On success, `SetMenuStrip` and `ResetMenuStrip` store the program's strip
  address in `Window.MenuStrip` (offset 28) for `ItemAddress`. A null menu
  leaves the attachment and the copy unchanged. A failed replacement after
  detaching the old strip leaves zero, as do `ClearMenuStrip` and `CloseWindow`.
  Only menu calls through the bridge update the field: a native class that
  attaches a strip itself leaves it as it was.
- Images, borders, text: `DrawImage`, `DrawBorder`, `DrawImageState`,
  `PrintIText`, `AutoRequest`, `EasyRequestArgs`; `struct Image`, `Border` and
  `IntuiText` chains are translated per call; plain images handed to native
  classes are cached for the run (`ctx->imgcache[64]`)
- BOOPSI: `NewObjectA`, `DisposeObject`, `SetAttrsA`, `GetAttr`,
  `SetGadgetAttrsA`, `DoGadgetMethodA`, `MakeClass`, `AddClass`, `RemoveClass`,
  `FreeClass`, `NextObject`, `FindClass` (see below)
- Misc: `CurrentTime`, `QueryOverscan`, `GetScreenData`, `GetScreenDrawInfo`/
  `FreeScreenDrawInfo`

**BOOPSI** (`m68kemu_boopsi.c`)

A program's hook is not handed to a native class, which would call its 68k
code as native code, the edit hook from the input handler. On the way to a
native class, including a forwarded superclass call, `native_hook_tags()`
turns `STRINGA_EditHook` and `WINDOW_IDCMPHook` into `TAG_IGNORE`, and a
program hook in `GA_BackFill` (also `LAYOUT_BackFill`) or `WA_BackFill`
becomes the default backfill. `gt_tags_in()` does the same for
`GTST_EditHook` (also `GTIN_EditHook`) and `STRINGA_EditHook` in
`CreateGadgetA` and `GT_SetGadgetAttrsA`. The gadget then edits with the
native default and the program's edit hook never runs. A 68k dispatcher still
receives the program's own tag list. The GadTools slider display function
is a stack call with a separate bridge, described below.

A native object is handed to the program as an m68k stand-in: a 12-byte
`_Object` header whose class is an m68k `IClass` (52 bytes + the class ID), and a
64-byte body mirroring the Gadget fields. Every m68k `IClass` has its dispatcher
hook pointing at vector -30 of the "boopsi" pseudo-library, so amiga.lib
`DoMethod()` lands in `thunk_boopsi_dispatch`, which runs the method on the native
object: `do_method()` handles `OM_SET`, `OM_UPDATE`, `OM_GET`, `OM_DISPOSE`,
`OM_ADDTAIL`, `OM_REMOVE`, the window class methods `WM_OPEN`, `WM_CLOSE`,
`WM_HANDLEINPUT`, `WM_NEWPREFS`, `WM_ICONIFY`, `WM_RETHINK`, and the listbrowser
methods `LBM_ADDNODE`, `LBM_EDITNODE`, `LBM_REMNODE`, `LBM_SHOWCHILDREN`,
`LBM_HIDECHILDREN`; a method that is passed on to a superclass is handled in
`thunk_boopsi_dispatch` itself (`OM_NEW`, `OM_SET`, `OM_UPDATE`, `OM_NOTIFY`,
`OM_GET`, `OM_DISPOSE`). `MakeClass()` gives the program an m68k
`IClass` whose dispatcher it fills in; behind it is a native class whose
dispatcher (`m68k_class_hook`) runs that hook as 68k code with
`M68KEmu_Call68k()`, the method passed in 68k layout; a method the 68k code hands
to its superclass is mapped back to the native method it came from
(`ts->msgstack`). Class libraries (`layout.gadget`, `chooser.gadget`,
`clicktab.gadget`, `radiobutton.gadget`, `speedbar.gadget`, `listbrowser.gadget`
and any other `.class/.gadget/.image`) get m68k bases whose `GetClass`,
`Alloc/Free/Set/GetXxxNode`, `RethinkLayout`, `PAGE_GetClass` and
`FreeListBrowserList` are thunked; label nodes are m68k Nodes standing in for the
native ones, and a native copy of a list of them is built when it is passed to
a gadget.

The stand-in of a string gadget is longer. Behind the body, and behind the data
of a program's class, follow a 36-byte `StringInfo` and copies of the two texts,
all in one block. `SpecialInfo` names the `StringInfo`. It is written once, at
creation, and the copies keep their addresses and their creation-time size.
`Buffer` and `UndoBuffer` name the copies, or the program's own memory if the
class uses that; then nothing is copied. If there is no memory for the longer
block, or no free entry in `bobjs` to record it, `SpecialInfo` stays 0.

For `OM_NEW`, a mapped `GA_Previous` still names the native predecessor.
For a four-byte list head in the program, the bridge gives the class a
temporary native predecessor whose `NextGadget` is NULL or the mapped old
head. If the class links the new gadget and mapping succeeds, the bridge
mirrors its successor at offset zero and writes the new 68k address to the
head as one big-endian long. Failure leaves the head alone. If the
predecessor is an object, the program's links of both are spliced in the
same way. This applies to
`NewObjectA`, including superclass dispatch, and to `NewDTObjectA`, which
forwards its tags to `NewObjectA`. Gadgetclass ignores `GA_Previous` on
`OM_SET` from `SetAttrsA` and `SetGadgetAttrsA`.

Native code can dispose an object of the program without the bridge
seeing it, as a group does with its members. The stand-in then outlives
the object. When a constructor returns, `m68k_object_new()` drops the
stand-in that still names the address and makes a new one, with the new
object's class and a zeroed gadget copy. A stand-in that the object's own
68k class received during the construction names that class, and stays.
If the 68k destructor of the old object is still running, the memory of
its stand-in is left to it and is not freed later. This takes for granted
that a native constructor never returns an object that is already in use.
A 68k class may do so: if it answers `OM_NEW` with an object of another
class, that object keeps its stand-in and everything recorded for it.

An object that has died this way can also still be linked in a window's
native list. `m68k_string_objects_out()` therefore looks each gadget of the
list up in `bobjs` by its address before it reads more than its link. It then
compares the class, `SpecialInfo` and the two buffers with those recorded at
creation, in this order. A buffer may also be missing or be the program's own.
Any other difference leaves the copy as it is: no buffer of such an object is
read, and nothing but its link is used. `strinfo_top` ends the search in
`bobjs`, and while it is 0, because no object ever had a copy, neither a list
nor `bobjs` is read.

For native calls to a program's class, `m68k_class_hook` passes the tag list
and `GadgetInfo` for `OM_NEW`, `OM_SET`, `OM_UPDATE` and `OM_NOTIFY`, the flags
for the latter pair, and the attribute and result storage for `OM_GET`.
`IM_DRAW` carries the RastPort, signed offsets, state and optional `DrawInfo`.
`IM_ERASE` carries the port and offsets. `IM_HITTEST` carries only the point.
`IM_DRAWFRAME`, `IM_ERASEFRAME` and `IM_HITFRAME` add width and height to
their respective messages.

`GM_RENDER` carries `GadgetInfo`, the actual render port and the redraw mode.
`GM_GOACTIVE` and `GM_HANDLEINPUT` pass the information and mouse coordinates,
`GM_GOINACTIVE` the information and abort flag, and `GM_LAYOUT` the information
and initial flag. `method_ginfo()` fills in the domain, pens, `gi_RastPort`
and `gi_DrInfo`. Screen, window, requester and layer use existing mappings
or zero. `DrawInfo` uses the normal screen draw information cache.

`m68k_method_rp()` reuses a mapped RastPort or registers a temporary native
RastPort shadow and copies its state with `rp_state_out()`. The render port
can be a clone distinct from `gi_RastPort`. Graphics calls through
`resolve_rp()` use the exact native port and its layer. Only the call that
created a temporary port or `GadgetInfo` shadow removes it on return.
If a required shadow cannot be made, the native superclass handles the
original message, as it does for calls outside the program's tasks.

**Window layers** (`m68kemu_thunks.c`, `m68kemu_shadow.c`, `m68kemu_boopsi.c`)

`setup_window_shadow()` gives `Window.WLayer` a 160-byte Layer followed
by a 100-byte RastPort. `WLayer->rp` and `Window.RPort` name the same
port, whose `Layer` points back. Each address resolves independently.
Failure to register either half unwinds the block. The ordinary open
path closes the native window on failure and drops its growth record and
copied check image. A class still owns its window and can retry through
`WINDOW_Window`.

Before registering either address, `m68k_layer_shadow()` evicts twins
created by late draws in the recycled block. A copied port resolves its
Layer only through a paired or generated Layer entry. `DeleteLayer`
refuses the address of a borrowed layer.

A layer that the program makes on a `Layer_Info` from `NewLayerInfo()`,
or on the one in a Screen copy, gets such a pair as well. It owns itself:
`m68k_program_layer_shadow()` records the pair's own address as its
owner, so no window or screen finds or releases it. `layer_finish()`
writes the addresses that the program gave into `LayerInfo`,
`SuperBitMap` and the port's `BitMap`, once. A second BitMap that native
code did not get reads zero, and so do `front` and `back`. All six
constructors return the address of the pair. A record in
`ctx->program_layers` holds the native layer and its native `Layer_Info`,
which is only compared. `DeleteLayer` makes the native call for such a
layer and ends the pair and the record only if layers deleted it: a layer
with children is refused and works on. If there is no space for the pair,
the constructor deletes the new layer again, without a backfill on the
layer or on a `Layer_Info` from `NewLayerInfo()`, and returns zero.

On a `Layer_Info` from `NewLayerInfo()` the program can use a planar BitMap
that it built itself. `layer_header()` reads it when the layer is created
and makes a native header over the same planes. A plane that is zero, or
not wholly in program memory, becomes NULL there, and native code skips it.
A plane of `ffffffff` stays as it is: native code takes it as all ones.
Native layers keep a hidden layer behind the others, with the BitMap and
the size of the first creation, until the `Layer_Info` goes, and cut later
layers to that size. A record in `ctx->program_lists` therefore holds one
header for all layers of the list and the largest BytesPerRow and Rows that
it had. `layer_own_bitmaps()` accepts another BitMap only when no layer is
left, and one with planes only if neither value is below the largest.
`DisposeLayerInfo` frees the header after the native call, unless a layer
is left: that one still names it.

A program's own backfill hook on such a list becomes `LAYERS_NOBACKFILL`,
for the layer and for the list, so the picture under a new layer stays. The
records keep the program's address, and `InstallLayerHook` and
`InstallLayerInfoHook` return it as the previous hook.

Two kinds of layers have no pair and no record, and keep the plain copy or
the handle that they had before: every layer on a `Layer_Info` that the
program set up with `InitLayers()`, and a layer over the program's own
bytes on a screen's `Layer_Info`, for which see the exception for
`LAYERS_NOBACKFILL` under [Known Limitations](#known-limitations).

`m68k_layer_shadow()` seeds the drawing state once. `layer_fields()`
refreshes the bounds, flags and scroll offsets, for a layer that the
caller has from the same call. The port's BitMap is the one in the copy
of the window's screen, or of the screen whose title bar it is, set with
the pair. These two links lead out of a pair. `Layer.Window`, LayerInfo,
SuperBitMap and the layers in front and behind read zero, as their
copies can go while the pair stays. There are two exceptions in a
borrowed pair. `front`
answers a depth call until the next library call, below. The title bar of
a screen that the program opened names the Layer_Info in the program's
Screen copy, which goes at the same time. Library calls on that address
reach the native Layer_Info. Its fields are zero and its lock is private
to the program, as said below. `Screen.BarLayer` and the clip
rectangles of a refresh have owners of their own, below. The bridge
leaves DamageList, ClipRegion, SuperClipRect and BackFill clear.
Scroll offsets and the port's Layer and BitMap are one-way snapshots.
Normal pen and text edits use the RastPort bridge. The bridge reuses
drawing history slots from released pairs before evicting a live entry.
A full table can still lose an edit on eviction.

`Layer.Lock` in the pair starts as a free 68k semaphore.
`m68k_layer_shadow()` sets it up once, when it makes the pair, and no
refresh writes it, as the program may hold it then. It has no native
semaphore behind it, so it works among the tasks of the program only. It
goes with the pair, for a window at `CloseWindow()`. Tasks that are queued
on it then are not woken.

The Layer_Info in the Screen copy that `OpenScreen()` gives the program
works the same way. `open_screen()` clears it and sets up its `Lock` as a
free 68k semaphore, private to the program. All its other fields are zero
and stay zero, and nothing writes there later. A library call such as
`LockLayerInfo()` on its address reaches the native Layer_Info, so it does
not take this lock. The generated copy of a screen is different: each
refresh writes a snapshot of the native fields there, the lock included.

The layer copy of a child window, one with a parent, is left as the open
made it: `rp`, the bounds, the lock, and zero in all other fields. The
child's layer is placed in its parent's layer, which the child's fields do not
give, so nothing could keep its bounds current without a layer call, and
newer values in other fields would not match them. The native origin of
a layer that was scrolled and moved is its new bounds less its new
scroll offsets, for one. The refresh calls and `IDCMP_REFRESHWINDOW` do
not show their flags and rectangles in it: a program that redraws its
whole window is clipped by the native layer. Setup tests
`Window.parent`, which Intuition sets at open only, and notes the answer
as `child_window` in the record of the window. `m68k_layer_shadow()`
copies it to the records of the pairs made for that window.
`shadow_register()` clears a slot before it fills it, and a record that
moves to a vacated slot takes its own value along, so a later window at
the same address does not inherit it.

The Intuition and GadTools refresh calls copy the native Layer flags on
return and publish or hide the clip rectangles. They do not copy the
bounds, and leave the layer copy of a child window alone. An
`IDCMP_REFRESHWINDOW` message sets `LAYERREFRESH` in the copy,
so that a program can test it before it draws. The message proves that the
layer had damage when Intuition sent it, not that it still has: a program
that has repaired it since sees the flag until `BeginRefresh`, which writes
the flags of the layer and publishes no rectangles if nothing is left. The
bridge does not read the layer on delivery, nor while it polls the window
flags: a window's entry can outlive the window. The other layer flags can
be old until the next refresh or layer call. Only `WFLG_WINDOWREFRESH` changes in the window
flags and their saved copy during these calls and message delivery.
Pending edits to `RMBTRAP` and `REPORTMOUSE` survive.

A successful `BeginRefresh` or `BeginUpdate` exposes the locked damage
ClipRects in native list order, with screen coordinates. `InstallClipRegion`
can replace the list during an update. The bridge holds the layer lock
while copying the replacement. A nonzero `lobs` marks an obscured rectangle.
Its value is the borrowed layer address and gives no information about
which layer covers it. Composited surfaces can draw their whole damage
and report zero. BitMap stays zero.

EndRefresh and EndUpdate clear the list pointer. The program heap block
is reused until it needs to grow or the layer copy is released. An empty
list, a failed begin or insufficient memory leaves the pointer zero.
If allocation fails, the program can see `LAYERREFRESH` with no rectangles.
Calling `EndRefresh(TRUE)` then clears damage the program never drew.
The bridge skips native `EndUpdate` unless the layer is updating, so a
failed begin or a failed restart in `InstallClipRegion` keeps the regular
ClipRects. `SwapBitsRastPortClipRect` only logs, because the published
ClipRects have the program's layout and no BitMap.
LockLayer and LockLayerRom alone expose no list. DamageList stays zero.

Intuition holds LayerInfo and the layer across a refresh. The emulator
can yield the program lock between calls. A second task drawing into
the same window can wait for the layer while holding the program lock,
preventing the refreshing task from reaching EndRefresh. Copying the
list adds work under the existing lock and more programs can now enter
this path. The lock order and yield rules are unchanged.

`MoveWindow` and `SizeWindow` refresh the bounds when
`sync_window_box()` finishes polling. `window_layer_box_out()` works
them out from the window's own fields and does not read the native
layer. The bounds in the layer copy of a child window stay as at the
open. A change to one window field ends the wait, so the layer may still
be moving. Polling holds the program lock for up to 50 ticks.

`ChangeWindowBox` and `ZipWindow` return without polling. The program
still sees the previous box until the bridge converts an
`IDCMP_NEWSIZE`, `IDCMP_CHANGEWINDOW` or `IDCMP_REFRESHWINDOW` message
for that window. Conversion copies the current native box, borders, GZZ
dimensions and, except for a child window, the layer bounds. Every
converted window message updates both pairs of mouse coordinates.

After `SizeWindow`, the window copy keeps its previous GZZ sizes until
the bridge converts one of those messages for that window. After the
user drags the window to move or resize it, the copy keeps its previous
box until the bridge converts one of those messages for that window.

As at open, the bridge subtracts the extra border space from the outer
size. `ChangeWindowBox` passes the requested dimensions through unchanged,
so reusing the reported size after each message can shrink a grown window.

`CloseWindow` and `FreeSysRequest` release a window's pair before they
destroy the window's copy. `m68k_layer_release()` finds it by the recorded
program address of the window. No other close releases it. When
`window.class` has closed a window in `WM_CLOSE`, `WM_ICONIFY` or
disposal, `window_unmap()` destroys the window's copy, but a program
dispatcher around that call can still read the pair through addresses it
saved. The pair keeps its block and its entries until the program ends.
The entries name a native layer and port that are gone, so drawing
through that port is an error of the program that nothing catches. As
the address of the window's copy can be given out again,
`m68k_layer_disown()` clears the recorded address, so no later window or
screen finds or releases the pair. The bridge cannot see every close:
other native code can close a window that the program knows. The record
of the window then stays as well.

A kept pair, and such a record, can meet a new window at the same native
address. A window that the bridge copies always gets a pair of its own.
Every lookup that has a native layer in hand goes through
`m68k_layer_pair()`. The pair of a window answers only if the window
that its owner's record maps is the one the layer names. Otherwise its
own layer is gone, and `layer_retire()` marks both of its records
`saved_addr_only`: the program's addresses still resolve, but no lookup
by native address gives them, and no refresh writes into the kept block.
`m68k_layer_disown()` marks them at once at a class close, and
`layer_supersede()` when a new pair is made for the layer. The pair of a
title bar has a screen as its owner and is not held to that rule: it is
released with the screen's hold on it. The window record has no such
mark, so that lookup still finds the old window copy first, and an
object's answer gives that copy.

`DisposeLayerInfo`, and a `CloseScreen` or `CloseWorkBench` that
succeeds, can leave layers of the program behind. Native code keeps them,
as nothing deletes them. `m68k_program_layers_dead()` retires their pairs
and also takes the native pointer out of the entry of the Layer, so the
program's address gives no native layer, and never the bytes there. The
thunks that take a layer then return zero without a native call. The
port loses its entry and becomes a RastPort of the program over an empty
BitMap. The copy keeps its block, its Lock, which another task can hold
or wait for, and in `rp` the address of that port. A program that goes on
drawing through the layer then draws nothing. The rest of the copy reads
zero. The record is freed, since the next `Layer_Info` can have the same
native address. `DisposeLayerInfo` also drops the handle, so the thunks
that take a `Layer_Info` get NULL for it and return zero too.

If a layer went away unseen and the program made a new one at the same
native address, the new pair has retired the old one. `DeleteLayer` on the
old address only drops its record and returns zero.

Limit: `native_to_m68k()` with type 0, for a pointer that an attribute
or a method returns, has a bare address and cannot tell that it is a
layer, so it does not check the owner. After a close that the bridge did
not see, it can still give the kept copy for a native address that is
used again, as it gives a stale copy of any structure. That ends when a
lookup with the new layer in hand, or a new pair for that layer, retires
the kept one. If only the address of the port is used again nothing
retires the pair: `m68k_method_rp()` makes a port of its own, but a
lookup without a type goes on giving the old port.

**Screen bars** (`m68kemu_shadow.c`, `m68kemu_thunks.c`)

`m68k_screen_bar()` publishes one borrowed pair through every mapped
alias of the same screen. The program's own screen holds the pair until
close or replacement. For a foreign screen, `screen_bar_ref()` counts the
visitors, including the locks taken for a public screen list. Balance each
lock with its unlock. The final release clears BarLayer and retires the
pair before the native visitor lock goes away. A snapshot alone gets a
zero BarLayer, and so does one that the program reached through a window
on the screen: the window can close where nothing tells the bridge, and
the pair would then outlive the screen. `m68k_same_screen()` matches the
owner of a pair among the copies of a screen, and never a window that was
once at the screen's address.

`ShowTitle` sets or clears `SHOWTITLE` in the `Flags` of the copy that
`OpenScreen` gave the program, from the `BOOL` in D0. Intuition changes
the native flag later on a task of its own, and nothing else writes that
field after the open. The generated copy of a screen takes the native
flag each time a call returns the screen. A `ShowTitle` by another
program is not seen in the program's own copy.

**Depth calls** (`layer_answer()` in `m68kemu_thunks.c`)

Programs call `WindowToBack` or `WindowToFront` and then read
`WLayer->front` in a loop until it changes. Intuition does not move a
backdrop window, and the pair does not follow the order of the layers, so
the call answers instead. For a backdrop window that the program opened on
a screen that it opened, `front` becomes the pair of the title bar if
`SHOWTITLE` is set in the program's Screen copy, else zero. Whether it is
a backdrop window comes from the native flags that the bridge last wrote
(`M68K_WIN_FLAGS_SYNC`), as programs edit the flag in their copy. Nothing
native is read.

The answer lasts until the next library call of the same task. Both CPU
cores start one in `handleLineA()`, which calls `m68k_layer_answer_call()`.
A call from an interrupt server or a software interrupt that borrows the
task does not end it, as the task may not have read it yet. Nor does a call
with an interrupt level in `SR`, as a handler that the program wrote into
an autovector has no other mark. So the program's own calls at a raised
level leave the answer too. Each task state has the address of the `front`
that holds its answer, or zero:

- The dispatcher ends the answer before a depth call starts, and
  `layer_answer()` ends one that is still there, as in a depth call from an
  interrupt. So a task has one at most.
- `layer_answer()` makes every other task forget the pair first, also when
  it writes zero. The task that asked last ends the answer.
- `m68k_layer_release()` makes every task forget a pair that is about to
  go, so the address never names a block with another use. It also clears
  each `front` that leads to that pair, in kept pairs too.
- `m68k_ts_drop()` ends the answer of a task that ends.

A task without a state of its own gets no answer.

`CloseScreen` preserves mappings on refusal. On success,
`screen_forget()` splices each alias out of the published NextScreen
chain, makes the successor of a removed head the new `FirstScreen` and
drops the bar, the aliases and their embedded Layer_Info, ViewPort and
RastPort entries. `CloseWorkBench` requires the public Workbench node to
match the ColorMap and BarLayer from `GetScreenData`. A missing or
mismatched node returns FALSE. The bridge drops the list lock before
native close and retires the identified screen on success.

**layers.library** (`m68kemu_thunks.c`)

The manual depth, move, size, scroll, clip, shape, scale, visibility
and BeginUpdate/EndUpdate calls refresh the paired copy after the
native call, unless it belongs to a child window.
`MoveLayerInFrontOf` refreshes both arguments. A refused
shape callback still returns zero without a native call. No refresh walks
the layer stack.

`WhichLayer` returns the existing window or bar pair and refreshes it,
with the same exception. A hit on a window thus gives the address in its
`WLayer`. The border of a GimmeZeroZero window and a requester have a
layer of their own that names the window. A hit on one that names a
mapped window gives the plain generated copy, whose `rp` is zero, so a
program gets no port for it to draw through or to copy. The address in
the layer is only compared with the entries: the window can have closed
where the bridge did not see it. A hit on an unmapped window, on a bar
without a live pair or on any other layer the bridge cannot place
returns zero. Nothing tells the bridge when to retire a plain copy.
A hit on a layer that the program made returns the address its creator
gave. The standalone copy of a layer without a pair receives no paired
writes.

**graphics.library** (`m68kemu_thunks.c`)

- RastPorts: `resolve_rp()` returns the native RastPort behind a shadow, or
  gives a RastPort in the program's own memory (`InitRastPort` on its own BitMap)
  a native twin (`SHADOW_OWNRP`, counted in `ctx->num_own_rps`) whose fields are
  copied in before each call and back afterwards (`rp_state_out()`: pens, draw
  mode, pen position, font, text metrics); when `ctx->num_own_rps` is nonzero,
  `M68KEmu_HeapFree()` calls `m68k_own_rps_freed()` to evict and free twins
  whose guest memory was released (also freeing any `RP_Extra` owned by the
  twin), and `M68KEmu_DestroyContext()` calls `m68k_own_rps_cleanup()` to free
  all remaining `SHADOW_OWNRP` entries in `shadow_map[]`. Limit: a RastPort on
  the stack or in the program's static data never passes through
  `M68KEmu_HeapFree()`, so its twin stays until the context ends and a later
  structure at that address still resolves to it. The twin's BitMap is empty
  (no rows, no planes) when the BitMap field is 0 or holds an address that
  `m68k_bitmap_in()` does not resolve, and its Layer is the one the program
  named. Nothing is looked up through that Layer. Limit: such a port draws
  nothing on the visible parts of its Layer. Where a graphics.library call
  draws on hidden parts, it still uses the BitMaps of their ClipRects. The
  write mask of the RastPort counts there, on a truecolor screen too, where a
  port with the screen's BitMap ignores it
- Fonts of the program's own: a `struct TextFont` that a program filled in
  itself gets a native twin (`struct M68KOwnFont`, the list `ctx->own_fonts`).
  `own_font_in()` copies the fields and turns `tf_CharLoc`, `tf_CharSpace` and
  `tf_CharKern` into the host's byte order; the glyph bits are read from the
  program's memory. `SetFont` and `FontExtent` bring the twin up to date, a
  RastPort in the program's memory does when its `Font` field names another
  font than before, and `rp_state_out()` writes the program's own address back.
  A font whose tables or rows leave the program's memory is refused, and
  `SetFont` then leaves the port as it is. A single glyph that does gets no
  width. `CloseFont` passes on only fonts that the program opened.
  `m68k_own_rps_cleanup()` frees the twins and gives the ports of windows and
  screens left open the system's font. Limits: a change to the tables shows
  after the next `SetFont`, a ColorTextFont is drawn in one colour, and
  `AddFont`, `RemFont`, `ExtendFont` and `StripFont` still pass the program's
  memory to native code
- BitMaps: `m68k_bitmap_in()` accepts a native BitMap (shadow or handle), a
  screen's `sc_BitMap`, or planes in the program's memory, for which a native
  planar BitMap is built; `BltBitMap`, `BltBitMapRastPort`,
  `BltMaskBitMapRastPort`, `ClipBlit`, `BltTemplate`, `AllocBitMap`, `InitBitMap`,
  `InitRastPort`, `GetBitMapAttr`, `UpdateBitMap`, `ChangeVPBitMap`.
  `FreeBitMap` frees only the guest BitMap that `AllocBitMap` returned, with
  its registry entry and its guest structure; any other argument is not passed
  to the native call. `AllocRaster` reads the width and the height as words.
  This is a choice: the SFD file of the NDK has words, and so has the GCC
  inline header, and a program compiled with that one may leave the upper half
  of each register dirty, while the autodoc and the headers of the NDK have
  longs. Limit: a width or height that does not fit in 16 bits is cut, and the
  plane is smaller than the program asked for. `FreeRaster` takes 16 bits for
  both in the autodoc as well. `UpdateBitMap` forwards only HIDD BitMaps
  (`HIDD_BM_PAD_MAGIC`), refreshes mirrored screen planes via
  `planar_refresh()`, and ignores non-HIDD planar BitMaps and NULL.
  `ChangeVPBitMap` forwards only a native ViewPort (handle or type-6 ViewPort
  shadow), a native HIDD BitMap (including a screen's `sc_BitMap`), and a
  native DBufInfo handle, ignoring structures in program memory, shadows of
  other types, non-HIDD planar BitMaps, and NULL (handles are untyped, so a
  handle of the wrong type cannot be told apart)
- Text and fonts: `Text`, `TextLength`, `TextExtent`, `TextFit`, `SetFont`,
  `OpenFont`, `AskFont` (and diskfont `OpenDiskFont`, `AvailFonts`,
  `NewFontContents`, `DisposeFontContents`); `TextAttr` is read from the
  program's memory, `TextExtent` written back, `AvailFonts` fills a native
  scratch buffer and translates records, names, and `TA_DeviceDPI` tags into
  the 68k layout (writing the longest prefix that fits on shortage, or count 0
  on bridge failure), and `NewFontContents` validates `fontName` within
  `MAXFONTNAME`, copies the header, entries, and non-indirect embedded tags into
  program memory (disposing the native copy immediately), and records each copy so
  `DisposeFontContents` frees only bridge-owned copies
- User Copper lists: `UCopperListInit`, `CWait`, `CMove`, `CBump`,
  `FreeCopList` and the user lists of `FreeVPortCopLists` work on the program's
  own `UCopList`, `CopList` and `CopIns` structures, in its heap and in the 68k
  layout. Nothing of them reaches native code except the display's side of a
  native ViewPort in `FreeVPortCopLists`, which frees the `UCopList` too.
  With the chips of a library `MrgCop()` merges the lists of a View's
  ViewPorts. Limit: on a screen of AROS such a list changes nothing, so colour
  changes and splits that a program makes with it are missing
- Area fill: `InitArea`, `InitTmpRas`, `AreaMove`, `AreaDraw`, `AreaEllipse`,
  `AreaEnd`, `Flood` with native `AreaInfo`/`TmpRas` twins; `PolyDraw`
- Regions: `AndRectRegion`, `OrRectRegion`, `XorRectRegion`, `ClearRectRegion`
- Colours: `LoadRGB4`, `LoadRGB32`, `SetRGB4`, `SetRGB32`, `SetRGB4CM`,
  `SetRGB32CM`, `GetRGB4`, `GetRGB32`; `ObtainBestPenA`, `ObtainPen`,
  and `ReleasePen` count successful obtains per `(ColorMap, pen)` (up to
  `M68KEMU_MAX_PENS` distinct pairs), `CloseScreen()`, `CloseWorkBench()`, and
  `FreeColorMap()` forget records for a `ColorMap` that is going away via
  `pens_forget()`, and `M68KEmu_DestroyContext()` releases any pens still held
  on open screens under `LockIBase(0)`; display info: `GetVPModeID`,
  `FindDisplayInfo`, `GetDisplayInfoData`
- `VideoControl` (-708) writes each native SET or CLR reply into the program's
  original GET item, even if another tag caused an error. It pairs the native
  array with `m68k_next_tag()` across `TAG_MORE`, `TAG_IGNORE` and `TAG_SKIP`.
  Scalars and NULL pass through. `VTAG_VIEWPORTEXTRA_GET` returns a shadow
  with signed `DisplayClip` bounds, `Flags`, `Origin` and the ViewPort link.
  `VTAG_ATTACH_CM_GET` reuses a screen's embedded ViewPort or creates a
  ViewPort shadow. Normal and coerced display info use `FindDisplayInfo` handles
- `Move`, `Draw`, `RectFill`, `ScrollRaster`, `SetAPen`, `SetBPen`, `SetDrMd`,
  `SetABPenDrMd`
- GELS (VSprites, Bobs, AnimObs): the bridge has no native counterpart for a
  program's GEL list, so nothing is drawn and no collision routine is called.
  `InitGels` links the head and tail VSprites and the `GelsInfo` in the 68k
  layout, in the program's memory, and refuses odd, overlapping or
  out-of-memory structures, and structures below 0x400 while the low-memory
  guard is on. It clears the first entry of the collision table when
  `GelsInfo` points at one inside the program's memory. The other fourteen
  calls (`AddBob`,
  `AddVSprite`, `DoCollision`, `DrawGList`, `InitMasks`, `RemIBob`,
  `RemVSprite`, `SetCollision`, `SortGList`, `AddAnimOb`, `Animate`,
  `GetGBuffers`, `InitGMasks`, `FreeGBuffers`) are ignored and never reach
  native graphics: `InitMasks` and `InitGMasks` compute no masks and
  `GetGBuffers` returns FALSE

**cybergraphics.library**: the `LBMI_` tags of `LockBitMapTagList` are result
cells. Native fills cells of its own, and the thunk then writes each value
to the program's cell as a big-endian long. `LBMI_BASEADDRESS` is given as a
program address when the pixels lie in the program's memory. When they do
not, the lock is released again and the call returns NULL: the program has
no address for a native pixel buffer.

**gadtools.library**: `CreateGadgetA`, `FreeGadgets`, `CreateContext`,
`GT_SetGadgetAttrsA`, `GT_GetGadgetAttrsA` build native gadgets and give the
program a 44-byte m68k mirror of each (in `gadmap`, flagged `gt`);
`STRING_KIND` and `INTEGER_KIND` gadgets also get a 68k `StringInfo` mirror
with `Buffer` and `UndoBuffer` in `SpecialInfo`, synced on creation, attribute
updates, `GT_GetGadgetAttrsA` (returning the 68k `Buffer` for `GTST_String`),
and `IntuiMessage` delivery, and freed with the gadget in `FreeGadgets`.
`GTST_String` returns 0 if the mirror could not be allocated. The mirror
keeps its creation-time `MaxChars` and stops updating while either native
buffer pointer differs from the one recorded at creation.
Values flow from native to 68k only. Writing `Buffer` or `LongInt` and
refreshing has no native effect. `Extension` and `AltKeyMap` stay 0.
The contents are a snapshot from the last successful message or attribute sync.

`CreateGadgetA` returns the last native gadget it creates. At creation
`gt_mirror()` records the first child and the number of unmapped gadgets
between the previous gadget and that result. A level display precedes its
slider. The increment and decrement arrows precede their scroller. A
listview has both arrows and the scroller before it. A show-selected string
has its own mirror. Relinking moves each prefix with its owner and cuts
the link after the last requested owner. Classic copies have no prefix.
Removal keeps detached GadTools groups linked across released classic
copies and cuts the link back into the window. `FreeGadgets` follows the
program's links from the given gadget. It collects the GadTools groups,
joins them for the native call and steps over classic gadgets and objects,
which are not GadTools' to free. A native link may lead to an object that
the program has disposed since. The walk ends at a gadget without a native
successor, where a removal cut the list.

For `SLIDER_KIND`, `gt_tags_in()` reserves a 68k gadget before installing
the native bridge for `GTSL_DispFunc`. During `CreateGadgetA` the bridge
finds the pending registration by task. Its first stack argument is the
address that creation will return. The mirror already contains `GadgetID`,
`UserData` and the geometry from the program's `NewGadget`. On success
`gt_mirror()` fills the same block from the native slider and links it
into the list. Later calls find the registration by native slider. The
second stack argument holds the sign-extended level. The bridge reads D0
as a signed long. Failed creation releases the reservation and removes
the pending registration. `FreeGadgets` and context teardown remove live
registrations.

The bridge supports numeric results only. With a display function and a
`GTSL_LevelFormat` containing a C or BCPL string conversion (`%s` or `%b`,
including modifiers), GadTools receives no function and a static `%ld`
format for the plain level. An escaped `%%` is literal. The same fallback
applies if a non-null format cannot be read as a terminated string in
program memory. The native level text passes a single `ULONG` to `RawDoFmt`,
which cannot supply a native string pointer on 64-bit targets.
`GT_SetGadgetAttrsA` can change the level. Both the display function and
the slider's level format are fixed at creation.

Creation, updates and knob drags use the bounded input callback CPU and
stack under the program lock. A program task already holds the lock.
The input task tries it once without waiting or publishing itself as
`ThisTask`. Context teardown takes the lock and removes the registrations
before freeing the CPU.

`gt_tags_in()` rebuilds `GTLV_Labels` as a native Exec list on every attachment,
including reuse of the same program address. Each gadget keeps its own nodes
and copies of the names until replacement, detach, `FreeGadgets` or context
teardown. Detach with `~0` before editing, then attach again to show changes.
`NULL` clears the list. An attached empty list keeps its identity.
`GT_GetGadgetAttrsA` returns the program address for an attached list,
`~0` after detach and zero after clearing. `GTLV_ShowSelected` resolves a
`STRING_KIND` mirror to its native gadget and preserves `NULL` and `~0`.

`CreateMenusA`, `FreeMenus`, `LayoutMenusA`, `LayoutMenuItemsA` build the strip
natively and mirror it item by item with the `UserData` slots
(`ctx->gtmenus[M68KEMU_MAX_GTMENUS]`); `ctx->menustrips[]` records strip
ownership explicitly and `FreeMenus()` detaches any window still carrying the
strip with `ClearMenuStrip()` before freeing the native menus; `GT_GetIMsg`,
`GT_ReplyIMsg`, `GT_FilterIMsg`,
`GT_PostFilterIMsg`; `GetVisualInfoA`/`FreeVisualInfo` return handles.
`FreeMenus` clears `MenuStrip` in every attached Window copy before freeing the mirror.
A titleless text or bar-label result is an item or sub-item list for
`LayoutMenuItemsA`. Both layout calls synchronize detached GadTools links
and copy back geometry and flags even after partial native layout.
`LayoutMenuItemsA` translates `GTMN_Menu` for a mapped GadTools title only.
Items retain a valid translated `GTMN_TextAttr` while their text uses it.
The program must keep the font name alive.
`CreateMenusA` returns zero when the result table, the node map or the heap
cannot hold the mirror, and releases the partial mirror and the native result.
Pass the original result to `FreeMenus`. It detaches every tracked window
whose native strip uses any part of that GadTools allocation, cuts incoming
native links and frees only that allocation and its mirrors. The program
maintains its own links.

**iffparse.library** (`m68kemu_thunks.c`): `AllocIFF()` creates a 12-byte
`IFFHandle` in guest memory. `InitIFFasDOS()` and `InitIFFasClip()` select
which kind of live handle `OpenIFF()` accepts in `iff_Stream`. The bridge
preserves the opened stream through internal buffering and writes back
`iff_Depth` and `iff_Flags`. Before opening a DOS stream the program may
change `IFFF_FSEEK` and `IFFF_RSEEK`. The `OpenIFF()` argument selects read
or write mode, and the library owns the remaining flag bits. The four chunk
I/O calls check the full guest buffer, including the low-memory write guard
on reads. `IDtoStr()` checks its five-byte output span and returns its guest
address. The single-chunk registrations require a bridge `IFFHandle`.
`PropChunks`, `StopChunks`, and `CollectionChunks` copy big-endian `(type, id)`
longs to a native array, return zero for non-positive counts, and refuse
out-of-bounds arrays with `IFFERR_NOMEM`.

`CurrentChunk`, `ParentChunk`, `FindPropContext`, `FindProp`, and
`FindCollection` return guest copies tied to the owning `IFFHandle`. Parser
and chunk I/O calls refresh held `ContextNode` copies. Parsing and popping
drop copies whose native records are no longer found. Close, free, and
teardown release the remaining copies. `AllocLocalItem()` gives custom items
guest data via `LocalItemData()`. Stores accept unlinked bridge items with
custom identifiers and, for `StoreItemInContext()`, a live context of the
same `IFFHandle`. The bridge purge hook releases stored items and their
copies. Native parser items and custom guest hooks are private to their
respective sides of the bridge. `InitIFF()` installs no stream hook,
`EntryHandler` and `ExitHandler` return `IFFERR_NOHOOK`, and
`SetLocalItemPurge()` leaves the bridge's purge hook in place.

A FileHandle from `Open()` counts as live while its record in `ctx->files`
has the token it had at `OpenIFF()`. Any other stream counts as live while
its handle slot holds the same native stream and has not been released
since: every release of a slot (`m68k_bptr_drop()` and the lock releases in
`m68kemu_runtime.c`) counts in `ctx->handle_releases[]`. When the program closed the stream before
`CloseIFF()`, the bridge puts its own stream hook in with
`InitIFF(iff, 0, hook)`; that hook answers every command with success, so
native `CloseIFF()` pops the contexts (and purges their items) without
touching the closed stream. The stream's own hook and the program's flag
bits go back afterwards, and the handle opens again on a new stream. The
limit: while the library buffers a chunk of unknown size (a DOS stream
without `IFFF_RSEEK`), the pop that ends the chunk writes the buffer to
the stream and no library call drops it, so then the contexts stay and the
handle refuses every call but `FreeIFF()`.

At context teardown `m68k_iffparse_cleanup()` calls `CloseIFF()` on a live
stream and closes a dead one the same way as above. It frees all remaining
guest `IFFHandle` copies and their native handles, then closes leaked
clipboard handles. `CloseClipboard()` takes only a handle from
`OpenClipboard()`.

**asl.library**: `AllocAslRequest`, `AllocFileRequest`, `AslRequest`,
`RequestFile`, `FreeAslRequest`, `FreeFileRequest`, `AbortAslRequest`, and
`ActivateAslRequest` back each `FileRequester`, `FontRequester`, and
`ScreenModeRequester` with a program shadow in containment (`ctx->asl_requesters`).
After allocation and after every request (accepted or cancelled), public numeric
fields and `UserData` (when set by tag) are written into program memory; each
bounded string copy (`ASL_STRING_LIMIT` 4096) keeps its existing program block and
address when the block still holds the same text as the native
string, and is replaced only when it differs. Multiselect `fr_ArgList` `WBArg`
arrays (sized for the real
`fr_NumArgs` count, preserving `NULL` `wa_Name`) and their borrowed drawer-lock
handle (`m68k_lock_borrowed()`) are replaced only on an accepted request and
left intact across a cancelled request; old blocks and borrowed handles are
retired via `m68k_lock_retire()` after an accepted request (the handle stays
when the new selection has the same native lock), at `FreeAslRequest()`, or at
context teardown. The borrowed handle stays while another requester still
uses the same native lock. Retirement leaves any program-owned lock handle
intact. DOS calls such as `Examine()` accept the borrowed `wa_Lock`;
`UnLock()` refuses it unless the program also holds the lock as its own. New
allocations and lock borrows are staged before swapping, so an
out-of-memory or handle-table failure returns `FALSE` with
`ERROR_NO_FREE_STORE` while keeping previous shadow values and the bridge's
string blocks intact; on an accepted request whose sync fails, the previous
`fr_ArgList` is still cleared because native ASL has already released that
requester's hold. The same retirement rule applies (on a cancelled request
`fr_ArgList` and its borrowed lock stay intact). `m68k_to_native_asl_taglist()`
converts ASL tags explicitly: numeric tags stay raw regardless of value,
string tags require a NUL terminator inside program memory (unterminated ones
are dropped), object
tags (`Window`, `Screen`, `Locale`) resolve through shadows or handles and are
dropped when they do not,
`ASLFO_FrontPens`/`ASLFO_BackPens` and `ASLFO_MaxFrontPen`/`ASLFO_MaxBackPen`
(default 32, matching native ASL) are tracked per `FontRequester` across
`AllocAslRequest()` and later `AslRequest()` calls so any table whose effective
count exceeds program memory is dropped (or cleared in native ASL when a later
call raises the count), and program hook/filter tags, 68k-layout tags
(`ASL*_TextAttr`, `ASLFO_ModeList`, `ASLSM_CustomSMList`), and host-endian
`ASLFR_GetSort*` out-pointers are stripped. Without the program's
hook and filter functions the requester applies only the native filters
(patterns, icon rejection), and a shared-IDCMP window is not refreshed while it
is open. The native `AslRequest()` call holds the bridge
lock, so other 68k tasks of the program wait and `AbortAslRequest()` or
`ActivateAslRequest()` from another task cannot act while the requester is open
(as before). Only tracked requester addresses reach native ASL, and unfreed
requesters are released by `m68k_asl_cleanup()` on context teardown.

**utility.library**: the tag item functions (`FindTagItem` .. `FilterTagItems`,
12 functions in `m68kemu_tags.c`) work directly on tag lists in the program's
memory; `CallHookPkt` calls a 68k hook; `SDivMod32`, `UDivMod32`, `SMult64`,
`UMult64` return their second result in D1; `Amiga2Date`, `Date2Amiga`,
`CheckDate` translate `ClockData`; `ToUpper` and `ToLower` read a byte.

**locale.library**: `FormatDate` and `FormatString` use the character-hook
mechanism (the native call collects the characters; a 68k stub run through
`tail_pc` calls the program's hook once per character, NUL included).
Each call keeps its hook, object, result and bounded text in a separate
block so a hook can format again and other tasks can format concurrently.
The stub frees the block after the hook returns from the closing NUL.
It takes the first zero character as the closing one, so `%c` with a zero
argument ends delivery there. Native locale continues to the end of the
format.
If the hook never returns to the stub, the block stays allocated in the
program's heap until the context ends. If the allocation of the block or
of the shared routine fails, or gives a span that does not lie whole in
program memory, the thunk writes nothing there, skips the hook and returns
its usual result. A damaged heap that gives a span inside program memory is
not detected.
`FormatString` reads its template with locale's own grammar (positions
`%n$`, lengths `l`, `ll` and `i`), lays the arguments out by position in the
program's stream and in a native one, returns the program's stream behind the
highest position, and does not format a template with `%b`, `%L` or mixed or
missing positions; `GetCatalogStr`/`GetLocaleStr`
copy the native string into containment (`ctx->strcache[64]`).

**icon.library** (`m68kemu_icon.c`): a native `DiskObject` is given to the
program in 68k layout (78 bytes plus gadget images, tool types, drawer data) and
its changes go back to the native icon on `PutDiskObject`/`PutDefDiskObject`/
`PutIconTagList`; 15 functions including `GetDiskObject(New)`, `DupDiskObjectA`,
`IconControlA`, `DrawIconStateA`, `GetIconRectangleA`, `LayoutIconA`,
`FindToolType`.

**commodities.library** (`m68kemu_math.c`): `CreateCxObj` and `CxBroker`
translate `NewBroker` and the per-type arguments (`CX_FILTER`, `CX_TYPEFILTER`,
`CX_SEND` with a translated port or NULL, `CX_SIGNAL` to the program's task,
`CX_TRANSLATE` as a NULL translation, `CX_DEBUG`); the rest is generated.
A NULL sender destination goes directly to native, which skips sending
messages for that object.

Both creation thunks reserve a shared handle slot before calling native, so
that an object native has made always has a handle. If reservation fails,
creation returns 0 and `CxBroker` reports `CBERR_SYSERR` through the optional
error pointer. When native returns, the thunk releases the reserved slot. On
native failure `CxBroker` passes back the native error. On success
`m68k_native_out()` hands the object out, in the released slot or under the
handle its address already has, and any destination twin is pinned. The
program lock stays held from the reservation to the returned handle.

**workbench.library** (`m68kemu_math.c`): `AddAppWindowA`, `AddAppIconA`,
`AddAppMenuItemA`, `AddAppWindowDropZoneA` return a token, the `Remove*`
functions TRUE, `OpenWorkbenchObjectA` is real, the others return FALSE.

**rexxsyslib.library** (`m68kemu_rexx.c`): `CreateArgstring`, `DeleteArgstring`,
`LengthArgstring`, `CreateRexxMsg`, `DeleteRexxMsg`, `ClearRexxMsg`,
`FillRexxMsg`, `IsRexxMsg` build argstrings and RexxMsgs in the program's memory
in 68k layout; `LockRexxBase`/`UnlockRexxBase` are no-ops.

**Math libraries** (`m68kemu_math.c`): mathffp/mathtrans (Motorola FFP),
mathieeesingbas/trans (IEEE single in D0) and mathieeedoubbas/trans (IEEE double
in D0/D1) are computed natively; the Z and N condition codes the caller expects
are set through `ts->ccr_val`.

### Auto-Generated Thunk Type Translations

`m68kemu_thunks_gen.c` holds 742 thunks for 17 libraries
(`m68kemu_all_gen_libs_count`): asl 8, commodities 29, cybergraphics 22,
datatypes 30, diskfont 3, dos 111, exec 72, expansion 22, gadtools 15, graphics
164, icon 21, iffparse 40, intuition 122, keymap 4, layers 14, locale 24,
utility 41. The generator (`m68kemu_thunkgen.py`) classifies each parameter from
the NDK prototype:

| Classification | Translation | Used for |
|---------------|-------------|----------|
| shadow | `m68k_to_host_or_shadow()`; `resolve_rp()` for `RastPort` | the 21 types in `SHADOW_LOOKUP_TYPES` (Window, Screen, MsgPort, IORequest, Gadget, Menu, TextFont, BitMap, Layer, Region, DiskObject, IFFHandle, ...) |
| string | `m68k_to_host()` | `STRPTR`, `CONST_STRPTR`, `char *`, `UBYTE *` |
| taglist | `m68k_to_native_taglist()` + `FreeVec` | `struct TagItem *` |
| bptr | `m68k_bptr_in()` | `BPTR`, `BSTR` |
| rawarg | `m68k_to_native_fmt_stream()` | a `RAWARG` datastream following a format string |
| input_struct | no thunk generated | `NewWindow`, `NewScreen`, `EasyStruct`, `ExtNewScreen` |
| scalar | `THUNK_D(n)` as ULONG | `ULONG`, `LONG`, `WORD`, `BOOL`, `Tag`, `IPTR` ... |
| pointer | `THUNK_PTR(n)` / `THUNK_DPTR(n)` | remaining pointer types; `DPTR_OVERRIDES` names D-register pointers when no prototype is known |

Return values: the 425 names in `VOID_FUNCTIONS` return 0; the 21 functions in
`SHADOW_RETURNS` (`CreateMsgPort`, `CreateIORequest`, `OpenFont`, `AllocBitMap`,
`LockPubScreen`, `CreateGadgetA`, `CreateMenusA`, ...) wrap the result with
`shadow_create_by_name()`; a `BPTR` result goes through `m68k_bptr_out()`;
anything else is cast to IPTR and translated by the dispatcher. `SKIP_LIBRARIES`
(78 names) and `SKIP_FUNCTIONS` (200 names, the manually implemented and the
private ones) are left out. `CHECKED_ARGS` names the calls that take a layer
or a `Layer_Info` which can be gone while the program still has its address:
their thunk returns zero when the argument gives no native object.

A generated thunk passes a scalar with all 32 bits of the register, and the
native prototype decides how many count. AmigaOS reads some arguments as a byte
or a word where the native prototype has a long. `AllocSignal` and
`WriteChunkyPixels` cut the value in the native function. For others a manual
thunk cuts the register, among them `MapRawKey`, `FreeSignal`,
`ToUpper`, `ToLower`, `SplitName`, `WhichLayer`, `SortLayerCR`.

## Shadow Struct Engine

### API

| Function | Purpose |
|----------|---------|
| `shadow_create(ctx, layout, native)` | One shadow per native structure: returns the existing one for the same `(native, shadow_type)`, skipping entries marked `saved_addr_only`, otherwise allocates `layout->m68k_size` bytes and registers it; then syncs native→m68k. A library base keeps its 14-byte node. Runs the extras for `Screen`, `DrawInfo` and `TextFont`. |
| `shadow_sync(ctx, layout, m68k_addr, native)` | Re-sync all fields native→m68k. |
| `shadow_destroy(ctx, layout, m68k_addr)` | Remove from the registry, free the m68k block. |
| `shadow_find_layout(name)` | Linear scan of `shadow_gen_layouts[]`. |
| `shadow_create_by_name(ctx, name, native)` | `shadow_find_layout` + `shadow_create`. |
| `shadow_init_execbase(ctx, m68k_base, native)` | ExecBase init: syncs the layout, leaves the unmapped `AttnFlags` to `M68KEmu_Execute()`, sets `VBlankFrequency`/`PowerSupplyFrequency` = 50, `ThisTask` → a 228-byte Process stand-in with a 64-byte CLI (`cli_DefaultStack` 4096, `cli_CommandName`), `pr_CIS`/`pr_COS`, `ex_EClockFrequency` = 709379, `lib_IdString` -> ROM copy, the `MemList` with the two region MemHeaders, empty `LibList`/`DeviceList`/`ResourceList` (then publishes the bases made so far), and, through `m68k_execbase_private()`, five empty lists in the program's memory (`IntrList`, `PortList`, `TaskReady`, `TaskWait`, `SemaphoreList`) and the scheduler fields with values the emulator owns (`IdleCount`, `DispCount` 0, `Quantum`, `Elapsed` 4, `SysFlags`, `AttnResched` 0, `IDNestCnt`, `TDNestCnt`). Exec keeps these per CPU, for its scheduler alone or behind its own locks, so nothing of them comes from the native ExecBase. |
| `shadow_register(ctx, m68k_addr, native, type)` | Append to `shadow_map[]`; when full, logs once which two types fill it and returns 0. |
| `shadow_lookup(ctx, m68k_addr)` | Linear scan by m68k address, returns the native pointer or NULL. |
| `shadow_remove(ctx, m68k_addr)` | Linear scan + swap-with-last removal. |
| `m68k_to_native_taglist(ctx, m68k_addr)` | Convert an m68k TagItem list (8 bytes per entry, `TAG_MORE`/`TAG_SKIP`/`TAG_IGNORE` followed, at most 256 items) to a native one. Known flag and display-mode tags stay numbers; a value in the handle range maps to the native object; a value in `[M68KEMU_HEAP_BASE, mem_size)` is resolved with `m68k_to_host_or_shadow`. `m68k_to_native_asl_taglist()` converts ASL tag lists explicitly by tag type (numeric tags raw, NUL-checked string tags, shadow/handle object tags, stripped hook/68k-layout/`ASLFR_GetSort*` tags). |
| `m68k_to_native_struct(ctx, name, m68k_addr)` | Reverse sync m68k→native into an `AllocMem` block of `3 × m68k_size` bytes. |
| `m68k_task_stack(ctx, mtask, task)` | Writes `tc_SPReg/tc_SPLower/tc_SPUpper` and Process `pr_StackSize/pr_StackBase` from the task's emulated or swapped stack (keeping native `pr_StackSize` when no emulated stack exists). |
| `m68k_screen_extras(ctx, ms, scr)` | Screen fields the generated layout leaves out, `sc_Font` as a 68k `TextAttr`, ViewPort/RastPort/ColorMap registration, an AGA-like palette for the free pens of a deep screen. |
| `m68k_sync_windowptr` / `m68k_restore_windowptr` | `pr_WindowPtr` of the program → native process before each call except during a private packet wait, restored at the end. |

After generic tag conversion, BOOPSI handles a `GA_Previous` list head
with `previous_in` before construction and `previous_out` after mapping.

### Field Types

```c
enum { SF_END=0, SF_BYTE, SF_WORD, SF_LONG, SF_PTR };
```

| Type | Sync behaviour |
|------|----------------|
| SF_BYTE | direct byte copy |
| SF_WORD | 16-bit big-endian via `m68k_write16/read16` |
| SF_LONG | 32-bit big-endian via `m68k_write32/read32` |
| SF_PTR | NULL → 0; an existing shadow of the same `native_ptr` + `shadow_type` → its address; a `sub_layout` → recursive create; otherwise 0 (never a dangling native pointer) |
| SF_END | terminator |

### Type Detection Heuristic (in the generator)

| m68k size | AROS size | Classification |
|-----------|-----------|---------------|
| 1 | any | SF_BYTE |
| 2 | any | SF_WORD |
| 4 | 8 | SF_PTR (pointer widening 32→64 bit) |
| 4 | 4 | SF_LONG |
| other | other | skipped |

### Registry

A flat array in `M68KEmuContext`:

```c
struct {
    ULONG m68k_addr; void *native_ptr; UWORD type;
    UBYTE streams_valid;        /* a Process entry: its streams were written once */
    UBYTE saved_addr_only;      /* the older Task, port or paired Layer after native address reuse */
    UBYTE child_window;         /* a Window with a parent, or a Layer copy of one */
    ULONG layer_owner;          /* owner address of a paired Layer, its own for a program's */
    ULONG window_layer;         /* the Layer copy made for this Window */
    ULONG clip_addr, clip_bytes; /* program heap block for refresh rectangles */
    ULONG bar_refs;             /* visitors of a foreign Screen */
    BPTR  stream_native[3];     /* the native pr_CIS, pr_COS, pr_CES last written ... */
    ULONG stream_handle[3];     /* ... and the handles they had */
    UBYTE exec_task;            /* a Task the program started with AddTask() */
    UBYTE program_window;       /* opened through an OpenWindow vector */
    UBYTE idcmp_owed;           /* published, gadget state not copied back yet */
    ULONG idcmp_port;           /* program port holding this linked IntuiMessage */
} shadow_map[M68KEMU_MAX_SHADOWS];  /* 1024 */
UWORD num_shadows;
```

- **Register**: O(1) append of a cleared entry; a full table is reported once
  through `m68k_log()` ("more than 1024 live library objects (messages not
  replied?)") and further registrations fail. A guest Process is only
  published when it was registered; otherwise its guest block is released
  and there is none. One that `m68k_process_of` makes for another native
  Process is registered together with its port, or not at all. The
  program's first Process is registered by `shadow_init_execbase`, and its
  port is registered by `m68k_process_of()` before execution
- **Lookup**: O(n) scan by m68k address (`m68k_to_host_or_shadow` does the same
  scan inline). Entries marked `saved_addr_only` still translate by m68k
  address. Native Task and IntuiMessage reply port lookups, stack lookup,
  ColorMap projection and BOOPSI native value readback skip them.
- **Remove**: O(n) scan + swap-with-last; the whole entry moves, with its
  stream state
- **Process streams**: `m68k_process_streams()` writes `pr_CIS`, `pr_COS` and
  `pr_CES` of a guest Process when it is first seen, and again only when the
  native stream or its handle is no longer the one last written, so a value
  the program stores in a field stays; `SelectInput` and `SelectOutput` write
  their field at once. `Input()`, `Output()` and the native DOS calls keep
  using the native Process: a value stored directly in a field is kept and
  read back, it does not redirect native input or output
- **Process current directory**: `m68k_process_curdir()` projects
  `pr_CurrentDir` (`+0x98`) with `m68k_lock_current_unchanged()` for the
  program's own processes (`ctx->emu_task` at `m68k_ts_main()` before the first
  68k instruction, child processes in `child_entry()` after `m68k_ts()`, and
  tasks with a task state in `m68k_process_of()`), leaving native processes
  that never run the program's code at 0 so looking up another native process
  does not allocate an unretired borrowed handle. It returns early before
  looking up a handle when the native lock matches what was already projected,
  preserving direct guest writes while unchanged. Accepted `CurrentDir()` calls
  update the guest field immediately through `m68k_process_curdir_selected()`,
  which skips `saved_addr_only` entries,
  while refused calls leave it alone; on spawned processes, exchanging out an
  unseen starting lock promotes its handle from borrowed to owned (or counts
  the additional hold on shared-lock handlers), whereas an exchanged-out
  installed lock whose slot is already gone returns a borrowed handle so
  `UnLock(CurrentDir(x))` cannot double-free it. On the caller's process
  (`stackSize == 0`), `m68k_home_caller_set()` records `curdir_kept` so the
  caller's directory stays borrowed, and `m68k_home_caller_done()` restores it
  on exit while freeing the program's own installed directory if it still owns
  a hold. `CreateProc()` passes `NP_CurrentDir = 0`, `NP_HomeDir = 0`,
  `NP_Input = 0`, `NP_Output = 0`, `NP_CloseInput = FALSE`, and
  `NP_CloseOutput = FALSE` as native `rom/dos/createproc.c` does, so a
  `CreateProc()` child starts with `pr_CurrentDir = 0` and
  `PRF_FREECURRDIR = 0`. In `CreateNewProc()`, `NP_CurrentDir` and `NP_HomeDir`
  transfer one hold for an owned handle, pass a `DupLock()` copy for a borrowed
  or unmarked lock handle passing the `FileLock` layout check while leaving the
  caller's slot intact, and refuse non-handles instead of passing them as native
  BPTRs (the child then gets no directory). `UnLock()` and
  `ACTION_FREE_LOCK` call `m68k_curdir_before_free()` (using `m68k_ts_find()`
  so foreign callers do not allocate task state) to detach the calling
  process's `pr_CurrentDir` to `BNULL` before freeing the last owned hold of a
  lock it installed via `CurrentDir()`; relative names after that detach
  resolve against the boot volume, and other processes are not detached. At
  process exit on `PRF_FREECURRDIR` processes, `m68k_home_done()` leaves a
  program-installed `pr_CurrentDir` for `DosEntry` only when
  `m68k_lock_take_owned()` consumes a live owned hold (detaching to `BNULL` if
  the lock was borrowed, unmarked, or its slot is missing, barring address
  reuse). A handler can return one lock structure for all shared locks on an
  object (RAM: does), so a lock the program takes a hold on can be one it was
  lent (a borrowed handle: the projected `pr_CurrentDir`, `GetProgramDir()`, a
  Workbench argument, a match level, a DevProc lock). Such a handle is marked
  lent (`handle_lent`) when the program takes its first hold, or when its
  lender hands it out again while the program holds it, and the last of the
  program's holds gives it back as borrowed; the lender giving it back
  (`m68k_lock_retire()`, `m68k_lock_native_freed()`) ends the mark. A lock a
  process gives up to the program (`m68k_lock_taken()`, for the exchanged-out
  current and program directory) is not lent. A slot that ends otherwise stays,
  borrowed, while `m68k_lock_in_use()` finds the lock in use: as `pr_HomeDir`
  or `pr_CurrentDir` of a process of the program (its main process or a child
  it started, until its end, never a native task that only ran the program's
  code; a current directory the program put in with `CurrentDir()` counts only
  when native DOS took the program's last hold, `m68k_bptr_drop_native()`), or
  as a Workbench argument not yet given back. Limit: a program that dereferences `pr_CurrentDir` as a `FileLock`
  (`BADDR(pr_CurrentDir)->fl_Volume`) reads outside guest memory, as with any
  lock handle
- **Dedup**: `shadow_create` and `sync_fields` look for an existing entry with the
  same native pointer and type, skipping `saved_addr_only` entries.

Hand-assigned type tags: 1 Window, 3 RastPort, 4 MsgPort, 5 Screen, 6 ViewPort,
9 DrawInfo pen table, 12 DosList copy, 13 font glyph block, 14 program-owned
RastPort twin, 17 ExecBase list, 18 ExAllControl, 19 port twin, 31 BOOPSI object,
32 BOOPSI class, 33 BOOPSI label node, 34 DiskObject, 36 DevProc, 40 AreaInfo,
41 TmpRas, 42 TextAttr, 401 paired Layer. The generated Layer (172)
has room only for the Layer itself. The generated layouts are numbered
20–316 in table order (`gen_shadow_layouts.py` reserves 0–19). Some
manual tags still share numbers with generated layouts (31 `AreaInfo`,
32 `AssignList`, 33 `BadBlockBlock`, 34 `BadBlockEntry`, 36
`BitMapHeader`, 40 `BootNode`, 41 `Border`, 42 `CDInfo`). Lookups by address
are unaffected; the dedup by `(native_ptr, type)` would only be confused if the
same native object were registered under both. No hand-assigned tag may share
the number of a layout whose entries a thunk tells by their type: `BitMap` (35,
`FreeBitMap`), `Task` (258) and `MsgPort` (193, the Process and its port).

### Recursive Sub-Shadows

`M68KFieldMap.sub_layout` allows `sync_fields` to create and sync a pointee
recursively, but every generated layout sets `sub_layout = NULL`, so an SF_PTR
field is either an already registered shadow or 0. The embedded structures a
program needs are wired by hand: `setup_window_shadow()` (RPort, WLayer,
UserPort, WScreen), `open_screen()` and `m68k_screen_extras()` (ViewPort,
RastPort, Layer_Info, BarLayer, ColorMap, BitMap), `m68k_drawinfo_extras()` (pens, font),
`m68k_textfont_extras()` (glyph data for programs that render text themselves),
`m68k_process_of()` (`pr_MsgPort`, CLI).

## Shadow Struct Layouts

`m68kemu_shadow_layouts.h` is generated and holds 297 layouts
(`SHADOW_GEN_LAYOUT_COUNT`) with 3,161 field mappings; on a 64-bit target 1,290
are `SF_PTR`, 572 `SF_LONG`, 751 `SF_WORD` and 548 `SF_BYTE`. Only the m68k
offsets are numbers. Each row is `SHADOW_FIELD(m68k offset, m68k size, Struct,
member)`, and the compiler of the target fills in the native side: the offset by
`offsetof()`, and for a 4-byte field whether the native member has 8 bytes and
so is a pointer. A structure that embeds a `spinlock_t` (Library, Task,
MemHeader, MsgPort, SemaphoreRequest, SoftIntList, and whatever contains one of
them) thereby has the layout of the build. Format of the header comments: Name
(m68k size, field count).

### Most Thoroughly Mapped

| Struct | m68k | Fields | Domain |
|--------|------|--------|--------|
| GfxBase | 552B | 102 | graphics |
| ExecBase | 632B | 63 | exec |
| Screen | 346B | 62 | intuition |
| Process | 228B | 50 | exec |
| Preferences | 232B | 48 | intuition |
| Locale | 168B | 42 | locale |
| ConUnit | 296B | 42 | devices, dedicated one-way copy for console units |
| MonitorSpec | 160B | 41 | graphics |
| PrtInfo | 128B | 37 | devices |
| PrinterData | 6842B | 31 | devices |
| ColorTextFont | 96B | 29 | graphics |
| Task | 92B | 22 | exec |

### Complete List

The full list is the `shadow_gen_layouts[]` table at the end of
`m68kemu_shadow_layouts.h`.

### Missing Structs

`m68k_offsets.txt` describes 298 structs in 3,318 field lines. 3,161 of them name
a native member and are mapped. The other 157 include the six of
**RegionRectangle**, the one struct without a layout.

The program owns `tc_TrapData`, `tc_TrapCode` and `tc_UserData` in its Task and
Process shadows, and `TaskTrapCode` in its ExecBase. These fields have no
layout rows. `shadow_init_execbase()` sets `TaskTrapCode` and the root
Process's `tc_TrapCode` to the fault stub and clears the root's
`tc_TrapData` and `tc_UserData` explicitly. `m68k_process_of()` and
`shadow_create()` set `tc_TrapCode` when they create a Task or Process
shadow. The native fields belong to AROS and m68kemu.

`TaskTrapAlloc` in ExecBase and `tc_TrapAlloc` and `tc_TrapAble` in Task
and Process also have no layout rows. On native tasks with `TF_ETASK`,
the two Task fields share storage with the native `ETask *`.
`shadow_init_execbase()` sets the 68k ExecBase and root Process masks to
`0x8000` (trap 15 taken) and clears the root's `tc_TrapAble`. Both creation
paths for other Task and Process shadows start with the same values.
`AddTask()` takes the current `TaskTrapAlloc` from the 68k ExecBase and clears
`tc_TrapAble` before registering the task.
The manual `AllocTrap` (-342) and `FreeTrap` (-348) thunks change only the
calling task's 68k mask. A negative allocation request takes the highest free
trap, so `AllocTrap(-1)` first returns 14 when the mask is `0x8000`, including
for an AddTask runner created with that mask. Native AROS chooses the lowest free trap.
Allocation requests of 16 or above return -1. Freeing a number outside
0 to 15 has no effect, and freeing 15 clears its initial reservation.
Trap dispatch does not consult the mask.

The bridge owns `tc_SigExcept` in the program's Task and Process. The field
has no layout row in either structure and starts at zero.

## 68k Libraries and Relocations

### Loading a Program

`RunHunk()` receives a seglist that `LoadSeg()` relocated to its host addresses.
`M68KEmu_LoadHunks()` copies each segment into containment, laid out as
`LoadSeg()` does (`ULONG size`, `BPTR next`, data), links the segments, and
re-applies the relocations that dos kept with the seglist:
`GetSegListInfo(GSLI_68KRELOCS)` returns a `struct HunkRelocTable` of
`struct HunkRelocGroup { hrg_Hunk, hrg_Target, hrg_Kind, hrg_Count, hrg_Offsets }`
(`compiler/include/dos/doshunks.h`), one group per relocation block and target
hunk of the file. For each offset the original value is recovered from the
host-relocated longword and re-based on the containment address of the target
hunk; `HUNKRELOC_ABS`, `HUNKRELOC_REL` (relative to the longword) and
`HUNKRELOC_BASE` (relative to the holding hunk) are handled. A table whose
`hrt_Groups` is `0xFFFFFFFF` means dos could not keep the list; loading fails with
a message, as it does for a group or offset that points outside the segments.

The same copy asks for `GetSegListInfo(GSLI_68KHUNKMEM)` to get DOS's
`HunkMemTable` of memory requirements in seglist order. Chip hunks must fit
below `M68KEMU_CHIP_END` and Fast hunks must fit in Fast RAM. If a required
region is full, the copy fails and gives back the blocks already placed.
A missing table or a count that differs from the chain uses the default
Fast-first heap policy. The common copy serves `RunHunk()`, guest
`LoadSeg()`/`NewLoadSeg()` and child creation from a native seglist.

`RunFile()` and the 68k library loader use `M68KEmu_LoadHunksFromMemory()`
instead, a hunk file parser: `HUNK_HEADER` with resident names skipped, at most
100 hunks, memory requirement bits 30/31 (Chip, Fast, or an explicit requirement
longword) honoured with a fallback to any memory; `HUNK_CODE`, `HUNK_DATA`,
`HUNK_BSS`, `HUNK_RELOC32`, `HUNK_RELOC32SHORT`, `HUNK_DREL32`, `HUNK_RELRELOC32`
(16-bit forms padded to a longword), `HUNK_SYMBOL`, `HUNK_DEBUG` and `HUNK_NAME`
(skipped), `HUNK_END`. Any other block type fails the load with "hunk file: block
type N is not supported". `ctx->load_lo/load_hi` record the span of the file.

`RunFile()` also takes an overlaid file, as some packers made them: a root of two
hunks or more whose first hunk starts with a branch and `$ABCD`, usually
followed by `HUNK_OVERLAY`, and then data that the root reads by itself. dos
refuses such a file where a file handle and an address do not fit the
longwords of that hunk (`InternalLoadSeg_AOS()`, 64 bit targets), so it never
becomes a seglist for `RunHunk()`. The loader stops behind the overlay table and
fills in the first hunk as `LoadSeg()` does on AmigaOS: at +8 the file handle, at
+12 the address of the overlay table (0 when the file has none), at +16 the BPTR
of the hunk table, which has the BPTR of each hunk by its number and a zero at
its end. The handle is one like those of `Open()` (`m68k_overlay_attach()`), at the
place in the file where the loader stopped. `m68k_context_release()` closes it
with the last user of the context (`m68k_overlay_close()`), unless the program did.
`ChipsetRun` calls `RunFile()` for these files. A 68k library may not be overlaid.

`M68KEmu_AutoOpenLibs()` then scans the heap for the C startup pattern (N zero
longwords followed by N consecutive `".library"` names, up to 16) and fills the
slots with fake bases.

### dos.library Integration

`rom/dos/runcommand.c` and `rom/dos/createnewproc.c` ask
`GetSegListInfo(GSLI_68KHUNK)` whether a seglist is a hunk file and, if so, open
`m68kemu.library` and call `RunHunk()` instead of jumping into the segment.

### 68k Libraries from Disk

`M68KEmu_LoadM68KLibrary()` (`m68kemu_m68klib.c`) is the last resort of
`OpenLibrary()`. It looks for a hunk file (magic `0x3F3` checked, so native
libraries in `LIBS:` are never mistaken) in `LIBS68K:`, `SYS:Libs68k/`,
`LIBS:m68k/` and `LIBS:`, or at the given path; a probe for an optional library
sets `pr_WindowPtr = -1` so no requester appears. Then:

1. Loads the hunks and scans every hunk for `RTC_MATCHWORD` (0x4AFC) whose
   `rt_MatchTag` points back at itself
2. Requires `RTF_AUTOINIT`; a Resident with an init function is reported as
   "not M68K_RTF_AUTOINIT, not supported yet"
3. Reads the init table (`dataSize`, `funcTable`, `dataInit`, `initFunc`); the
   function table may hold absolute longwords or, starting with the word -1,
   word offsets from the table (up to 1000 entries)
4. Allocates `jt_size + max(dataSize, 34)` bytes from the heap and builds a
   `JMP abs.l` jump table (`M68K_JT_SLOT_SIZE` 6 bytes per vector): m68k-to-m68k
   calls run without traps
5. Fills the `Library` node (`ln_Type`, `ln_Name`, flags, `lib_NegSize`,
   `lib_PosSize`, `lib_Version`, `lib_IdString`) and runs the `InitStruct()` table
   (`m68k_init_struct`, exec's command byte format)
6. Arranges, through `ts->tail_pc`, for the library's init function and then
   its Open vector (-6) to run as 68k code when `OpenLibrary` returns to the
   caller, with the caller's A6 kept and the Open result as the OpenLibrary
   result. A later `OpenLibrary` of the same name runs only the Open vector
   (`m68klibs[].reopen`) after checking `lib_Version` against the requested one.

Disk-loaded libraries and libraries registered with `AddLibrary()` share a
per-program table (`ctx->m68klibs`). Its first 16 records are allocated on
demand, and capacity doubles as needed up to the 16-bit count limit. A manual
Resident reserves a slot across its init so nested registrations cannot take
it. Growth moves only the host records. The library bases and reopen stubs
stay at their original guest addresses. The table is freed at context teardown.

## Device I/O Path

Device I/O lives in `m68kemu_devices.c`. The program's `IORequest` stays in its
memory in 68k layout (its own allocation, or the one `CreateIORequest` makes
there, of the size asked for); a native twin is kept in `ctx->ioreqs[64]`
(`struct M68KIoMap { m68k, native, kind, refused, pending, queued, result_pending,
waiting, draining, close_deferred, lost_process_port, retry_reply_port, private_clip, submitter, departed, ownport,
audio_owner, copy_owner, open_device, open_unit, console_window, console_window_addr,
paula_grants, paula_key, paula_task }`).
For a submission, `io_prepare()` reads `io_Command` and checks it against
the device kind saved at open. For commands that pass, `io_in()` copies
`io_Flags` and, according to the kind, `tr_time`, the `IOAudio` fields or
`io_Actual/io_Length/io_Data/io_Offset`. `IND_SETTHRESH` and
`IND_SETPERIOD` of `input.device` carry `tr_time` too. The native
`io_Error` starts at zero, since `input.device` leaves it alone for
several commands. After the call `m68k_ioreq_out()` copies back
`io_Error`, `io_Flags` and the count, time or audio unit mask, key and
length, plus the offset and any clip ID for clipboard requests. A runner
stopped during native `DoIO()` or `WaitIO()`
skips the result copy on return and clears pending on the matching binding.
Before releasing the program lock for native `DoIO()`, the bridge sets
`IOF_QUICK` and clears the node type. A peer closing the device then sees
no abortable operation left over from an earlier quick completion.
After an asynchronous submission the bridge copies `io_Flags` back at
once, so the program sees that a request the device kept was not quick.

`console.device` types a read `NT_MESSAGE` before it links the request
to its queue, and an abort in between would unlink a node that is on no
list. For a synchronous console read the bridge calls the device's
`BeginIO()` before it releases the program lock, then waits.

A successful audio open or `ADCMD_ALLOCATE` attaches the returned channels.
The original slot stays marked during initial attachment. The open keeps
each key it was granted in `paula_grants` until that key is freed, even if a
copy allocated it or the request later changes. `paula_key` names the key that
seems to have each unit now. Attachment can wait for the Paula port. It checks
each saved key again before it writes the holder, and leaves a channel that
another open took or that a free released meanwhile. Deleting the copy that
made an allocation passes its channels to the original request, and they play
on. Close sends `ADCMD_FREE` for each key on record before native close, also
one that the program never collected, as `m68k_paula_granted()` has saved it.
The device frees only the units that still have that key, so a grant that lost
its unit does no harm. A key that two opens were granted is freed by the last
of them. `m68k_paula_reserve()` gets the memory for the record before the
device sees an `ADCMD_ALLOCATE` or an open with a length, and keeps it in the
request's slot as `paula_spare`. One submission is granted one key at most, so
a grant never lacks its record. Without that memory the command or the open
fails with `ADIOERR_ALLOCFAILED`, without a unit and with the key that the
program submitted, and nothing reaches the device. The program's request shows
this before the reply, since a stopped wait copies no result. An allocation
that fails or is aborted drops its record, and so does a released slot. A
grant to a stopped wait is recorded too. A completed program `ADCMD_FREE`
removes only the returned subset matching the device and key. Collecting a
reply at task exit leaves an allocation attached while its open keeps a key.

At DMA start a pending `ADCMD_LOCK` registers its submitter in
`paula_task` for that channel. A theft reply ends playback but leaves
the allocation reserved until free. Before draining replies,
`m68k_devices_task_end()` waits for the Paula port even on a stopped
runner and frees only the departing task's registered channels. If the
device rejects the free, the bridge stops the reads and retains the key
for close. The open itself stays, as in Exec, until the program closes it
or the context is torn down. A task that locked a channel without starting
its DMA is not registered, and its exit leaves the channel allocated.

For an `IOStdReq`, a device that rejects a command such as `NSCMD_DEVICEQUERY`
by setting only `io_Error` leaves the program's count intact. If the device
sets `io_Actual` even on error, the program receives that value. The device
uses the buffer directly. Successful native query structures and their
command pointers have no 68k conversion.

For `clipboard.device`, the open and each copy use a native `IOClipReq`.
The bridge transfers `io_Offset` at byte 44 in both directions. For the
signed `io_ClipID` at byte 48, it checks each request's own `mn_Length`
(big-endian word at byte 18). If the length is at least 52 and the first
52 bytes fit in program memory, `io_prepare()` reads the ID and
`m68k_ioreq_out()` writes it back.

For a shorter or unset (zero) length or when the first 52 bytes do not
fit, the bridge never accesses the ID in program memory. The native twin
starts with ID zero and keeps the device's ID across commands
(`private_clip`). An ID left by a full request at the same address does
not count. Before the next command, the bridge changes a private ID of -1
to zero. Use the same request for the whole transaction and reset the
offset before starting another one. A separate copy has its own twin.
A copy that holds a live private ID is never evicted.

`SendIO()` and `BeginIO()` release the program lock while the native
clipboard device runs, because it can wait for the unit that another
task of the program holds between commands. The slot is marked
`draining` meanwhile, so nothing reuses it, a close waits for it and
`CheckIO()` reports it unfinished. `WaitIO()` returns at once from a
quick request, as Exec does, and leaves the result to the submitter.

On an accepted clipboard command, the first copy-out returns the fields
with `io_Actual`, including on error, quick completion or collection after
`AbortIO()`. It clears `pending` and `result_pending`. After `CheckIO()`
publishes the result, the reply remains queued but collecting it leaves
the program's new field values alone.

With a full request, a zero ID starts a write or read. The program
keeps the returned ID and offset across chunks. `CMD_UPDATE` ends a write
with ID -1. Reset both fields to zero before reading and continue through
the zero-byte read that ends the read with ID -1. `CBD_CURRENTREADID` and
`CBD_CURRENTWRITEID` both return the native unit's write ID on this device.

For `console.device` units 0, 1 and 3, `io_Data` must identify a Window
mapped in this program. After acquiring the request slot, open looks
up a manual or generated Window entry in the program's shadow table.
The native device gets the native Window. The program keeps its original
address. Missing or wrong-type entries and the DOS -1 sentinel fail with
`IOERR_OPENFAIL`. The native device rejects unsupported unit numbers.
Unit -1 ignores the payload and returns -1 in `io_Unit`.
Window units read and write ordinary byte buffers,
including on a copy of the opened request.

On a window unit, `io_Unit` points to a 296-byte public `ConUnit` in
program memory. The open saves this address in `open_unit` until native
close. A copied request shares it. If allocation fails the bridge closes
the native unit and fails the open.
`m68k_console_unit_out()` in `m68kemu_shadow.c` writes
the program's Window address, both axes of the cursor, grid limits,
cell size, raster origin and extent, minimum shrink and character
cursor, plus tab stops, mask, pens, draw mode, minterms, algorithmic
style, text flags and metrics, modes and raw event bits. It clears
`cu_MP` (no public reply port here), `cu_KeyMapStruct` and `cu_Font`
(no converted pointer tables or font), and the obsolete fields.
Some native fields, including the text metrics, can themselves be zero.

The bridge refreshes the copy on open, when native console writes
return even before reply collection, and on request copy-out. This
includes a `CheckIO` that finds a completed submission, a `WaitIO`
that copies out a result and message collection. Polling an idle or
unfinished request leaves the copy alone. Window synchronization on
`GetMsg`, `WaitPort`, `Wait`, `Delay` and `WaitTOF` refreshes all open
units. Each iteration of the `WaitSelect` loop refreshes them too.
`Wait` also refreshes after waking. A native resize can still finish
after a refresh.

`CloseWindow` drains the console units bound to the native Window
before the existing UserPort and menu cleanup. The bridge collects
copies before their open. If a peer closes a request while the program
lock is released, the scan starts again. Reusing both request addresses
on another Window leaves that open alone. `CloseWindow` rechecks the
Window mapping before native close. A later `CloseDevice` on an
unmapped request does nothing.

`FreeSysRequest` drains the requester window's units and checks the
mapping again. It then detaches device requests from the window's
`UserPort` as `CloseWindow` does, before unlinking the texts or freeing
the requester. At program exit, device cleanup runs first. If a surviving
unit still names a tracked system requester or a request still replies
to its port, its Window and borrowed texts stay allocated.

For `WM_CLOSE`, `WM_ICONIFY` and `OM_DISPOSE` in `do_method`, direct
`DisposeObject` and independent superclass disposal, the bridge looks
for `window.class` in the public class chain. It asks that class for
`WINDOW_Window` directly, bypassing any program subclass for this query
only. It drains the returned Window before dispatch and again when a
program dispatcher forwards the method to its superclass. A dispatcher
can open another unit in between. A refused superclass disposal leaves
the object and Window mapped for the caller. If a peer closes
the Window during disposal, the bridge can still destroy the object.
It checks for a replacement Window and drains it first. After the units,
`m68k_window_detach()` detaches device requests from the window's own
`UserPort`. The native close deletes whatever port the Window still has.
Before the native class runs, the bridge therefore takes the Window off
a port the program made or another mapped window uses, and replies its
input there. Requests that name such a port keep it. Window mappings
remain available to a program dispatcher until the superclass returns.
If the Window is gone by then, the bridge frees its mappings and the
copy of its port before the dispatcher goes on.

`OpenDevice()` takes no command payload from the program for clipboard,
trackdisk or keyboard. On both the opened request and its copies,
`DoIO()`, `SendIO()` and the device's `BeginIO()` refuse the
commands listed under [Known Bugs and Limitations](#known-bugs-and-limitations)
before `io_in()`. A copy inherits its owner's device kind. Its own native
message carries the reply to the port selected for the copy.

On a local refusal the bridge leaves the program's hook, interrupt or
clipboard post port alone. The `refused` flag keeps completion from
copying an old count, clipboard offset or clip ID out of the twin.
Only `io_Error`, `io_Flags` and the message type are updated. The error is
`IOERR_NOCMD` for unsupported commands and `IOERR_BADLENGTH` for the
console key map commands and for clipboard ID queries without a result
field.
`DoIO()` returns the error immediately. `SendIO()` posts a reply.
`BeginIO()` preserves the supplied flags and replies unless `IOF_QUICK`
is set. `CheckIO()` reports completion without consuming the reply.
`WaitIO()`, `GetMsg()` or the normal close or exit drain can collect it.
An unread refusal follows the same reuse rule as any completed non-audio
reply, including on a private queue.

The main task and 68k children drain eligible async submissions as they
leave. The drain checks both native reply destinations for the embedded
Process port, including submissions by peers. It can remove a start
reply from that port and leave the final reply queued for a different
signaling task. The slot stays marked across lock drops. The drain
checks the native binding and the in-range program address before
writing audio completion fields without starting Paula. The drain itself
leaves non-audio completion fields alone at task exit and teardown, while
`CloseDevice()` writes them back to the 68k request. The program must keep
the request allocation and buffers live through completion and must not
reuse the address during the drain.

`CloseDevice()`, task exit and teardown cap the completion poll per request
at 50 one-tick delays. In the ordinary drain after lock retirement, if
neither reply names the departing Process port, task exit skips requests on
private queues and requests whose final reply port signals another task. On timeout it can disarm a reply port outside
the Process that signals the departing task. Total cleanup time can be
longer. Input handler commands can leave a reply type on an unlinked
message. Automatic cleanup leaves a possible handler reply, its request and
its destination in place. As before, a handler reply still queued on a 68k
child's Process port stays there when the child returns to DOS. If DOS
closes a packet-backed stream during exit, its default packet wait can
dequeue the handler reply and interpret its node name as a packet pointer.
`DoPkt()` raises `AN_AsyncPkt` if that pointer differs from the expected
packet.

Non-audio `CloseDevice()` polls within a shared 50 one-tick delay bound.
When `waiting` or `draining` is set at entry, it aborts under the
unit rule (`DEV_TIMER` or `io_Unit != NULL`, excluding a possibly linked
input handler reply) if the request has not completed, with the program
lock still held, sets `close_deferred`, and waits for the mark to clear so
a waiting `WaitIO()` or `DoIO()` caller can collect the reply. The mark
poll sends that abort once; a drain that follows can abort again. After handler removal and each
delay it rechecks the native request and program address. If no mark is
set and the request is still in flight (`queued` and incomplete), close
sets `close_deferred` and runs `io_drain_bounded()` with the program lock
released within the same 50-tick bound: it aborts when the device has a
unit (`DEV_TIMER` or `io_Unit != NULL`), polls completion, collects the
reply, writes the completion fields the device kind carries (`io_Error`
and `io_Flags`, `io_Actual` or the time of a timer request,
`io_Offset` and any `io_ClipID` for clipboard requests, and
`NT_FREEMSG` in `ln_Type`) back to the 68k request, and closes the device
immediately so native units such as `console.device` dispose while
resources like the program's window are still open. If a peer marks the
slot `waiting` or `draining` during the drain lock drop, close returns to
the mark poll within the same bound instead of deferring immediately.
Close defers only when the request does not complete within the bound,
when a `waiting` or `draining` mark present at entry or appearing during
the drain does not clear within the bound, when an input handler reply
may be linked, or on a binding retained on a departed Process port
(`lost_process_port`, in which case the drain returns without calling
`WaitIO()` on the lost port). On a close-drain timeout `m->submitter`
stays set so a later exit of the submitting task still recognizes the
request, can disarm its reply port and can hold child storage. A close
that defers past the bound stays deferred until the program retries
`CloseDevice()` after completion and mark clearance (while the binding is
still usable) or until context teardown; `GetMsg()` and `WaitIO()` do not
close a deferred binding implicitly. A deferred binding refuses new
submissions, and a deferred audio open is skipped when looking for the
owner of a submitted copy. Native audio close can use a current-task
queue for its close command; if the queue is needed and allocation fails,
close defers.

A program can copy an opened non-audio request byte for byte and submit the
copy. When `BeginIO`, `DoIO` or `SendIO` finds no binding for the address and
its `io_Device` and `io_Unit` equal those `OpenDevice` wrote into one of the
program's open requests (`DEV_STD`, `DEV_TIMER`, `DEV_INPUT`, `DEV_CONSOLE`,
`DEV_KEYBOARD`, `DEV_TRACKDISK` or `DEV_CLIPBOARD`) whose close is not
deferred, the copy gets a binding of its own
(`copy_owner` names the open): a native request of the open's size with the
open's native `io_Device` and `io_Unit`, and a reply port chosen as
`OpenDevice` chooses one. An audio copy is bound by its allocation key
instead; any other unbound request is refused.
`CheckIO`, `WaitIO` and `AbortIO` find the copy by its address like any
other binding. The slot saves the published device base and unit handle at
open. Overwriting the original program fields cannot change a match.
`OpenDevice()` fails if a non-null unit gets no handle.
The opening address stays bound until close. Opening again there fails,
and submitting another device's copy at that address uses the original
binding. `CloseDevice()` on a copy does nothing.

Copies cannot distinguish equal opens. When an open closes, a surviving
open of the same kind with the same native device and unit inherits its
copies, outstanding work and unread replies intact. A handler installed
through a copy follows that rule even after the copy is freed. A handler
installed directly stays with its own open. The last matching open collects
each remaining copy within a separate drain bound. A stalled copy defers
close and blocks new work on the closing open. An open made later can
still inherit it, and it then works again. Close publishes the completion
fields of a reply it collects but never repeats a completed copy-out to an
old frame.

A completed copy can be deleted with `DeleteIORequest()`, replaced by an
open at the same address or rebound on submission. Deletion frees the
native request and any private queue before the thunk frees the program
block by its message length. A busy copy stays bound and logs that the
request is in use. Direct `FreeMem()` does not release a slot. Rebinding
selects the new open and obtains its request and port before dropping
the old reply or saved result. No match or allocation failure returns
`IOERR_NOCMD` from `DoIO()`. Asynchronous submission then posts nothing.
Teardown frees copies before opens.

A full table can evict an idle copy, except a clipboard copy with a live
private ID. An evicted copy answers `CheckIO()` with NULL until
resubmission. Unread replies and results owed to peers (`result_pending`)
are protected. Enough unclaimed results at different addresses can exhaust
the table and prevent new opens and copies until collection, release or
explicit reuse.

After the owner of the Process port exits, a surviving task's
`CloseDevice()` returns without closing a request retained on that
binding, even if the task supplies a new reply port. The device stays
open and the native request stays allocated. Submission, polling,
waiting and Exec-side abort also refuse that binding. The device
vector can still reach native abort. When the context is freed, its
mapping table is freed with it. The native request can remain with
its reply destination still set, and any bridge-owned reply queue for
it remains allocated. DOS owns the embedded Process port and can
reclaim it before a late native reply. A lost copy can permanently defer
the last matching open's close and block submissions on that open and its
other copies. Reassigning a live device's reply destination is unsafe.

A request a child leaves outstanding (a timed-out drain, a binding retained
on its Process port, or a queued submission task exit leaves in place, such
as one on a private queue, `PA_IGNORE` or peer-signaling port, input handler
request, or a slot marked `waiting` or `draining`) holds only that child's
stack, owned code copy and owned seglist record on `ctx->held_children` until
those slots are collected, released or resubmitted after completion, or until
context teardown; in-flight requests of other tasks do not hold back an
exiting child's storage. An unread local refusal on a private or peer
port can also retain child storage. Collection can still write the
program's request, even though no native device holds its data pointer.
At teardown, if a stuck request, a retained Process
binding or a retained engine domain (`ctx->eng_kept`) keeps the program arena
allocated, the child's 68k blocks stay untouched in that arena while its
native seglist record and child record are freed.
A native child's exit hook clears its
registry slot and releases its context reference. The last release can
run context cleanup.

The program's E clock is the native one at the PAL rate of 709379 Hz.
`ReadEClock()` scales the native count, rounding down, and returns that rate,
which `shadow_init_execbase()` also stores in `ex_EClockFrequency`. For a
`TR_ADDREQUEST` on `UNIT_ECLOCK` or `UNIT_WAITECLOCK`, `timer_eclock_in()`
scales the count in the native request, rounding up. The unit stays the
same and the program's own words are not touched. The native timer waits on
the clock that `ReadEClock()` reads, so nothing has to be sampled at the
submission. If the native clock can represent the scaled count, a deadline
ends at the first native tick at which the program's clock has reached it.
A larger count is held to the end of the native clock's range:
`eclock_scale()` passes the largest 64-bit count for both units. Everything
after the submission is the same for all units.

For a pending `timer.device` request, `WaitIO()` uses the same sleep and
interrupt dispatch as Exec `Wait()`. It checks the exact request before
sleeping and after each wake. It includes a caller-owned signal port's bit
and probes at least every 20 ms of scheduled sleep, since even a live port
can be disarmed. Native `WaitIO()` removes only that reply. If other messages
remain on the port, the bridge restores a consumed reply signal. A program
port can lose its shadow during the wait. The bridge then goes on polling
the request, but does not inspect or signal that queue again. A port that
belongs to the request itself has no shadow and stays valid. A nested
`WaitIO()` on the marked timer returns `IOERR_NOCMD`. Submissions cannot
reuse the slot. If a program `GetMsg()` takes the reply first, it marks the
native message free and leaves the slot hold for the waiter.
Quick or completed requests need no sleep. Without a current CPU, a usable
private timer or a reply port, or with a recursive lock hold, the native
path remains in use. A fault or removal ends service without abandoning
the request. If the Process port is lost during service, the waiter returns
`IOERR_NOCMD` and leaves the binding retained without touching the port.

Timer `DoIO()` sets the flags to `IOF_QUICK`, clears the message type and
calls `BeginIO()` once under the program lock. A quick command returns
directly. Otherwise the request is pending for `AbortIO()` and uses the
same serviced wait. Its native fallback collects with `WaitIO()`.

Synchronous audio `DoIO()` uses the request's existing destination,
which can fail to wake the caller if it signals another task or has
been disarmed. Native Paula, abort, synchronous I/O and close calls,
input handler removal and reacquisition of the program lock can outlast
the cleanup poll.

A request with a NULL guest reply port owns a private native queue. During
`OpenDevice`, `DoIO` or native close, the queue can wake the current native caller on
`SIGB_M68KEMU`. Otherwise it stays in `PA_IGNORE` mode without a task owner.
For asynchronous replies, `WaitIO` checks completion with the guest lock
released, obtains the lock and calls native `WaitIO` to remove the
completed reply. `DoIO()` does the same after `BeginIO()`. `GetMsg()` runs
under the same lock and marks a reply that it takes from under a waiter as
free, so a waiter returns the result without removing the node again. A
waiter marks the reply that it collects in the same way for a second waiter,
except on `audio.device`, see the limitations. If
the Process port is lost in between, the waiter leaves the reply there.

On an idle open or bound copy, `WaitIO()` returns the program's signed `io_Error` at
once. This also applies after collection with `GetMsg()` or `WaitIO()`.
An idle `CheckIO()` returns the address without overwriting fields prepared
for the next submission. A local refusal has already copied out its error,
so draining its reply at task exit leaves no result to publish.
A non-audio task-exit drain or a stopped non-audio waiter can collect the
reply without copying out the result. The slot then has `result_pending`
set. A surviving task's `WaitIO()` copies the native result and returns
its error without another removal, even when a stopped timer `DoIO()`
left the node typed `NT_REPLYMSG`. Copy-out (including through `CheckIO()`)
clears the mark, and collecting that reply later does not set it again.
A new submission discards the previous result.
If a stopped waiter skips copy-out on an original audio request,
`result_pending` preserves the native error for later waits until reuse.
These waits leave the program fields and Paula state alone.

Reopening `input.device` can leave a handler command and an unlinked
`NT_REPLYMSG` on the native request. Both opens and copies stay marked `waiting`
while a handler control releases the program lock. During that interval,
before the control posts its reply, a peer's `CheckIO()` returns NULL and
its `WaitIO()` returns `IOERR_NOCMD`. A non-quick handler control sets
`queued` before posting its reply. `CheckIO()` can clear `pending` while
`queued` still reserves the reply for collection. A completed handler
reply alone does not retain the program arena.

Native `SendIO()` resets the type without removing the previous reply.
A program's `Remove()` on its own request does not collect the native twin.
To avoid linking it twice, the bridge retires a completed main reply
before resubmitting the request. Explicit close, drain and disposal
of a completed non-audio copy use the same removal rule. `io_unlink_reply()` checks
membership from the live port's current head under Exec queue protection.
It never follows stale links from a removed node or an earlier list.
The search examines at most 4096 nodes. If it cannot reach the reply or
the end, the bridge keeps the binding and reply. `DoIO()` returns
`IOERR_NOCMD`, `SendIO()` and `BeginIO()` post nothing, and automatic
collection, deletion or close cannot free the request. Collect the old
reply before retrying. The bound also covers a cycle on a shared port.
Only a queued completion can take that path. An ordinary submission adds
no lock, allocation or table scan. A port in program memory has a separate
native list. Rebuilding the program list alone does not clear the twin.

The program can submit another write on the opened audio request after
`CheckIO()` reports completion or the port signals the reply. If an
`ADCMD_ALLOCATE` or `ADCMD_FREE` result is still pending, the bridge logs
once per refused submission and keeps the reply.
`CheckIO()`, `WaitIO()` or `GetMsg()` applies the result to Paula.
An audio copy still requires collection of its final reply before reuse.

Before freeing a port owned through `CreateMsgPort()`, deletion detaches
completed non-audio replies and releases idle bindings, including both
reply destinations of idle audio requests. Unpublished results stay
available to a peer. A waiter, drain, lost binding, active operation,
outstanding audio request or unread audio start message on that port
prevents deletion. A refused `DeleteMsgPort()` logs once per call. The
port and signal remain allocated until the program retries successfully.
A search that reaches its limit can leave earlier replies collected.

For a private UserPort, `CloseWindow()` detaches device requests and drops
the port copy before Intuition drains and deletes the native port.
A failed detach leaves the window open and logs the refusal.
`ModifyIDCMP(window, 0)` also logs a failed detach and returns false.
On a program-opened window, a program port or a port still shared with
another window survives either operation with its device bindings intact.
The bridge strips the window's messages in one linear pass over the
queue under `Disable()`. It replies after `Enable()`. A long queue can
therefore delay interrupts. For windows the program did not open itself,
clear a shared `UserPort` before closing the window.
Programs must serialize collection, replace stale port addresses before reuse and
keep other foreign destinations alive. The bridge cannot observe a port
freed outside these paths or collection by an independent native consumer.

`OpenDevice` does not follow a non-zero `mn_ReplyPort` that is not 34 bytes
inside the program's memory, or that has the shadow of something other than
a port: a program may store the port only after the
open, and the field can hold stale bytes until then. Such a request gets the
private queue too, marked `retry_reply_port`, and the next submission that
finds a port in the program's memory moves the request to it and frees the
private queue.

Non-audio copies resolve the program port on every submission, switching
between a private queue and a program port in either direction. A failed
allocation preserves the previous binding. Port twins use `PA_SIGNAL` on
the task that creates the twin. They do not inherit the program's port
action or signal task, so a parent waiting for a child's signal can miss it.

`io_in()` leaves `mn_ReplyPort` alone. For non-audio opens, `BeginIO`,
`DoIO` and `SendIO` use `io_submit_map()` to call
`io_refresh_reply_port()`. If the request started with a program port or
has `retry_reply_port` set, the bridge resolves `mn_ReplyPort` again with
`m68k_port_twin()` once `pending` is clear and `CheckIO()` reports completion.
Asynchronous dispatch sets `pending`. Copy-out or collection by a stopped
waiter clears it. A port the program set since, or a
new port built where a freed one was (whose old twin is disarmed), then gets
the reply. A request opened with a zero port keeps its private queue,
unless the program now names a `PA_SOFTINT` port: only the twin of that
port can run its interrupt. A zero program port ends a binding to a
`PA_SOFTINT` port in favour of a private queue.
Otherwise a zero, out-of-range or non-port address or a failed lookup
leaves a live destination unchanged. After deletion or window detach, an open with
no usable destination gets a private queue on its next submission and
retries the program port on later submissions. Allocation failure leaves
the request unsubmitted. Audio copies use `io_resolve_reply_port()`, which
refuses the submission if the address is out of range or not a port.
An audio original normally keeps its open port. After losing a Process
port on task exit it can require close and reopen.
It follows a `PA_SOFTINT` port on any submission. It also takes the port
again while the twin it is bound to still has the private bit, for example
after the last soft submitter ended and the program made the port ordinary.

`io_bind_reply_port()` installs every one of these choices. For a program
port with a twin and a `PA_SOFTINT` action it sets `soft_port` and points
the twin at the submitter with `SIGB_M68KEMU`. If the program changes the
action back, the next submission restores the program's own signal bit.
A native port borrowed through another kind of shadow keeps its task and
bit.

A queued reply on a `soft_port` signals the submitting task. At a clock
poll of the outer CPU loops, or in `wait_until()`, `m68k_service_softints()`
picks one `NT_REPLYMSG` still bound to that twin and sets `soft_called`. The
ports take turns among finished requests, and a handler that does not
return holds up the others.
Within a port the head of the queue goes first. Behind a
head that was already notified and left there, the order is that of the
request slots, not of completion. It then runs the interrupt that `mp_SigTask`
of the program port names through `exec_cause()`, on the task's nested CPU
with A1 = `is_Data`, A5 = `is_Code` and A6 = the 68k ExecBase.
`Disable()`, a raised IPL, a chipset handler and another `Cause()` of the
same task defer it. `Forbid()` does not. The handler runs under the program
lock. If a native wait releases the lock, each active handler keeps its own
task on `soft_owners` until it returns, and
`m68k_chipset_irq_active_for()` counts it as a task in an interrupt.

A handler can take the original 68k request with `GetMsg()` and submit it
again. Each submission clears `soft_called`. Even an immediate reply waits
for another poll or wait round. A reply left on the queue causes no repeat
call, and `CheckIO()` leaves it there. `WaitIO()` and `DoIO()` collect their
reply without running the interrupt, as do a close and a task exit.
If another task takes the reply with `GetMsg()` while one waits in `WaitIO()`
or `DoIO()`, the program's request gets the type of the reply and the slot
hold stays with the waiter.
`WaitPort()` tests the queue of a soft twin instead of a signal, since
`Wait()` hides the private bit. Task exit disarms every twin that targets
the task on the private bit, including one whose request is already closed.

`io_close_ready()` handles the bounded non-audio wait and collection.
Only a successful return lets the caller close and release the open.

Audio `DoIO()` holds a waiting mark through collection and any result
copy. Paula copy-out uses the other mark when it is available, so
it can finish if a peer clears its own mark first. Both audio abort
entry points can abort a pending, incomplete native operation on a
copy marked by a waiter. Exec-side abort skips an audio copy marked
for draining. The device vector keeps its existing pending-request check.
`CheckIO()` leaves native results on a marked copy for the task that
holds the mark. Audio close leaves a marked copy bound, and keeps its
original open while any copy still belongs to it. A later close, release
or context teardown can collect the copy after the mark clears.

The native worker acknowledges startup, command handling and shutdown
independently of the program's reply port. The port still carries ordinary
I/O replies, including when its action is `PA_IGNORE`.
The first open fails if the device cannot register with `task.resource`.
If the first open fails after launching the worker, it waits for the worker's
self-removal notification and unregisters the hook before allowing expunge.
The last native close does the same.
While the last close refuses new commands, supported I/O completes with
`IOERR_ABORTED`. Native `AbortIO()` returns that error without changing the
target. Both 68k abort entry points still return zero.

Submitting a bound request or releasing an audio copy can poll a draining mark
at lock depth one for up to ten one-tick delays. The caller releases the
lock for each delay and checks both the native address and program
address after taking the lock again. At recursive depth or while a
waiting mark is set it refuses without polling. The poll count does not
bound lock reacquisition, Paula queue waits or native device calls.
`OpenDevice()` on a marked audio copy or a copy retained on a departing
Process port returns `IOERR_OPENFAIL` without
polling. It also fails if the address is bound when the slot search ends.

If another task holds a mark on an idle copy through the polling
budget, or a scan of a full table with a marked copy finds no reusable
slot, `SendIO()` and `BeginIO()` can refuse. For a valid, writable 68k
audio request without a shadow, a refusal sets `io_Error` to
`IOERR_UNITBUSY` if the same copy is still draining, with no waiter,
pending work, outstanding start message or queued final reply. If the
address is unbound, this applies when the binding was lost during the
retry or the table is still full with a marked copy. On refusal, D0 holds
the error when the bridge writes it, and zero otherwise. A refused quick
`BeginIO()` completes with that error in program memory. A refused
`SendIO()` or non-quick `BeginIO()` posts no reply, so a program that
waits only for that message can wait indefinitely. The bridge leaves
the fields alone if an older operation may still reply, close is deferred
on the copy or its owner, or the bridge detects that the address was rebound.
A refused `DoIO()` returns `IOERR_NOCMD` without changing
`io_Error`.

The refused operation has no native completion. With no mapping or a
binding retained on a departed Process port, `CheckIO()` returns zero
and `WaitIO()` returns `IOERR_NOCMD`. With
an idle mapped copy and no final native reply to remove, `WaitIO()`
returns the program request's `io_Error` under the lock, including
`IOERR_UNITBUSY` after a refusal. `CheckIO()` returns zero
while the copy stays marked and can return its address when the mark
clears. Neither reports a separate completion for the refused
operation. If the address names live native work, these calls can
observe that work.

An original audio request is visible before its Paula attachment
finishes. The draining mark defers a close by another task until then, and
submissions on it check the waiting and draining marks. An
already-dequeued native reply can be returned by a collector while
Paula work is still in progress. The program lock arbitrates between a
program's `GetMsg()` and the `WaitIO()` of a single waiter removing the same
reply, not between two waiters on an audio request.
`WaitIO()` holds the binding across a release of the program lock so task
exit, teardown and close can leave it in place. It does not serialize
native collectors. Waiting for deferred native I/O can
still block when its reply port cannot wake the caller.
Reusing the same native address and program address
in the same slot can pass the identity check. The program must keep
its allocation live until `DeleteIORequest()` returns and serialize
deletion of it.
A live polling caller makes one release and one obtain across the wait and
collection. A recursive release can leave the program lock held. The bridge
classifies the lock release using the reply port under the lock and checks
the port again outside it. If a port is disarmed between those checks, the
remover can count a polling interval as an uncontrolled native wait.
When the poller sees the stop, it calls native `AbortIO()` once if the
request is eligible and still incomplete. The deadline for a native call
applies across the full plain release for this abort. The stopped poller
collects the reply under the lock. The bounded reply poll starts after any abort
returns. If the request is still incomplete at the locked sample after
50 one-tick delays, the poller detaches itself so the remover can return.
It keeps the binding marked and polls until it can collect the reply.
The program must keep the request and its buffers live throughout. Collection
clears pending and sets `NT_FREEMSG` if the mapping still matches. The
runner's `WaitIO()` thunk then skips copy-out.
`DeleteIORequest()` can poll a draining audio copy during release. After the
release attempt, it logs and refuses deletion if a native request is
still bound at that address, including a replacement bound during the wait.
A native sender can already have read the former wakeup
target when the bridge disarms a port.

Only devices in `known_devices[]` open: `timer.device`, `audio.device`,
`console.device`, `input.device`, `keyboard.device`, `gameport.device`,
`trackdisk.device`, `clipboard.device`. `OpenDevice()` requires a 32-byte
request header in program memory. A clipboard copy needs room for a
48-byte `IOStdReq`. It shares the unit with the open. It can exchange IDs
with the program only if 52 bytes fit and its own `mn_Length` is at
least 52. Otherwise the ID stays in that copy's native request.
With a valid header, an unsupported name
fails with `IOERR_OPENFAIL` and the log message "`<device>` is not supported
for 68k programs yet".

On failure, D0 holds the error. The bridge writes only to valid, unbound
requests. It sets `io_Error` to the same error and clears `io_Device` and
`io_Unit` where the low-memory write guard allows.

```plain
m68k: CreateMsgPort()                     generated thunk → MsgPort shadow
m68k: CreateIORequest(port, size)         size bytes in containment, mn_ReplyPort and mn_Length set
m68k: OpenDevice(name, unit, io, flags)   reply port → native port (shadow or twin);
                                          native request of the right size (timerequest,
                                          IOAudio, IOClipReq or IOStdReq); native OpenDevice;
                                          io_Device := an m68k device base (16 vectors) whose
                                          BeginIO/AbortIO (and timer.device's AddTime, SubTime,
                                          CmpTime, ReadEClock, GetSysTime; console.device's
                                          RawKeyConvert) are thunks; io_Unit as a handle
                                          (ConUnit address or -1 for console)
m68k: DoIO / WaitIO                       DoIO retires a completed main reply and refreshes the
                                          reply port if idle. If io_prepare refuses the command,
                                          DoIO returns the refusal's error. Otherwise io_prepare
                                          calls io_in
                                          timer DoIO: BeginIO once, quick returns directly
                                          timer waits: service interrupts while pending
                                          lock released around the native wait,
                                          held again to collect the reply
                                          io_out unless stopped during the wait
                                          WaitIO returns IOERR_NOCMD if unmapped, retained on
                                          a departed Process port or already waiting on a timer
                                          Idle open or copy returns the program's signed io_Error
                                          A peer gets the saved non-audio result after a task
                                          drain or stopped wait, without another removal
                                          After a stopped wait on an audio original, a peer
                                          gets the native error without audio copy-out
m68k: SendIO / BeginIO                    retire a completed main reply and refresh the port if idle
                                          io_prepare completes refusals with their error
                                          and replies unless quick. Accepted commands go
                                          through io_in and dispatch, io_out at once if quick
                                          PA_SOFTINT reply wakes the submitter for its interrupt
m68k: CheckIO                             zero if unmapped, unfinished, a marked audio copy,
                                          or retained on a departed Process port;
                                          otherwise returns the m68k request (io_out for
                                          non-idle non-audio requests or pending audio results)
m68k: AbortIO                             only for a request in flight; Exec skips draining audio
                                          copies and bindings retained on a departed Process port
                                          Returns zero even if native audio refuses the abort.
m68k: GetMsg(replyport)                   a replied request is recognised (m68k_ioreq_of) and io_out run
m68k: CloseDevice(io)                     ignores non-audio copies, moves them to an equal open
                                          or collects them before the last matching close
                                          aborts an in-flight non-audio request (including one
                                          with waiting/draining at entry) when the device has a
                                          unit (or timer.device), polls completion and marks
                                          within one bound, writes back completion fields,
                                          collects the reply and closes immediately; defers only
                                          on timeout, an uncleared mark at entry or during drain,
                                          a linked input handler reply, or a retained Process
                                          binding (deferred close waits for CloseDevice retry or
                                          teardown); an audio original stays open if it still has
                                          copies after the close attempt
                                          frees audio channels still allocated through this open
                                          under their saved keys before the native close
                                          The last native audio close waits for worker exit.
```

For `IND_ADDHANDLER` and `IND_REMHANDLER` the twin's `io_Data` stays null.
The bridge sends its own request pointing to its own native interrupt.
`IND_ADDHANDLER` installs a native input handler at the guest priority.
The input task tries the program lock and runs the handler on a dedicated
interpreter CPU and guest stack. The handler gets the guest event chain in
A0 and its data in A1, and returns the head in D0. It can call
`RawKeyConvert()` of console.device for that event and the default keymap,
and `Signal()` to wake a task of the program. `AllocMem()` and `AllocVec()`
allocate from the program heap. `FreeMem()` and `FreeVec()` can free
ordinary program memory. `PutMsg()` queues a 68k message to a port in
program memory, a `CreateMsgPort()` port owned by the program, or a native
twin of its port. The port must signal a task of the program on a bit
other than the emulator's private bit.
The instruction budget and the thunk boundary keep device
or library waits off the input task. If the lock is busy, the owner has
stopped, or the handler cannot finish, the chain passes through unchanged.

When a thunk calls Intuition with the program lock held, `DoSyncAction()`
can wait for input.device. The bridge passes any chain on immediately
if the owner is waiting on `SIGF_INTUITION` alone or is ready with that
wait mask and the signal pending. The event sent by `DoIO()` is on the owner's native
stack. A chain containing such an event also passes immediately, even
before the caller sleeps or after Intuition wakes it but before the reply.
This covers handlers above and below Intuition, including a chain with
`IECLASS_EVENT` / `IECODE_NEWACTIVE` from `ActivateWindow()`. The handler
misses that chain. There is no replay. Other deliverable chains, including
null events, still get a bid of up to 20 ms if the lock is busy.
If an earlier handler such as Commodities replaces the stack event before
the caller sleeps, the bid can start. The input task requests a wakeup
every 1 ms and passes the chain on as soon as it sees the Intuition wait.

After confirmed reuse, dispatch for handlers installed by the replacement
task uses that task's own running state.

The bridge projects up to 64 events, including raw-key history and the
scalar fields of pixel, tablet and new-tablet payloads. Opaque native
pointers stay on the native side. The entire returned chain is validated
before its links or fields are applied. A native event keeps the payload
address its owner gave it: when the handler returns it with the same kind
of payload, the scalar fields go into that payload. When the handler adds
a payload, drops it or changes its kind, the event is delivered as a copy
and the native event is left alone. Inserted events, copies and their
payloads are backed by native storage for the rest of the dispatch.
`IND_REMHANDLER`, `CloseDevice`, and task exit wait for the input task to
remove the handler before freeing that storage. `IND_WRITEEVENT` translates
up to 16 chained `InputEvent`s.

### IORequest Shadow Layouts

| Struct | m68k | AROS | Fields |
|--------|------|------|--------|
| IORequest | 32B | 72B | 12 |
| IOStdReq | 48B | 96B | 16 |
| timerequest | 40B | 80B | 14 |
| IOExtSer | 82B | 136B | 28 |
| IOExtPar | 62B | 112B | 21 |
| IOExtTD | 56B | 104B | 18 |
| IOAudio | 68B | 152B | 18 |
| IOClipReq | 52B | 96B | 17 |

### IDCMP Message Flow

Only the bridge's `OpenWindow` and `OpenWindowTagList` vectors mark
a Window entry as `program_window`. `OpenWindowTags` calls the latter.
A Window entry alone says nothing about who reads the port. System
requesters use native `SysReqHandler` and `window.class` uses native
`WM_HANDLEINPUT`. Their queues stay native, including a port shared
with a known native window. Workbench and screen ports are outside
this mechanism.

1. `window_userport_sync()` copies an Intuition port into a 34-byte MsgPort
   (type 4) at the address stored at Window offset 86. A program can instead
   store its own port there and call `ModifyIDCMP`. `window_userport_in()`
   attaches its native twin or a port from `CreateMsgPort`.
2. On return from graphics `WaitTOF` or DOS `Delay`, `idcmp_publish()`
   checks the calling task, the destination port and the empty program list.
   Under the same exclusion as Exec `GetMsg`, `idcmp_take()` takes only
   the native head. The reply port identifies Intuition and `IDCMPWindow`
   identifies the window. Conversion and replies run outside the port lock.
3. `imsg_to_m68k()` sets `mn_Length` to the 52 bytes of the copy, maps the
   reply port, window and gadget, copies mouse coordinates and timestamps
   and updates menu state. Outside publication it also copies the gadget
   and string state back.
   A classic requester's gadgets stay alive while a message naming them
   is being converted for publication or is still published. Publication
   leaves requesters and gadgets for the collection of the message.
   `idcmp_collected()` then ends the
   requester and copies the gadget and string state back, once, when
   `GetMsg` takes the copy or, if the program unlinked it itself, before
   its reply. The message entry records the program port address.
   `ml_addtail()` links the copy at port offset 20. If the copy or its
   reply port cannot be allocated, the native head is restored and an
   entry just made for the reply port is given back.
4. Publication leaves signals alone. `Wait`, `SetSignal` and `WaitPort`
   publish nothing. `WaitPort` returns a published copy without taking it.
   `GetMsg` unlinks and returns the copy first. For `GT_GetIMsg` the bridge
   puts the original back at the native head for GadTools to filter.
   A program can also unlink the copy itself. It must reply to input it
   takes. `ReplyMsg` replies natively and retires the mapping.
5. On private close the original goes back for Intuition's close drain.
   On disable or shared close the bridge clears the native `UserPort`,
   retires that window's linked copies and strips its input from the
   current queue. It deletes a private port before calling native
   `ModifyIDCMP(window, 0)`, which then sees a null port. Deleting an
   owned port or freeing a twin retires the publication before address
   reuse. Discarding a queued verify request clears its window, code
   and qualifier as in Intuition's close drain.

`GT_FilterIMsg()` reads the gadget of an `IDCMP_GADGETDOWN` message, and
a program can remove and free that gadget while the message is queued.
`gt_filter()` lets GadTools see the gadget only if it is in the window's
list or in the gadget map, and otherwise shows it an empty one for the
duration of the call. `GT_GetIMsg` runs the same loop as the native
function, `GetMsg`, filter, `ReplyMsg`, so that each message is checked.

An `IDCMP_IDCMPUPDATE` message carries the attributes of an object with
`ICTARGET_IDCMP` as a tag list in `IAddress`, which Intuition frees after
the reply. `update_tags_out()` makes the copy of such a message with room
for the tags behind it, in one block, and `imsg_to_m68k()` puts their
address in `IAddress`, never the address of a gadget. A message that is
met again keeps the tags it has. The attributes in `update_number_tag()`
keep their low 32 bits, whatever the value. Under any other tag, a pointer
into the program's memory, to a mapped gadget or to anything else with a
copy becomes the program's address of it. `DTA_Title`, `DTA_ErrorString`,
`DTA_Data` and `CLICKTAB_NodeClosed`, the tags in `update_pointer_tag()`,
never pass a native pointer on. If the program has no address for theirs, the
item becomes `TAG_IGNORE`. `STRINGA_TextVal` names the string
gadget's buffer. If the class allocated that, `update_text()` looks for the
gadget in the message's window, and the text goes behind the tags as it is
when the message is converted.

`OpenWindow`, `OpenWindowTagList` and system requester windows copy the native
`IDCMPFlags` to offset 82, including zero. The `ModifyIDCMP` thunk writes back
the resulting mask. A program can save the opening mask and restore it after
narrowing input without losing its port or signal bit if both masks are nonzero.

## Custom Chip and CIA Emulation

A program reaches its custom chips and CIAs through a table of functions,
`struct M68KChipsetBus` in `m68kemu_chipset.h`: `start`, the four register
accesses, `clock`, an optional `close`, Exec's side of the interrupt
registers (`ack` and `enable`), an optional `cycles` and the flag `parked`.
The interpreter's memory callbacks and the optional engine's host accesses
call the table of the program's context, as does the clock step of
`m68k_chipset_poll_irq()`. Interrupt delivery is no part of a table: the
dispatcher reads `INTENA` and `INTREQ` of `struct M68KChipset`, whoever
keeps them, and the interrupt vectors and the server chains are m68kemu's
for every set. Where the dispatcher acknowledges a request or turns a
source on or off for a server (`AddIntServer`, `RemIntServer`, an audio
request nobody takes), it does so through `ack` and `enable`.

There are two tables. `m68k_chipset_internal` is the set this section
describes, which forwards to the native devices and runs on the host's
clock; a context with no table of its own has that one. Its `cycles` is
NULL and its `parked` is TRUE: its requests are served while the program
waits in a native call, through `m68k_chipset_wait_us()` and the functions
near it. The other table is that of a library's chips (`m68kemu_chips.c`,
specified in `CHIPSET.md`): m68kemu opens `chipset.library`, lends it the
low part of the program's memory as Chip RAM, and passes it every register
access. Such chips keep the program's time. The interpreter tells them the
CPU cycles of each instruction through `cycles` (`AROSMoira::execute()` and
`chipsTime()`), and brings them to the program's time before a byte of
their Chip RAM is written (`chipsBeforeWrite()`) and before an exception or
a library call. Their `parked` is FALSE, and they have `idle` and
`sleep_us` in its place. The program's lock tells them when its last task
lets go of it and when a task has it again (`m68k_chips_asleep()` and
`m68k_chips_awake()`, from `gil_release()` and `m68k_gil_obtain()`): the
host's time in between is the program's. The wait functions take the chips
through that time and serve their requests where they come up
(`timed_wait_irq()`, with `M68KEmu_ServiceWaitIRQs()` running the handlers
as for m68kemu's own set); `CHIPSET.md` sections 5 and 7 say when.

Before a register access, `chips_blit_first()` reads `DMACONR` at successive
times while a busy blitter has priority and both DMA enables are set.
The wait adds to the program's time once, since `chipsTime()` passes only
the new cycles Moira counts.

`M68KEMU_CHIPSET` chooses the set for one program, as `M68KEMU_CPU` chooses
the engine: it is read once by `RunHunk` and `RunFile`, before the engine is
selected and the hunks are loaded, and the choice holds for the life of the
context. Unset, empty or `internal` is m68kemu's own set. Any other value is
the name of chips `chipset.library` is asked for. A request that cannot be
met, or a value of 31 characters or more, is refused as an engine that
cannot be had is: the call returns -1 with `ERROR_INVALID_RESIDENT_LIBRARY`
and a line, before any 68k instruction. A program that asked for other
chips never runs on these in their place. A request that is met leaves
`IoErr()` as it was. A library's chips need the interpreter, which alone
counts CPU cycles: with them `M68KEMU_CPU=auto` chooses it and says why in
its line, and `M68KEMU_CPU=jit` is refused.

Accesses to `$DFF000-$DFFFFF` (`(addr & CUSTOM_MASK) == CUSTOM_BASE`, with
`CUSTOM_MASK = 0xFFFFF000`) are intercepted in `read8/read16/write8/write16` and
dispatched to `m68kemu_chipset.c` with word offset `reg = addr & 0xFFE` (offsets
`0x200-0xFFE` are not mirrored back to `0x000-0x1FE`). A custom byte read calls
`m68k_chipset_read16(ctx, addr & 0xFFE)` (which still advances the beam by 2
clocks) and returns the high byte on an even address or the low byte on an odd
address. A custom byte write to `DMACON`, `INTENA`, `INTREQ`, `ADKCON`, a
blitter register (`0x040-0x074`), or a Paula channel register (`0x0A0-0x0DF`)
duplicates the byte into both lanes (`(val << 8) | val`) and calls
`m68k_chipset_write16()`, as on the OCS/ECS bus; other custom byte writes are
ignored (and recorded by `M68KEMU_TRACE_CHIPSET=1` only below offset `0x200`).
Input handler callbacks (`!ts`) cannot access custom or CIA registers.

At startup (`m68k_chipset_start()`), DMACONR reads `$03F0` (DMAEN, BPLEN,
COPEN, BLTEN, SPREN and DSKEN), ADKCONR reads `$1100` and INTENAR reads
`$602C`. Only INTEN, EXTER and PORTS are active in `intena`. The startup
bits in `intena_os` (VERTB and SOFTINT) do not raise an interrupt by
themselves. `RemIntServer()` of the last server puts such a bit back
there if the program had not cleared it through INTENA. All four CIA timer counters and latches start at `$FFFF`.

### Read Registers

| Offset | Name | Value |
|--------|------|-------|
| 0x000 | BLTDDAT | read-only; `blitter.data[BLIT_D]` (last computed D result, stored or not) |
| 0x002 | DMACONR | `dmacon` (bits 0-10) OR `0x4000` (`BBUSY`, set on size write until completion) OR `0x2000` (`BZERO`, set on size write and cleared on any nonzero computed result, stored or not) |
| 0x004 | VPOSR | `(beam_lof << 15) \| ((beam_v >> 8) & 1)` (PAL Agnus ID 0) |
| 0x006 | VHPOSR | `((beam_v & 0xFF) << 8) \| beam_h` |
| 0x010 | ADKCONR | stored `adkcon` (bits 0-14; stored bits have no effect yet) |
| 0x016 | POTGOR | `POTGOR_DEFAULT` (`0x5500`, no buttons pressed) |
| 0x01C | INTENAR | `intena` OR `intena_os` (bit 14 enables interrupts, bits 0-13 select sources) |
| 0x01E | INTREQR | syncs CIAs (`cia_sync()`), Paula word ends after DMA stops and the timed passes of locked channels with masked sources, then returns `intreq` (bits 0-14) |
| other | - | 0 (includes `JOY*DAT`, `CLXDAT`, `DSK*`, `SERDATR`, `POT0/1DAT`, and `0x200-0xFFE`) |

Every read calls `beam_advance(ctx, 2)`: 2 colour clocks per register access.

### Write Registers

| Offset | Name | Effect |
|--------|------|--------|
| 0x02A | VPOSW | sets `beam_lof` from bit 15, merges bit 0 into bit 8 of `beam_v` |
| 0x02C | VHPOSW | sets `beam_v[7:0]` from bits 15-8 and `beam_h` from bits 7-0 |
| 0x040 | BLTCON0 | stores full 16-bit word (`ASH[15:12]`, `USEA/B/C/D[11:8]`, minterm `LF[7:0]`) |
| 0x042 | BLTCON1 | stores full 16-bit word (`BSH[15:12]`, line/area/fill/desc flags) |
| 0x044, 0x046 | BLTAFWM, BLTALWM | stores first-word and last-word masks for channel A |
| 0x048-0x056 | BLTxPTH / BLTxPTL | sets high word (`[31:16]`) or word-aligned low word (`val & 0xFFFE`) of channel C (`0x048/04A`), B (`0x04C/04E`), A (`0x050/052`), D (`0x054/056`) pointer |
| 0x058 | BLTSIZE | OCS start: `height = val >> 6` (`0 -> 1024`), `width = val & 63` (`0 -> 64`), sets `busy = zero = TRUE`, runs `blit_run()` if `DMAEN \| BLTEN` enabled |
| 0x05A | BLTCON0L | writes low byte (`LF[7:0]`) of `BLTCON0`, preserving upper byte |
| 0x05C | BLTSIZV | ECS height: `val & 0x7FFF` (`0 -> 32768`); does not start a blit |
| 0x05E | BLTSIZH | ECS start: `width = val & 0x7FF` (`0 -> 2048`; if `height == 0` uses `32768`), sets `busy = zero = TRUE`, runs `blit_run()` if `DMAEN \| BLTEN` enabled |
| 0x060-0x066 | BLTxMOD | signed 16-bit word-aligned modulo `(WORD)(val & 0xFFFE)` for C, B, A, D (`0x068-0x06E` ignored) |
| 0x070-0x074 | BLTxDAT | stores data word for C (`0x070`), B (`0x072`, also updates shifted `b_hold`), A (`0x074`) |
| 0x096 | DMACON | waits for Paula port idle and settles due word ends and timed passes before set/clear (bit 15) on bits 0-10 (`0x07FF`). Starts word timing when a playing channel loses DMA and ends it when DMA resumes. Runs any pending blit if `DMAEN \| BLTEN` are now set, updates Paula audio DMA channels 0-3. Other DMA bits are stored for readback only |
| 0x09A | INTENA | set/clear (bit 15) on bits 0-14 (`0x7FFF`); wakes chipset waiters if any bit became newly enabled. If an audio source became enabled while a locked channel plays without passes and has not queued a repeat, the write then waits for Paula port idle, which can release the program lock, and can move locked channels to passes |
| 0x09C | INTREQ | syncs CIAs and settles due Paula word ends and timed passes before set/clear (bit 15) on bits 0-14 (`0x7FFF`), keeps only still-latched bits in `irq_retry` and `cia_requests`, re-asserts active CIA `/IRQ` lines, wakes chipset waiters for new requests |
| 0x09E | ADKCON | set/clear (bit 15) on bits 0-14 (`0x7FFF`); stored for `ADKCONR` readback only, no hardware effect yet |
| 0x0A0-0x0DF | AUD0-3 LCH/LCL/LEN/PER/VOL | per channel `ch = 0..3` at `0x0A0 + ch * 0x10`: `+0` `LCH` (bits 4-0 -> 21-bit chip addr), `+2` `LCL` (`val & 0xFFFE`; reevaluates DMA start if this channel has no program holder, DMA off, and `LEN` written), `+4` `LEN` (settles due word ends and timed passes, stores raw word, marks valid; if this channel has a program holder with DMA on and is played neither in passes nor in a vector group, submits a repeat write for the next pass unless the last one sent has the same pointer and length and still plays or waits, else reevaluates DMA start if DMA off; `0 -> 65536` words), `+6` `PER` (stores raw word, `0 -> 0xFFFF` in native requests, scaled by `m68k_audio_period()`), `+8` `VOL` (`val & 0x7F` clamped to 64); `+0xA` (`AUDxDAT`), `+0xC`, `+0xE` ignored |
| other | - | ignored (includes copper `COP*`, disk `DSK*`, serial `SER*`, `POTGO`, display/bitplane `BPL*`/`DIW*`/`DDF*`/`FMODE`, sprites `SPR*`, `COLOR00-31`, and `0x200-0xFFE`) |

`PER` and `VOL` send `ADCMD_PERVOL` only when the effective stored value changes,
DMA is active, and no reload is pending. Custom register tracing
(`M68KEMU_TRACE_CHIPSET=1`) records offsets below `0x200` only; ignored writes at
`0x200-0xFFE` are not counted.

### Blitter and Paula Audio

- **Blitter**: `blit_run()` completes synchronously when both `DMAEN` (`0x0200`)
  and `BLTEN` (`0x0040`) are set in `dmacon`; if either is clear, `blitter.busy`
  remains set (`DMACONR` bit 14) until a `DMACON` write enables both. Supports
  area mode (ascending/descending, A/B/C/D channels, shifts, masks, minterms,
  inclusive/exclusive fill with `FCI`, `BZERO`) and line mode (`SUD`/`AUL`/
  `SUL`/`SIGN`/`SING`). Out-of-range reads (outside `[0, M68KEMU_CHIP_END - 2]`
  or `ctx->mem_size`) return 0; out-of-range or `low_guard`-protected writes are
  dropped; successful writes call `m68k_planar_touch()` only when
  `ctx->plane_base` is set. Completion sets `INTF_BLIT` in `intreq`.
- **Blit queue**: `QBlit()`, `QBSBlit()` and `DisownBlitter()` run the queue
  at once and wait for a blit that has no DMA. In an interrupt server that runs
  during a private DOS wait (`ctx->packet_held`) they only queue the node or
  release the blitter, also when DMA is on. `m68k_file_packet()` gives back its
  hold on the program lock and then calls `m68k_blitter_resume()`, which runs
  the queue in the usual order: nodes of `QBSBlit()` before those of `QBlit()`.
  A `QBSBlit()` node queued later in the wait can therefore run before an
  earlier `QBlit()` node. If a blit still waits for DMA, the DOS call returns
  when another task has enabled it. If only the waiting task would enable it,
  after the call, the call never returns. A native call does not help such a
  program: the server then runs on that task as soon as DOS has returned, and
  its `QBlit()` waits there. While a task owns the blitter, its
  `DisownBlitter()` runs the queue. Completion of a blit does not. After a
  fault or a removal the queue does not run any further, and the cleanup
  routines of the nodes left in it may never be called.
- **Paula audio** records the holder request, device and allocation key on
  each channel. `m68k_paula_attach()` updates only the channels in the
  returned mask. Native writes and controls use that channel's saved key
  and single unit bit. Separate opens can play together. At every audio
  submission and collection `m68k_paula_granted()` saves the keys the device
  has granted since the last one, so the program can collect the replies in any
  order. A reply attaches only the channels whose saved key is still its own.
  If several grants are new, the one with the higher precedence is taken for
  the later. That guess decides only which open the sound is attached to.
  With no program allocation, register-only playback requests all four
  channels privately at `ADALLOC_MINPREC` with `ADIOF_NOWAIT`.
  Both paths submit a `cycles = 1` write on DMA start.
  On the private allocation, `paula_poll()` latches `INTF_AUD0..3`
  in `intreq` after a successful completion. The next write waits while that
  request is set and enabled, whatever the priority level, or while level 4
  is in service.
  On program channels played neither in passes nor in a vector group the `LEN`
  write submits the loop as a `cycles = 0` write behind the first pass
  (`paula_repeat()`). Writing the same `LC` and `LEN` again does not touch
  that request, as players refresh them on every tick. Behind an active write
  it is sent without `ADIOF_PERVOL`, so it keeps the period and volume that
  the channel has when it starts. Another loop replaces a waiting one. If a
  loop plays, the new one is queued behind it and `ADCMD_FINISH` with
  `ADIOF_SYNCCYCLE` ends the playing one with its pass.
  A failed private write clears that channel's `DMACONR` bit and leaves `INTREQR`
  unchanged. Polling does not retry it. The program can set the channel bit
  again in `DMACON` with or without clearing it first. On the next valid start,
  `ADIOERR_NOALLOCATION` requires a fresh open. After `IOERR_ABORTED`,
  `CMD_READ` checks whether the key still owns the channel. If ownership
  cannot be confirmed, the same private open is attempted again.
  On a program allocation, `paula_lock_starts()` looks at DMA start for a
  pending `ADCMD_LOCK` with the same device, key and channel. If the
  `INTENA` bit is set for at least one of the locked channels that start
  together under that key, or for one that already plays in passes under it,
  `paula_start_pass()` plays them all one pass at a time. The state of
  `INTEN` does not matter. If all are masked, they use the repeat path below.
  `paula_time_repeat()` still sets the request of the start in `INTREQ`, and
  `paula_sync_words()` sets it again at the end of each pass. The device does
  not report those ends, so they are timed on the E clock from `LEN` and
  `PER`, with periods below 124 counted as 124 like in the device. A pass ends
  after the length that was sent for it, whatever the registers hold by then.
  The next one has the length of the repeat that was sent, or of the register
  if none was. A period change applies to the rest of the pass at once.
  A later `INTENA` write that enables the source of such a channel, or of one
  of the same key already in passes, reaches them through
  `paula_lock_enable()`. It moves the channels of that key that have not
  queued a repeat yet over to passes and ends the timing. A request that is
  still set then interrupts, and one the program has cleared does not come
  back. After a new `LEN` the repeat stays until the next DMA start. In both
  cases the bridge remembers the request slot and rechecks it when polling.
  Each accepted pass takes `LC` and `LEN` before setting the channel's request
  in `INTREQ`. Completion makes the channel ready for reload. The bridge
  collects the reply, but the next pass waits until an enabled request has
  been served and its level 4 handler has returned, even if the handler
  acknowledged it earlier. A disabled source does not hold the reload.
  A write error stops DMA of a channel in passes. A channel on the timed
  repeat keeps its DMA bit, but its requests end. The bridge looks for the error
  before it sets the request for the end of a pass, so an error that the device
  reports just after that look can still be followed by one request. Without a
  repeat the requests also end after a pass if the registers then describe no
  memory of the program. The next `LEN` with a
  buffer that plays sets a request and starts the timing again.
  Losing the key or the pending lock
  retires the channel and clears its DMA and interrupt bits. The program
  collects the lock reply and must still free a contested allocation.
  Without a lock, an audio `SetIntVector()` handler with its source enabled
  at DMA start can serve several channels. `INTEN` may still be clear then.
  The requests stay set until it is turned on, while the passes go on
  without waiting for the handler. Unlocked
  channels started by the same `DMACON` write with the same holder, device
  and key form a group. Each pass latches all their `LC` and `LEN` values
  before setting every accepted channel's `INTREQ` bit, including masked
  sources, and sends one cycle per channel. The group reloads after its
  last write completes, no enabled request of the group remains and level 4
  service of the group has returned. An older masked request alone does not
  hold another group, which can reload while a handler polls `INTREQR`.
  A stopped, freed or lost channel leaves its group and the others go on.
  Freeing or losing it clears its request. A write error stops only that
  channel of the group.
  A `DMACON` stop leaves the request of a locked or grouped channel set and
  starts word timing as below.
  On a program allocation, polling checks both the initial write and the
  repeat for loss. For a write aborted with `IOERR_ABORTED`, `CMD_READ`
  checks the key. Confirmed loss removes only that channel from the
  allocation mask.
  A parked `Wait()` polls private playback, playback in passes and vector
  groups at intervals of at most 1 ms when the wait timer is available.
  For `ADCMD_FREE` the bridge matches the device and key and uses the
  returned `io_Unit` mask, including the owned subset on
  `ADIOERR_NOALLOCATION`. A copy and the holder can both free channels.
  A free that overlaps an attached allocation waits for the Paula port
  before native submission. The slot stays marked during the wait. Removal
  during that wait leaves the command unsent. The native worker resets the
  owned channels before acknowledging the free, so the bridge withdraws the
  pending interrupts under the same program lock and collects the
  write replies without another flush. Partial release retains `LC`, `LEN`,
  the length-valid flag, `PER` and `VOL`. Freeing a channel or losing it to
  another open withdraws its interrupt request, also one from a word that
  ended after DMA was stopped. A handler that has already been entered runs
  to its end.
  If the command has completed at `BeginIO()` return, the bridge applies
  the result immediately, leaving any asynchronous reply for collection.
  `audio.device` writes one 32-bit stereo stream (`AHIST_S32S`) to shared
  `ahi.device` unit 0 (V6 or later). Each side holds the sum of two channels
  without clipping. The mixer halves each contribution to leave room for
  the other channel. With stereo panning, AHI halves it again at center,
  leaving each channel about 12 dB below a separate hard-panned AHI voice.
  A successful write reply means the worker consumed the samples.
  The nominal delay over a direct AHI write is 65 ms. A late handover can
  cause a gap. ADCMD_PERVOL takes effect at its logical arrival frame, or
  at the next cycle boundary on a playing channel with ADIOF_SYNCCYCLE.
  A period change at that boundary, including an immediate change stamped
  there, starts the next sample with a fresh fractional phase if the step changes.
  Loops and queued writes cross AHI block boundaries. A short refill can
  join an unobserved idle interval. When the ring fills with both AHI slots
  held, the worker drops the oldest unsubmitted PCM and keeps advancing the
  logical timeline. Output resumes from retained PCM when slots return.
  The worker completes earlier commands
  and cycle ends before it applies a collected AHI error. The error fails
  outstanding writes and later audio commands until the device reopens.

  A program gives periods in PAL colour clocks (3546895 Hz), while
  `audio.device` divides 3579545 Hz unless the native `GfxBase` has the
  `PAL` display flag. `m68k_audio_period()` makes the same choice and
  scales the period for an NTSC clock, to the nearest one and at most
  65535. Shorter periods count as 124 first. `io_in()`, `paula_send()` and
  `paula_control()` pass it to the native request. The program's word and
  `AUDxPER` keep their value, so a request sent again is not scaled twice.

  On either allocation, clearing a playing channel or the DMA master in
  `DMACON` stops native output and starts interrupt-driven word timing.
  A word takes two periods. `AUDxPER` gives the period in colour clocks,
  with zero counting as 65536, less than 124 counting as 124 like in the
  device, and five clocks per PAL E tick. At each
  word end Paula sets `INTF_AUDx` if it is clear. If it was already set,
  the channel goes idle and leaves the request pending. Enabling DMA
  again ends this mode and preserves any pending request.

  `paula_sync_words()` advances all due words and timed passes on `INTREQR`
  reads, before `INTREQ` and `DMACON` writes, on clock polls and during
  chipset waits.
  If a channel has a word in progress, a write that changes `AUDxPER`
  settles due words at the old period before storing the new value.
  A sole vector clears its request through `INTREQ`. Exec settles due
  words before clearing a shared chain's audio request at the end of
  the chain, even if the task exits.
  A clear acknowledges any request already due. A clear before the first
  word ends lets that word request an interrupt. An eligible level 4
  handler gives a parked task a deadline at the next word end.

  Allocation changes, failed writes and teardown do not start word timing.
  On an attached channel a failed repeat leaves DMA selected if the key
  still owns the channel. If the initial write succeeded, a later DMA stop
  still starts word timing.

### Beam Counter

PAL timing: `PAL_LINES_PER_FRAME` 313 x `PAL_CLOCKS_PER_LINE` 227.
`beam_advance(ctx, ticks)` adds `ticks` to 8-bit `beam_h`, wraps at 227
incrementing `beam_v`, and wraps `beam_v` at 313 toggling `beam_lof`. If
`VHPOSW` writes `$FE` or `$FF` into `beam_h`, the next custom read (`+2`) rolls
8-bit `beam_h` over before the 227 check and leaves `beam_v` unchanged. The beam
only advances on register reads, not per instruction.

### CIA-A and CIA-B

Canonical byte addresses `$BFEx01` (CIA-A, level 2 `INTF_PORTS`) and `$BFDx00`
(CIA-B, level 6 `INTF_EXTER`) are decoded by `cia_decode()`: bits 1-7 are
ignored, so any odd byte in `$BFE000-$BFEFFF` or even byte in `$BFD000-$BFDFFF`
selects register `(addr >> 8) & 15`. Wrong-lane bytes and word accesses in
`$BFD000-$BFEFFF` fall through to guest memory. Native `timer.device`
`ReadEClock()` ticks drive both clocks: timers scale elapsed native ticks to the
PAL E-clock (709379 Hz) when E-clock input is selected, while TOD scales elapsed
native ticks directly to 50 Hz (CIA-A) or 15625 Hz (CIA-B).

| Reg | Name | Read | Write |
|-----|------|------|-------|
| 0 | PRA | `pra` if nonzero, else `0xFF` (no buttons, no disk change) | stores `pra` (no hardware pin side effects) |
| 1-3 | PRB, DDRA, DDRB | stored byte | stores byte (no hardware pin side effects) |
| 4-7 | TALO, TAHI, TBLO, TBHI | syncs CIA, returns current 16-bit counter low/high byte | syncs CIA, writes latch low/high byte; high-byte write in one-shot (`RUNMODE`) always reloads `counter = latch`, sets `START`, and wakes waiters (even if already started), or reloads if stopped in continuous mode; decreasing Timer A latch wakes waiters if `START` is set on both timers and B counts A underflows |
| 8-10 | TODLO, TODMID, TODHI | syncs CIA; reading `TODHI` latches the 24-bit count until `TODLO` is read (50 Hz CIA-A, 15625 Hz CIA-B) | syncs CIA; discards value if `CRB` bit 7 (`ALARM`) is set (no TOD alarm); otherwise writes byte of 24-bit TOD; writing `TODHI` stops TOD, writing `TODLO` resumes TOD with `tod_phase = 0` |
| 11, 12 | unused, SDR | syncs CIA, returns 0 | syncs CIA, discards value (no serial shift register or SP interrupt) |
| 13 | ICR | syncs CIA, returns `icr_pending \| (icr_irq ? 0x80 : 0)`, clears `icr_pending` and `icr_irq` (does not clear Paula `INTREQ`) | syncs CIA, set/clear (bit 7) on enable mask bits 0-4 (`m68k_cia_able()`), asserts/reasserts `PORTS`/`EXTER` if an enabled source is pending or `icr_irq` is already set, wakes waiters if any enable bit changed from 0 to 1 |
| 14, 15 | CRA, CRB | syncs CIA, returns stored control byte (bit 4 `LOAD` always 0) | syncs CIA; bit 4 (`LOAD`) reloads `counter = latch` (strobe-only, not stored); stores `val & ~0x10`; wakes waiters if running and mode/start/input changed or counter decreased |

All reads and writes at register indices 4-15 call `cia_sync()` first (including
index 11, `SDR`, and discarded `ALARM` TOD writes), which can advance timers and
latch interrupt requests. Timer A counts E-clock ticks when `CRA` bit 5
(`INMODE`) is clear (0 ticks when set: external `CNT` is not emulated). Timer B
counts E-clock (`CRB[6:5] == 00`), Timer A underflows (`10`), or 0 ticks
(`01`/`11`). Timer underflows set `CIAICRB_TA` (bit 0) or `CIAICRB_TB` (bit 1)
in `icr_pending`, and `icr_enable` gates setting `icr_irq` and latching
`INTF_PORTS` (CIA-A) or `INTF_EXTER` (CIA-B) in Paula `intreq`. Delivering that
latched request to `ciaa.resource`/`ciab.resource` `AddICRVector` handlers or
Exec interrupt chains also depends on Paula `INTENA`, CPU interrupt state, and
the installed vector or chain (and during `Wait`/`Delay`, on the emulator's IRQ
stub remaining installed for that level).

## Thunk Generator Toolchain

### m68kemu_thunkgen.py

- **Input**: Amiga FD files (`*_lib.fd`) and, optionally, NDK `clib/*_protos.h`
- **Output**: `m68kemu_thunks_gen.c` — one `static IPTR thunk_<lib>_<Func>()`
  per function, a `{ lvo, thunk }` table per library terminated by `{ 0, NULL }`,
  a `_count` constant, and the `m68kemu_all_gen_libs[]` registration table
- **Classification**: see [Auto-Generated Thunk Type
  Translations](#auto-generated-thunk-type-translations); without a prototype the
  generator falls back to register class (A registers are pointers, D registers
  scalars unless listed in `DPTR_OVERRIDES`)
- **Skip lists**: `SKIP_LIBRARIES` (78), `SKIP_FUNCTIONS` (200), `VOID_FUNCTIONS`
  (425)

### gen_offset_extractor.py and gen_shadow_layouts.py

`gen_offset_extractor.py` scans the NDK headers (`exec`, `dos`, `intuition`,
`graphics`, `utility`, `workbench`, `devices`, `libraries`, `resources`,
`datatypes`; some headers, structs and fields are skipped because their layouts
differ or cannot be probed) and writes a C file that emits `OFF|Struct|field|
offset|size|member|` and `SIZ|Struct|size|header|` lines through
`offsetof()`/`sizeof()`, recursing into embedded structs so every scalar leaf
field is listed. `member` is the path the field was probed by
(`lib_Node.ln_Name`), `header` the file that declares the struct. Compiled with
the m68k compiler this gives `m68k_offsets.txt`, which is checked in.

`gen_shadow_layouts.py` writes `m68kemu_shadow_layouts.h` from that file alone.
A field of 1, 2 or 4 bytes that names a member becomes a `SHADOW_FIELD()` row;
a field without a member has no native counterpart and gets none. The header
includes the files the `SIZ` lines name, and the compiler of the target resolves
each member, so nothing in it has to be generated again for another target or
after a change to a public struct. A 4-byte field is a pointer only where the
native member is 8 bytes wide, so on a 32-bit target no field would be one;
`mmakefile.src` builds the library for x86_64, aarch64 and riscv64.

The checked-in file is not one run of the extractor. 41 of its lines were rows
of the header before they were lines of the file, and 143 lines name no member
because the header never carried them; the `tc_SigExcept`, `tc_UserData`,
`tc_TrapData`, `tc_TrapCode`, `tc_TrapAlloc` and `tc_TrapAble` lines of `Task`
and `Process` and the `TaskTrapCode` and `TaskTrapAlloc` lines of `ExecBase`
name none on purpose (see Missing Structs). New lines are merged into it; a plain
replacement would change which fields a program sees.

The three `DrawInfo` lines after `dri_Depth` (`dri_Resolution.X`,
`dri_Resolution.Y`, `dri_Flags`) are merged lines of that kind. The extractor
reads a struct body up to its first closing brace, which in `DrawInfo` is the
one of the unnamed struct of `dri_Resolution`, and it skips every field named
`X` or `Y`; it never probes them. `dri_CheckMark` and `dri_AmigaKey` have no
line: they point at native Images, and the program finds 0 there.

The `ColorMap` line for `Flags` at +0 is merged as well. The extractor skips
every field named `Flags`, so the program found 0 where the native ColorMap
keeps its `CMF_` bits, which have the same values in both headers.

## Diagnostics

- `SetEnv M68KEMU_TRACE 1`: per-call trace lines (`CALL`/`GEN` with registers and
  the last PCs), exception dumps with the 512-entry PC history, and a watchdog
  process ("m68kemu watchdog") that prints the instruction count and PC every
  2 seconds. `M68KEMU_TRACE msg` starts the trace at the first IntuiMessage;
  `M68KEMU_TRACE end` records the last 2048 library calls (`ctx->callring`) and
  prints them when the program ends, after 10 seconds in one call, or at 60
  seconds.
- `Set M68KEMU_TRACE_CHIPSET 1` enables the register histogram for programs
  launched from that Shell. `SetEnv M68KEMU_TRACE_CHIPSET 1` sets it globally.
  The interpreter and optional engine count register reads and writes for each
  program and its guest tasks. Custom byte lanes share a row at the even word
  address in `$DFF000-$DFF1FE`. CIA mirrors share the canonical address for
  their register. The serial log shows nonzero rows, busiest first, when the
  last task using the program's emulation context exits. The trace is off by
  default.
- `M68KEMU_CLASSICBORDERS 0` turns off the window growth for the decoration.
- `M68KEMU_CPU jit` or `auto` runs the program on the optional engine, with one
  line saying so and one with its counters, both recorded as Information
  (The Optional Engine, above).
- `m68k_log()` sends messages about a program (unsupported function, library
  missing, unhandled exception, shadow table full) to `log.resource` as
  Error entries, including refused `UnLoadSeg()` values (see dos.library
  above). `m68k_log_info()` sends the `UnLoadSeg()` notice for a seglist
  left in the program's memory as an Information entry. LogDump and the
  log viewers show these entries. With call tracing on, both kinds also
  go to the debug output.

## Test Infrastructure

### Host-Side Tests (no AROS required)

`developer/debug/test/m68kemu_host/Makefile` builds with `-std=c++20` against the
stub headers in `stubs/` (`aros/`, `dos/`, `exec/`, `proto/`) and includes the
production sources directly. The device runners require the current request,
wait and task-exit definitions from the selected source tree.

| Test | File | What it tests |
|------|------|---------------|
| t_ctx | test_m68kemu.cpp | context create/destroy, `mem_size == M68KEMU_MEM_SIZE` |
| t_heap | test_m68kemu.cpp | heap alloc/free/reuse |
| t_stress | test_m68kemu.cpp | 1000 × 64-byte allocations, free all, then a 100 KB allocation |
| t_endian | test_m68kemu.cpp | big-endian `read16/write16/read32/write32` |
| t_xlat | test_m68kemu.cpp | pointer translation round trip |
| t_libbase | test_m68kemu.cpp | fake library base setup, A-line opcodes in the slots |
| t_exec_moveq_rts | test_moira_exec.cpp | `MOVEQ #42,D0; RTS` → 42 |
| t_exec_add | test_moira_exec.cpp | `MOVEQ #10,D0; ADDI.W #32,D0; RTS` → 42 |
| t_exec_divisions | test_moira_exec.cpp | Word division flags, branches, overflow and vector 5 |
| t_exec_loop | test_moira_exec.cpp | loop summing 1..10 → 55 |
| t_exec_memory_access | test_moira_exec.cpp | `MOVE.L` store/load round trip |
| t_linea | test_moira_exec.cpp | Vector 10, moved VBR, thunk returns and bounded fault paths |
| t_exec_setsr | test_moira_exec.cpp | `SetSR()` answers the caller's SR, takes the interrupt mask and condition codes its mask names and keeps the rest, never the supervisor or trace bits, and the next call returns with the flags of its own result |
| t_fline_after_040 | test_moira_exec.cpp | an unhandled F-line after `CINVA`, with or without a `NOP`, reaches the fault stub with the correct PC in the report and frame and the correct frame vector word. A program's vector 11 handler runs and stays installed |
| t_exec_task_final | test_moira_exec.cpp | an `AddTask()` entry on the stack the program supplied, and its `finalPC` routine with the entry's D0 |
| t_cache_supervisor | test_moira_exec.cpp | supervisor CINV and CPUSH with a Line-F handler of the program take no exception, keep registers, CCR and the vector, take the time of a NOP and drop the engine's translations; a cache word without a scope and a user-mode `CINVA` reach the handler |
| t_stubs_in_rom | test_moira_exec.cpp | with `ctx->stubs_in_rom` the program writes 0x100-0x1BF and m68kemu writes nothing there, writes to the stubs at 0xF81000 are dropped and those next to them are made, and a library call (also with the Line-A vector at 0x100), `Supervisor()`, an unknown MOVEC, a vertical blank with a handler and a TRAP through an empty vector at 0x158 all pass through the stubs there; the guards of `CopyMem` and of the thunks follow |
| t_first_eight_bytes | test_moira_exec.cpp | a program without a library's chips: its writes to 0 and 4 are dropped and address 4 stays its ExecBase; with `ctx->stubs_in_rom` long, word and byte writes to 0-7 stay, a cleared address 0 reads 0, library calls go on, and a callback's CPU does not prefetch from what the program left at address 4 |
| t_mmu_off, t_mmu_user_privilege | test_moira_exec.cpp | PFLUSH and PTEST preserve registers and CCR, PTEST preserves reset and written MMUSR, and user mode takes vector 8 with the correct stacked PC and SR |
| t_mmu_movec_* | test_moira_exec.cpp | MMU MOVEC masks, per-CPU reset, PC and CCR, custom vector 4, vector 8, and preservation of USP and MMUSR across preemption |
| (integration) | test_hello_thunks.cpp | A-line trap → `OpenLibrary` and `PutStr` thunks → return |
| t_decline_*, t_moveq_*, t_no_cpu_*, t_run_fails | test_engine.cpp | the engine slice with two small test engines: a program ends as without an engine, values and flags of an engine come back, no engine CPU with `auto` and with `jit`, a `run()` that fails, and which start lines are information and which are errors |
| t_decline_mmu_movec | test_engine.cpp | MMUSR write and read through engine decline, with execution resuming across both transfers |
| t_attnflags | test_engine.cpp | ExecBase word and 68k startup test of `AFF_68881` with the FPU profile, the interpreter and `auto` fallback |
| t_fpu_rte_format3, t_fpu_step_exception*, t_fpu_run_exception* | test_engine.cpp | format 3 RTE and vector restoration, and format 0 and 3 arithmetic FPU exceptions from a Line-F step and a slice including VBR 0 |
| task trap | regressions/run_trapcode.py, test_trapcode.cpp | `tc_TrapCode` entry and return, FPU arithmetic frames of formats 3 and 0, the default handler and the stack limits |
| engine profile | regressions/run_engine_profile.py, test_engine_profile.c | base and 68040 FPU profile negotiation, including selection of 1.2 exception delivery and fallback when it is unavailable |
| library loading bounds | regressions/run_library_loading_bounds.py, test_library_loading_bounds.cpp | the 68k disk library loader and its image helpers extracted from the sources, on well-formed libraries and malformed images (sizes, init tables, function tables, a Resident outside its hunk); a refused attempt gives back every block it took and no other; 27 cases |
| hunk file loader | regressions/run_hunk_file_loader.py, test_hunk_file_loader.cpp | `M68KEmu_LoadHunksFromMemory()` and `rd32()` extracted from the sources, on well-formed and malformed hunk files; 33 cases |
| overlaid files | regressions/run_overlay_file.py, test_overlay_file.cpp | `RunFile()`, the hunk loader, the file handles and `m68k_context_release()` extracted from the sources, on small overlaid files; the fixture stands for dos and the program; 11 cases |
| IntuitionBase lock | regressions/run_ibase_lock.py, test_ibase_lock.c | the `LockIBase()` and `UnlockIBase()` thunks the tables name and `m68k_ibase_task_end()` extracted from the sources, on a model of the native semaphore: a task that ends with the lock, another task's lock, and the three ends of a task in the sources; 10 checks |
| seglist copy | regressions/run_seglist_copy.py, test_seglist_copy.cpp | `M68KEmu_LoadHunks()`, `M68KEmu_ImageHunk()` and `M68KEmu_FreeHunks()` extracted from the sources, on seglists in order and not, with the relocation list of `dos/doshunks.h`; 22 cases |
| child projection | regressions/run_child_projection.py, test_child_projection.c | `create_proc`, `child_entry`, the `CreateNewProc` and `CreateProc` entries, the tag walker, the Process registry and the seglist copy extracted from the sources with a recording fixture: 193 checks in eight groups, among them a cancelled child, an owned copy and duplicate `NP_FreeSeglist` tags |
| memory bounds | regressions/run_memory_bounds.py, test_memory_bounds.cpp | compiles `m68k_read16/32`, `m68k_write16/32` and `AROSMoira::read16/write16/read16OnReset/read16Dasm` extracted verbatim from the sources against a fixture; arenas of 0, 1, 2, 3, 4 and 17 bytes, the last complete word/longword, partial accesses, wrapping addresses near `UINT32_MAX`; rejected writes leave memory unchanged; custom-register dispatch, both sentinels and the low-vector guard; `--sanitize` adds ASan/UBSan |
| device IORequests cleanup | regressions/run_device_ioreqs_cleanup.py, test_device_ioreqs_cleanup.c | task exit and teardown, peer submissions, audio reply routing and writeback, retained requests and late completion |
| Paula allocations | regressions/run_chipset_bus.py, test_audio_allocations.inc | lock replies, reload after the handler, exit of a locking task, independent keys, partial frees and takeover |
| device reply interrupts | regressions/run_device_softint.py, test_device_softint.inc | private wake, callback registers, resubmission, delays, a private DOS wait, collection and retirement |
| unlocked audio vectors | regressions/run_audio_vector.py, test_audio_vector.inc | grouped DMA starts and reloads, level 4 dispatch, stop and key loss |
| copied non-audio IORequests | regressions/run_io_copied_requests.py, test_io_copied_requests.c | timer, keyboard, console and input copies through the request paths, clipboard writes, update and reads across requests, clipboard, trackdisk and keyboard refusals with separate replies, unmatched copies, owner close with completing and stalled copies, slot pressure, saved results, address reuse and teardown; the PAL E clock and its waits on native clocks of several rates |
| input close and drain | regressions/run_input_close_drain_race.py, test_input_close_drain_race.c | a drain during handler removal, deferred close and replacement during a close delay |

`make test` runs all of them; `make test-memory-bounds` and
`make test-memory-bounds-sanitize` run the regression alone (see
`regressions/README.md`). `make_m68k_test.py` writes minimal hunk binaries.

### AROS-Side Tests

`developer/debug/test/m68kemu/mmakefile.src` builds two programs:

- `test_m68kemu` (`test-m68kemu`): opens `m68kemu.library`, writes an embedded
  hunk binary (`MOVEQ #42,D0; RTS`) to `RAM:`, calls `RunFile` (LVO 6) and
  expects 42
- `RunM68K` (`test-m68kemu-runm68k`, installed in `C:`): runs any m68k binary
  through `RunFile` with the remaining arguments

### Test Gaps

- The child IRQ fixture uses a simulated clock for CIA and VBlank.
  Real interrupt and beam timing still need target coverage.
- No tests for `Supervisor()` or the 68040 instruction emulation
- The packet guard fixture calls manual, generated and saved entries.
  Coverage of unimplemented vectors remains limited.
- The hunk loaders, the seglist copy and the 68k library loader are tested on the
  host only, through the extracted functions above, not on AROS
- No tests for the heap regions, `AllocAbs`, pools or heap exhaustion
- The child IRQ and file packet fixtures use simulated scheduling and
  replies. Console timing and SMP need target coverage.
- No tests for the shadow engine, the taglist translation or device I/O

## Known Bugs and Limitations

Messages the code prints mark the first group.

- An LVO that reaches lookup without a matching thunk returns 0 and logs
  "`<lib>` function -N is not supported yet"
  (`m68kemu_moira.cpp`).
- A 68k library whose Resident is not `RTF_AUTOINIT` is not loaded
  (`m68kemu_m68klib.c`).
- Hunk block types other than those listed under [Loading a
  Program](#loading-a-program) fail the load (`m68kemu_memory.c`).
- An overlaid file runs only through `RunFile()`: started from the Shell, or
  loaded by a program with `LoadSeg()`, it is refused by dos. Only the root is
  loaded. The overlay manager that asks dos to load its nodes, with the
  three-argument form of `LoadSeg()` and a global vector at +20 of the first
  hunk, gets neither.
- Devices outside `known_devices[]` do not open (`m68kemu_devices.c`).
- A mapped Window can belong to another program.
  A close outside the bridged paths above bypasses console cleanup.
  Keep the native Window live until the unit is closed.
- When tasks of the same program close the same Window through
  `CloseWindow` or `FreeSysRequest`, the later close can match a
  replacement Window that reuses its native and program addresses.
- A window that `window.class` closes drops the entries of its Window and
  port. The copies of its `RastPort` and `Layer` stay until the program
  ends.
- If `WM_ICONIFY` leaves the window open, device requests on its
  `UserPort` have already been detached. A finished one keeps its result
  for `WaitIO` and posts no message to the port.
- A stalled drain, repeated new opens or a busy UserPort can defer window closure.
  Earlier units may already be closed. A stalled unit marked
  `close_deferred` refuses further commands on the open and its copies.
  `CloseWindow`, `FreeSysRequest` and `DisposeObject` return no status
  to signal refusal. The program must retry a deferred close itself.
  Once a request has lost its Process port (`lost_process_port`), the
  drain cannot succeed on retry.
- A retry that passes the initial drain runs the program's destructor
  again after a refused superclass disposal.
- `WM_CLOSE` can return zero when a peer has already closed the
  Window during the drain. The bridge skips the second close.
- If native `WM_ICONIFY` leaves the window open, its mapping remains
  but its console units have already been closed.
  This happens on a second `WM_ICONIFY` after reopening with `WM_OPEN`.
- If the program's dispatcher handles `WM_CLOSE` or `WM_ICONIFY` without
  closing the window, the console units drained before dispatch stay
  closed.
- Finish reads before closing the window. A close can abort a pending
  read and consume its reply, leaving `IOERR_ABORTED` in the request.
  A task in `Wait` may wake to an empty port and `WaitPort` may keep
  waiting. A reader already in `WaitIO` can collect the abort itself.
  After the binding is gone, `WaitIO` returns `IOERR_NOCMD`.
- `RawKeyConvert` returns -1 once window closure removes the last
  console open, even through a saved `io_Device`. Keep unit -1
  (`CONU_LIBRARY`) open for independent conversion. `CDInputHandler`
  has no thunk and the normal unsupported vector returns zero.
- The console unit copy can lag native changes. Refresh discards
  program edits. Close invalidates the copy. Discard the old request
  and all its copies before reusing a unit. If a later open reuses the
  same `ConUnit` address, the stale `io_Device` and `io_Unit` pair can
  match that open and direct I/O to its window.
- On a console open or a copy, including unit -1, the bridge refuses
  `CD_ASKKEYMAP`, `CD_ASKDEFAULTKEYMAP`, `CD_SETKEYMAP` and
  `CD_SETDEFAULTKEYMAP` locally with `IOERR_BADLENGTH` for any size. The
  native pointer tables have no 68k conversion, and the native device
  would keep a default map in program memory after the program exits.
  A program cannot install a key map. `RawKeyConvert` uses the default map.
- `trackdisk.device` refuses the extended commands (`ETD_READ` and the
  others with `TDF_EXTCOM`) with `IOERR_NOCMD`. The native request has no
  `iotd_Count` or `iotd_SecLabel` for the driver to read. Use the plain
  commands.
- `input.device` refuses `IND_ADDEVENT` with `IOERR_NOCMD`. The device
  would read the program's events with native fields. `IND_WRITEEVENT`
  has one translated copy of up to 16 events for all requests. Wait for
  one such request before sending the next.
- `KBD_READEVENT` passes the program's buffer and length to the native
  `keyboard.device`. One native event is larger than the 22 bytes of a 68k
  `InputEvent`, so a buffer for one event returns `IOERR_BADLENGTH` and a
  larger one receives native events.
- `AbortIO()` returns zero whatever the native device answers. Collect the
  request with `WaitIO()`. It does not reach a command that another task
  runs through `DoIO()`, other than on `timer.device` and `audio.device`.
  A console read there waits for input or for the device to close.
- When no 68k device base can be allocated, `OpenDevice()` still succeeds
  and `io_Device` is zero. That request works only through the bridge's
  Exec calls, such as `DoIO()` and `SendIO()`: it has no base for calls
  through a device vector. Its copies are refused.
- The clipboard, trackdisk, keyboard and input refusals in this list apply
  equally to the opened request and copies matched to that open.
- `clipboard.device` refuses `CBD_CHANGEHOOK` with `IOERR_NOCMD` for both
  installation and removal. Clipboard changes cannot invoke a program hook.
- `clipboard.device` refuses `CBD_POST` with `IOERR_NOCMD`. Deferred writes
  would let a later reader send a native message to a program port that
  may no longer exist. Programs can write directly with one or more
  `CMD_WRITE` calls followed by `CMD_UPDATE`.
- `clipboard.device` refuses `CBD_CURRENTREADID` and `CBD_CURRENTWRITEID`
  locally with `IOERR_BADLENGTH` when the request lacks a usable ID field.
  The only result would replace the private transaction ID.
- `trackdisk.device` refuses `TD_ADDCHANGEINT` and `TD_REMCHANGEINT` with
  `IOERR_NOCMD`. No disk change interrupt is installed.
- `trackdisk.device` refuses `TD_REMOVE` with `IOERR_NOCMD` when `io_Data`
  is nonzero. A null `io_Data` leaves the result to the native driver.
- `keyboard.device` refuses `KBD_ADDRESETHANDLER` and `KBD_REMRESETHANDLER`
  with `IOERR_NOCMD`. The program cannot join the reset handler list.
- `keyboard.device` also refuses `KBD_RESETHANDLERDONE` with `IOERR_NOCMD`
  even with null data. The program cannot acknowledge a native reset.
- A 68k input handler (`IND_ADDHANDLER`) may call `RawKeyConvert()` of
  console.device, `Signal()`, `AllocMem()`, `FreeMem()`, `AllocVec()`,
  `FreeVec()` and `PutMsg()` within the input bridge's limits. A refused
  library or device call ends that run and passes the chain through
  unchanged (`inputThunk()` in `m68kemu_moira.cpp`).
  Its dedicated interpreter sees the program's `AttnFlags`, but an FPU
  instruction ends the handler before the engine can service it.
  A handler skipped during `DoSyncAction()` cannot filter those events or
  signal the program for them. The same can happen for other native waits
  on `SIGF_INTUITION` alone or events on the lock owner's native stack.
  If another handler removes the original event before the caller enters
  `Wait()`, detection depends on the caller getting scheduled and the
  input task waking up. The full bid can expire if no wait is observed.
- BOOPSI methods other than those handled in `do_method()` return 0, logged once;
  `NewObjectA` with a class pointer that is not a known class fails
  (`m68kemu_boopsi.c`).
- A constructor accepts one raw `GA_Previous` head per tag list. It must
  be word-aligned in program RAM (heap or stack) and contain zero or a
  mapped BOOPSI gadget address. A chain of unmapped gadgets is unsupported.
- A method sent to a class of the program that the bridge does not convert
  reaches it with just the method ID and zeroes after it. `GM_GOACTIVE` and
  `GM_HANDLEINPUT` leave the event, termination and tablet pointers zero.
  A new message built by the program does not have the original message's
  superclass mapping.
- Commodities creates `CX_CUSTOM` without its 68k action.
  `CX_TRANSLATE` swallows its events (`m68kemu_math.c`).
- Window creation drops a program's `WA_ShapeHook`. An explicit NULL still
  suppresses the default window shape. `ChangeWindowShape` with a callback
  returns NULL without changing the window. `ChangeDecoration` does nothing.
- `StartScreenNotifyTagList` drops a program's `SNA_Hook` when a message
  port or signal task takes precedence. A hook alone returns NULL.
- Native BOOPSI classes get the default prop drawing in place of
  `PGA_DisplayHook`. A screen update drops a program's
  `SA_AlphaPreCompositingHook`. NULL still clears it (`m68kemu_boopsi.c`).
- The window and screen tag bridges pass `LAYERS_BACKFILL` and
  `LAYERS_NOBACKFILL`. A real 68k backfill hook becomes the default
  backfill, and the window bridge drops `WA_SuperBitMap`. A new screen is
  cleared once whatever its backfill, since `SA_BitMap` is not passed on
  (`m68kemu_thunks.c`).
- A program's backfill hook is never called. On a `Layer_Info` from
  `NewLayerInfo` it stands for no backfill: nothing paints the areas that
  become visible, also where the hook would have.
- On the `Layer_Info` of a screen or one from `InitLayers`,
  `InstallLayerHook`, `InstallLayerInfoHook`, `CreateUpfrontHookLayer` and
  `CreateBehindHookLayer` use the default backfill for a program hook.
  `CreateUpfrontLayerTagList` and `CreateBehindLayerTagList` do the same
  for `LA_BackfillHook`. On every list they drop a program's `LA_ShapeHook`.
  `LAYERS_BACKFILL`, `LAYERS_NOBACKFILL` and a native hook that an
  installer returned pass unchanged, in both directions. There, after a
  program hook, the installers return `LAYERS_BACKFILL` as the previous
  hook, not the program's address. A new layer whose hook is the program's own is
  cleared, so a picture that was already in the bitmap at that place is
  lost. With `LAYERS_NOBACKFILL` it stays.
- On a `Layer_Info` from `NewLayerInfo`, a BitMap that the program built
  itself can be followed by another only when no layer is left, and only by
  one that is at least as wide and high as all before it, or has no plane in
  program memory. A program-built BitMap and one from `AllocBitMap` cannot
  be mixed there. A new `Layer_Info` has no such limit. A program-built
  BitMap is also refused if its depth is 0 or more than 8, if its BytesPerRow
  is 0, odd or more than 4094, if its Rows are 0 or more than 32767, if its
  address is odd, if it is interleaved or in a special format, if it is the
  one inside a Screen, or if the layer has `LAYERSUPER`. The constructor then
  returns zero. It reads the BitMap once, so later changes to its fields are
  not seen through the layer's port (`m68kemu_thunks.c`).
- If such a BitMap has a plane that is unset, not in program memory or
  `ffffffff` in front of a real one, native calls that move whole chunky
  images in or out of it leave out that plane and all behind it, so the
  picture can be wrong (`rom/hidds/gfx/gfx_planarbitmapclass.c`).
- A program cannot yet create a layer over a BitMap that it built itself on
  the `Layer_Info` of a screen or on one that it set up with `InitLayers`.
  The six layer constructors return zero and call nothing native, because
  native code would take the byte-swapped fields and the 68k plane
  addresses for its own. That includes a BitMap without planes that serves
  only to clip. It could work before, depending on what its size was with
  the bytes swapped. Where that gave an empty area, the layer drew nothing.
  A BitMap from `AllocBitMap` is native and works. A handle or a record is
  not checked for its type, as before.
- The `sc_BitMap` of a Screen copy is accepted only for a layer on the
  `Layer_Info` of that same screen. On another `Layer_Info` the layer could
  outlive the screen and its native BitMap, so the call returns zero. A
  layer on a screen's own `Layer_Info` must be deleted before the screen
  closes, as on AmigaOS. A layer that is left there cannot be used
  afterwards, and native code never frees it. The same holds for the layers
  of a `Layer_Info` from `NewLayerInfo` that the program disposes of first.
- Each live layer of the program with a pair takes two entries of the shadow
  registry, one for the copy and one for the port. If two are not free, the
  constructor returns zero. A layer left behind keeps one, and its port
  takes the other again when the program draws through it.
- `LAYERSUPER` needs two native BitMaps, and `sc_BitMap` is refused as
  either of them. On a screen that the program did not open, the call used
  to return a layer whose super BitMap never showed. It returns zero now.
  Without the flag a second BitMap that is not native becomes NULL.
- With `LAYERS_NOBACKFILL` as the hook of the new layer and without
  `LAYERSUPER`, on the `Layer_Info` of a screen or one from `InitLayers`,
  the four constructors that take a hook still pass on a BitMap that is
  refused otherwise, as the address of the program's bytes.
  Native code reads a wrong size from it and must not draw through the
  layer, so the layer has no port: its `rp` reads zero. At most the layer
  clips what the program draws through a RastPort of its own.
  Native code can fault when a later layer comes in front of a smart
  refresh layer over that BitMap, because it saves the covered pixels, and
  in `DeleteLayer`, which clears with the hook of the `Layer_Info`, unless
  the program has set that to `LAYERS_NOBACKFILL` too (`m68kemu_thunks.c`).
- A `Layer_Info` that the program allocated is used by native layers in
  place, with the native layout, which is longer than the program's
  structure. The layer constructors and `InstallLayerInfoHook` keep only
  `LAYERS_BACKFILL` or `LAYERS_NOBACKFILL` in its `BlankHook` and replace
  any other value with the default, also a native hook that an installer
  had returned. The other fields are not checked: a program that writes to
  them, or to memory of its own behind its structure, changes what native
  code reads. A `Layer_Info` from `NewLayerInfo` or of a screen is native
  and is not touched (`m68kemu_thunks.c`).
- `DoHookClipRects` does nothing for a program hook.
  `ChangeLayerShape` with a callback returns NULL without changing the
  layer. `CollectPixelsLayer` does nothing.
- `SystemTagList` drops `NP_ExitCode` and `NP_ExitData`. The command still
  runs. `ScanVars` returns 0 without visiting any variables. Locale
  `ParseDate` returns FALSE without reading characters or changing the date.
- `ReadArgs` accepts one live result per supplied `RDArgs`. A supplied
  source needs a readable byte at `CS_Length` for native `/F` parsing.
  AROS uses `RDA_Buffer` only with `RDAF_NOALLOC`. The bridge requires a
  writable buffer of positive size then, passes a native copy because
  `FreeArgs` frees it, and copies it back only on success. Result pointers
  still refer to the separate result block (`m68kemu_thunks.c`).
- `GTLV_Labels` accepts up to 32767 nodes and a native copy of at most 4 MiB
  including names. The walk follows `ln_Succ` only, as GadTools does, and the
  copy gets its own backward links. A node without a name shows as an empty
  line. Invalid forward links, unterminated names, exceeded limits and
  allocation failures log a message that names the list and the node, and
  supply `NULL`.

Further limitations visible in the code:

- Periods above 64937 play up to 1% too high on a native NTSC audio
  clock, which cannot count them. `audio.device` reads the `PAL` flag when
  it starts and the bridge at each request, so a change of the flag in
  between scales periods for the wrong clock.
- The program's `GfxBase` reports PAL whatever the native display is. Display
  modes and monitor geometry are still the native ones.
- The program's E clock has the resolution of the native one and jumps with
  it. The PC timer counts its E clock from the system time, so setting that
  time moves the program's clock and its `UNIT_WAITECLOCK` deadlines too.
- An E clock count above (2^64 - 1) * 709379 / native rate does not fit in
  the native clock. That is above 10967107112308292139 ticks at 1193180 Hz
  and above 13085732864264008015 at 1000000 Hz. A deadline that large ends
  with the native clock's range, before the program's clock has reached it.
  The native timer keeps a delay that would pass the end of its range until
  it is aborted.
- Program memory bounds cannot identify allocation boundaries. If a
  clipboard request declares 52 bytes or more in `mn_Length` and its
  allocation is smaller, the bridge reads the next four bytes as an ID
  and overwrites them on completion.
- A full `IOClipReq` with `mn_Length` unset is served as a short one: its
  `io_ClipID` is neither read nor written, the two current-ID queries
  return `IOERR_BADLENGTH` and a copy cannot continue its transaction.
  Nothing tells such a request from a 48-byte one that ends there.
- A private ID belongs to one native twin. Resetting the offset cannot
  cancel an unfinished transaction. If a program abandons a short read,
  writes with a stale read ID fail, unless the device's current write ID
  has the same number. `CMD_UPDATE` clears that private ID. It fails and
  leaves the read lock held, or ends the read when the numbers match. A
  copy with a live private ID keeps its slot until the transaction or
  the open ends, so enough abandoned ones can fill the table.
- `CloseDevice()` or program exit during a read or write transaction
  leaves the native unit locked while another open keeps the unit. The
  last close frees it. This applies to full requests too.
  This behavior predates the clipboard changes.
- `SendIO()` and `BeginIO()` of a clipboard command return only when the
  native device has run it, as the native device does its work in the
  caller. If the unit is held by another task or program, the calling
  task waits for it and the program's other tasks run on.
- Polling exposes at most one IntuiMessage per port. A nonempty program
  list, a device reply or other native message at the head blocks further
  publication. `MENUVERIFY`, `SIZEVERIFY` and `REQVERIFY` stay native.
  Collect them with `GetMsg` before polling for subsequent events.
  Polling without `WaitTOF` or `Delay` reveals no new messages.
- When the shadow table is full, `GetMsg` cannot convert an IntuiMessage.
  It returns zero and the message it took is lost.
- Publication requires a valid list and a `PA_SIGNAL` port targeting the
  calling program task. The bridge never publishes to a Process's
  `pr_MsgPort` or to a borrowed port found through native `FindPort`.
  Looking up the program's own public port preserves its ownership.
  Publication is suppressed during `Forbid`, `Disable` and interrupt
  handling. Pointer state may be sampled at the wait.
  Intuition can coalesce only messages still on its native queue. Avoid
  sharing a polled port with independent native readers unknown to the bridge.
- Drain the old port before changing a window's destination. Teardown
  finds linked copies by window, but cannot drain an earlier native
  queue. Close windows before task exit. Native class disposal and an
  implicit child close can leave stale window entries in the bridge.
- On SMP a sender on another CPU may already hold a port pointer when
  the bridge clears `UserPort`. The queue lock protects list operations
  and cannot keep that pointer alive across deletion.
- In an `IDCMP_IDCMPUPDATE` message `STRINGA_TextVal` is 0 unless the
  string gadget itself is in the message's window or the buffer is the
  program's own. The title and the error text of a datatype object are left
  out unless they lie in the program's memory, because nothing tells how
  long the class keeps them. If the program frees the object that `DTA_Data`
  names or the node of `CLICKTAB_NodeClosed` while the message is queued, the
  item can name whatever has taken that address since.
- An update message can carry a tag that neither `update_number_tag()` nor
  `update_pointer_tag()` knows, also one renamed with `ICA_MAP`. Under such a
  tag a native pointer the program has no address for arrives as 0, but one
  that fits in 32 bits cannot be told from a number and is passed on as one.
  A number that falls in the native range of the program's memory, or equals
  the native address of anything that has a copy, is changed into the
  program's address.
- `create_proc` stops reading `CreateNewProc()` tags once it has twelve
  to pass on, so an exit tag after them is missed. If `NP_ExitCode` or
  `NP_ExitData` appears twice, the last value counts. Native dos uses the
  first.
- `SetExcept()` keeps the mask in the bridge for each task and mirrors it
  in the program's `tc_SigExcept`. The bridge never calls the program's
  exception code (`tc_ExceptCode`). An armed signal stays an ordinary
  pending signal. `AllocSignal()` and `CreateMsgPort()` clear the bit of the
  signal they allocate from the mask. A signal that another native call
  allocates for itself, such as that of a window's `UserPort`, keeps its bit.
- The Window copy leaves `NextWindow`, `FirstRequest`, `DMRequest`,
  `BorderRPort`, `Parent`, `Descendant`, `Pointer`, `WindowPort`, `MessageKey`,
  `CheckMark`, `ScreenTitle`, `ExtData` and `IFont` untranslated and initially
  zero. `FirstGadget` starts at the program's first gadget and changes with
  each gadget add or removal.
  `UserData` starts at zero and belongs to the program. Size limits, requester
  count, pens, pointer dimensions and offsets, and `MoreFlags` are snapshots at
  open, while the bridge updates GZZ mouse coordinates on every converted window
  message and GZZ sizes on converted `IDCMP_NEWSIZE`, `IDCMP_CHANGEWINDOW` and
  `IDCMP_REFRESHWINDOW` messages.
  A native class that calls `ModifyIDCMP` directly, such as
  `window.class` setting `WA_IDCMP` on an open window, bypasses the mask update.
- The gadget map holds `M68KEMU_MAX_GADGETS` (256) groups, and the count
  and position conversions stop there. So do the count for a requester, the
  walk that finishes `GENERIC_KIND` gadgets and the one that cleans up after a
  removal. The other walks over a program's gadget list stop at 768 gadgets.
  One list call links at most 512 gadget objects that the program's lists
  name. An object beyond that is missing from the program's list, gets no
  `IAddress`, and is not taken out of the window when it is disposed.
  A repeated
  program address ends conversion. Only native children recorded during
  creation move with a mirror. Adding a list that is still attached to a
  window relinks it, as on a classic system, up to the first gadget object
  that is still attached. Classic `Requester.ReqGadget`
  lists require fresh, unmapped gadgets and cannot include GadTools
  mirrors, also when `AddGList` adds to a requester. It returns -1 for them,
  for a requester of another window, for an ended requester that is kept for
  queued messages, and for one whose gadget list, texts, images or
  `StringInfo` the program has replaced since it was shown.
  `RemoveGList` searches the window's list only.
- The program's `NextGadget` of the last gadget that a call removes stays as
  it is; AROS' Intuition does not clear it either. After removing two
  neighbours one by one and disposing the second, adding the first with a
  count of -1, or opening a window with it, follows its old link to a gadget
  that is gone. Clear the link, or give the count when adding.
- The `Flags` of a gadget object do not show `GFLG_SELECTED` while a gadget
  without `GACT_TOGGLESELECT` is held, or a string gadget is active. If its
  native class keeps the flag set after the release, the program reads 0.
  `SetAttrs`, `SetGadgetAttrs` and `DoGadgetMethod` copy all flags, so one
  made while the gadget is held can leave `GFLG_SELECTED` set in the
  program's structure until the next `IDCMP_GADGETUP`. What the program itself
  writes into the structure of an object, apart from `NextGadget`, does not
  reach the object.
- The `StringInfo` of a string gadget object is a copy. The calls that set
  attributes, the return of `WM_HANDLEINPUT`, a message of the object's window
  and the closing of that window update it. Text typed just before a click on a
  tab is not in it: the gadget has left the window by the time the message
  arrives. The program then reads the text from before the typing, and may for
  example save under the previous name. The same holds for text read without
  one of these calls, for a string set by another object, and for a window
  class of the program between the call of its superclass for `WM_HANDLEINPUT`
  and its own return. Only the first 768 gadgets of a window are looked at. A
  message of one window does not update a string gadget of another. A string
  gadget object in a requester is not in the window's list, so only the calls
  that set attributes update its copy. A copy taken while the user types can
  mix two states of the text. The copy never grows beyond its size at creation,
  so a longer text is cut. When all 512 object records are in use, a new string
  gadget object has no copy and its `SpecialInfo` reads 0. After Intuition has
  closed a child window, an AROS extension, with its parent, a message of the
  child that is still waiting can start the search from a window that is gone.
  `GetAttr` returns the current text. What the program writes into the copy
  does not reach the gadget. `Extension` and `AltKeyMap` are 0.
- Intuition sends `IDCMP_GADGETDOWN` before the class changes the flags. If
  the program takes the message before that, the structure of a toggle-select
  object shows the old `GFLG_SELECTED` until its `IDCMP_GADGETUP`, another
  gadget message or one of the three calls above.
- A class of the program does not run for input, which arrives on the input
  task: its native superclass handles that alone. A toggle-select object
  whose class keeps `GFLG_SELECTED` itself loses that value with
  `IDCMP_GADGETDOWN` and `IDCMP_GADGETUP`. For any other object of a program's
  class `IDCMP_GADGETUP` does not clear the flag, so a `SetAttrs` call while
  it is held leaves `GFLG_SELECTED` set until the next of the three calls.
- A gadget object that a native class puts in the window by itself, such as
  the children of a page, clicktab or layout gadget or a datatype object
  attached with `AddDTObject`, is not in the program's list. Its messages
  arrive with an `IAddress` of 0, although the object is alive.
- A gadget object that native code disposes while it is in an open window
  leaves the window's list with a link into freed memory. This happens to a
  member of a group that is disposed while attached, and to the page or the
  children that a page, clicktab or layout gadget puts in the window by
  itself. Close the window first. A program that ends without closing its
  window leaves its gadget objects in it. Those of a class of the program
  have no class behind them any more, and those of a native class still
  point to texts, buffers and targets in the program's memory.
  If the program has a string gadget object, the bridge reads that list too,
  at each `WM_HANDLEINPUT`, message and close of the window. It is the same
  defect of the list, read sooner and more often. The bridge follows at most
  768 links and writes nothing to the gadgets. `FreeGadgets` followed by
  `CloseWindow` while the gadgets are still in the window is a case of it too.
  `FreeMem` itself can overwrite the link of a gadget, before the memory is
  used again.
- `FreeGadgets` trusts the program's links. If one still names a gadget
  that is gone and that memory has been used again, gadgets behind it may
  not be freed, and a live GadTools gadget found there would be.
- `GA_Next` sets only the native link of an object. The next list call or
  open takes the program's links instead.
- `GA_Previous` cannot name a classic or GadTools gadget that has a
  successor other than an object.
- `WaitPort` returns the address of the port, not of the message, when
  the first message is a native one that has no copy yet and is no
  device reply. Take the message with `GetMsg`.
- The bridge ignores `GTLV_CallBack` and uses the native listview renderer.
  An unrecognized `GTLV_ShowSelected` gadget becomes `NULL`.
- `GTSL_DispFunc` has the same instruction budget and library call limits
  as an input handler, even during creation and updates. A busy lock,
  a stopped program, failed setup or a failed call gives the plain level.
  The bridge does not replay a missed call.
- `m68kjit` sees current memory where uninterrupted execution in Moira
  can still use the old next opcode or the word after it if fetched
  before the write. The slice transfers the PC without the prefetch
  queue and `engSetPC()` refills both words on return (ENGINE.md, section 10).
- Changes to code during a run outside the program's own stores, cache
  calls and library calls can go unseen until the next entry into
  `m68kjit`.
- `VideoControl` ignores a program's `VTAG_ALPHAHOOK_SET` and passes a
  NULL clear. The native walk stops at `VTAG_NEXTBUF_CM`.
  `SetDisplayDriverCallback` does nothing.
- `DoRenderFunc` returns 0 and `DoPixelFunc` returns -1 without drawing.
  Cybergraphics `DoCDrawMethodTagList` does nothing.
- `VideoControl` cannot project a native `VTAG_BATCH_ITEMS_GET` list or a
  `VTAG_ALPHAHOOK_GET` callback. For these non-NULL results and failed shadow
  or handle allocations, the program keeps the GET tag with zero data.
  The native status is unchanged. Only in-place replies in the converted
  array are copied back. `VTAG_NEXTBUF_CM` does not convert another list,
  and `VC_*_Query` and `VTAG_IMMEDIATE` write through pointers outside the items.
- The I/O polling bound does not limit a native `audio.device` call.
  A stalled worker can block its caller indefinitely.
- `LockBitMapTagList` with `LBMI_BASEADDRESS` returns NULL for a bitmap whose
  pixels are not in the program's memory, which is every native chunky
  bitmap: there is no shadow of the pixels. `UnLockBitMapTagList` passes
  `UBMI_UPDATERECTS` through the generic tag conversion, which does not
  convert the rectangle list.
- Clear all windows before editing or laying out a GadTools strip. If the
  root or any reached node is attached, the call uses the existing native
  links. A failed walk leaves the links unchanged. Share strips only between
  screens with compatible menu metrics because native Set recomputes bounds.
- Edits to GadTools flags while the strip is cleared are not picked up.
- Mixing hand-built and GadTools nodes is unsupported. Manual strips copy their own chains.
- GadTools links stop at unmapped, wrong-type or repeated nodes. Only one
  sub-item level is supported. Linking a child does not add the submenu
  arrow or adjust its parent's command key as creation together would.
  Call `LayoutMenusA` on the combined strip or separate titles and rows can
  overlap. Set and Reset do not import coordinates into GadTools twins.
- `IM_ITEM` and `IM_SUB` images are untranslated. Results containing them
  keep their original links and do not support standalone item lists.
- If native GadTools trims entries, later `UserData` slots can be out of
  step with the program's `NewMenu` array.
- The 68040 MMU bank provides register readback with translation disabled.
  There is no address translation, table walking or address translation cache.
- The correction after a word division does not cover long division. On a
  long overflow the pinned interpreter leaves C as it was. For `DIVS.L` of
  the most negative dividend by -1 it reports no overflow with a 32-bit
  dividend, and with a 64-bit dividend the host can trap.
- Saved 68k references to an ended first task and its embedded port occupy
  registry entries and translate to native addresses while the entries remain.
  The addresses can refer to freed storage or a different object. Registering
  a `CreateMsgPort()`-owned port at that native address drops the old mapping
  and `AddPort()` name without freeing the Process block. A window's
  `UserPort` resync after `ModifyIDCMP()` can also remove the old mapping.
- A commodities broker stays registered when its program ends. The handle of
  a deleted object stays in the table. Deleting a parent before its children
  can leave them linked to freed storage, and deleting a port that a live
  object still names leaves the object with a stale destination
  (`m68kemu_math.c`).
- `CloseDevice()`, task exit and context teardown poll eligible in-flight
  requests for a bounded time. A device request retained on a departed
  Process port cannot be closed by a surviving task; requests a child
  leaves outstanding hold that child's storage until those slots are
  collected, released or resubmitted after completion, or until teardown,
  and outstanding I/O at teardown can keep the program arena allocated.
  See [Device I/O Path](#device-io-path).
- `RawDoFmt` writes the formatted text (at most 1024 bytes) into the `PutChData`
  buffer and does not call the `PutChProc`.
- `NewCreateTaskA` and `NewAddTask` return NULL. Neither the entry and
  final PCs nor `TASKTAG_PRELAUNCHHOOK` run. `NewStackSwap` returns 0
  without switching stacks or calling the function.
- `AVL_RemNodeByKey`, `AVL_FindPrevNodeByKey` and `AVL_FindNextNodeByKey`
  return NULL without calling the comparator or changing the tree.
- `AVL_AddNode`, `AVL_RemNodeByAddress`, `AVL_FindNode` return 0;
  `CloseLibrary` does nothing; `OpenResource` finds only bases that already
  have thunks.
- Missed vertical blanks share one VERTB request. A program counting
  deliveries can lose time if several periods pass between polls.
- On a program allocation that repeats inside the device, a new loop pointer
  is taken over while DMA is on only with the next `LEN` write. One written without `LEN`
  or after it is not used, and the new `LEN` then plays with the old pointer.
  Hardware takes both for the next pass. If a pass ends just between the
  device requests that queue a new loop and end the old one, the old loop
  plays once more. If the loop that waits starts to play just as another one
  replaces it, its pass is cut and the newest loop starts at once. Channels in
  passes and vector groups read both registers for each pass instead.
- A `SetIntVector()` handler that returns without clearing its request
  leaves the bit latched. Hardware can interrupt again immediately. The
  bridge retries at the next clock poll or wait service pass with no level
  in service, allowing other tasks to run. An audio request left set also
  holds back the next buffer of that channel on the private allocation
  while the source is enabled.
- The requests that a level serves are chosen when it is entered. If one of
  its handlers masks another of them in `INTENA` without clearing its request,
  the handler of that source still runs once. Hardware does not enter it.
- After DMA stops, Paula models interrupt timing only. The channel stays
  silent and does not replay the data register. Timing starts with a full
  word at the `DMACON` write. A period change applies to the next word.
  A running program sees a word end at its next clock poll or `INTREQR`
  read. With a short period the following word can end before the handler
  has cleared the request. The channel then goes idle after one request,
  and a program that waits for a second one can wait forever.
- A buffer of private playback can end and the program stop its DMA before
  the next clock poll. That end then sets no request of its own. The next
  word end sets one, unless DMA starts again first.
- Two opens can wait for the same channel. If a native program takes it between
  their two grants, the one with the lower precedence can come last. The bridge
  then attaches the sound to the wrong open, and the channel is silent until
  the program allocates it again. The reservations are not affected.
- The bridge cannot tell a key that lost its channel from a new allocation with
  the same number. The device numbers its keys with 16 bits. If a native
  program gets a number that is still on record in an open, closing that open
  frees the channel of the native program.
- A stopped wait copies no result to the program's request. If the device
  reported an error to it, a surviving task that looks at the request, mainly
  a copy of one, can still see the result from before the command.
- The saved keys cover allocations made through the bridge. If a native program
  takes a channel before the reply is collected, the older allocation is still
  attached, and the loss is noticed only when a write is refused.
- A partial program allocation leaves the other channels silent. The
  private open cannot fill gaps while any program allocation is attached.
- A locked audio channel started with the sources of its key masked repeats
  inside the device. Its bit in `INTREQ` is set at the start and at the end of
  each pass. The ends are timed, not reported by the device, so they can
  differ from what is heard by the delay of the native output, and drift from
  it over a long repeat, as the device rounds the sample rate. If a timed
  end comes before the real one, a buffer that the program sets then replaces
  the one that still waits, which is not heard. A pointer written without a
  length, or after it, waits for the next length. Until the first `LEN` write
  the buffer plays once, while the timed requests go on. Words and
  passes are timed with the PAL colour clock on every system.
- Among channels in passes, one with a masked source does not wait for the
  handler of another. If its pass ends while that handler sets its registers,
  it can take the new pointer with the old length for one pass.
- Enabling a source after a new length was written leaves the channel on
  its repeat until the next DMA start. The timed requests then interrupt, with
  the same limits. Such a channel does not follow a channel of the same key
  that starts later with its source enabled. An `INTENA` write does not move
  a channel whose DMA start is still in progress in another task either.
- If the first pass of a locked channel started with masked sources ends
  before one of them is enabled, with no new length written, a timed request
  that is still set interrupts, and the pass that starts then sets its own.
  The handler runs once more than on hardware.
- Theft of a lock withdraws the requests of the channel, also one of a start
  that the program has not read yet. A channel whose first native write is
  refused at once sets none. A DMA start after the theft sets none either. If
  private playback can take over all four channels, the first request comes at
  the end of a pass. Hardware sets the bit whoever owns the channel, so a
  program that polls `INTREQR` for the start waits forever in the other cases,
  and may never collect the lock reply that reports the theft. The theft of a
  channel whose DMA is off is noticed only when DMA starts again or the
  program frees it. Until then a request of its last word stays set.
- An unlocked channel on a program allocation sets no bit in `INTREQ` while
  it plays from its registers outside a vector group. A program that polls
  `INTREQR` for it waits forever.
- Unlocked audio groups are selected only at `DMACON` start, among channels
  whose `LEN` has been written. Setting it for the first time, installing a
  vector or enabling it later leaves ordinary playback unchanged. A partial
  restart cannot join channels already playing. The slowest native write
  sets the earliest reload time for the group.
- Replacing a lost private Paula allocation stops the other voices sharing
  it. Selected voices restart from their registers only if all four channels
  can be allocated together. If that allocation is refused, the channel
  stays silent with its bit set in `DMACONR`, as after a refused first start.
- When two tasks wait at the same time in `WaitIO()` or `DoIO()` for the same
  request, opened or copied, `timer.device` refuses the second waiter. On
  `audio.device` both can collect the reply. The second then removes a node
  that is no longer on the port's list, which can damage memory. On other
  devices one removes the reply and both return the result. Until both have
  returned, the program must not close the request or use it again. If it
  sends it again too early, the outcome for the late waiter depends on the
  new command:
  - If it is in flight and the late waiter has not yet seen the first
    completion, the late waiter waits for it. This is typical of a waiter
    that polls because the reply port belongs to another task.
  - If it is in flight and the late waiter has seen the first completion but
    did not yet have the program lock, the late waiter returns `IOERR_NOCMD`
    and leaves the request alone. Only a late `WaitIO()` waits instead, if
    another task waits for the new command.
  - If it has completed, the late waiter collects its reply. A task in
    `WaitPort()` does not find that reply.
  - If it is a `DoIO()` still inside `BeginIO()`, the late waiter can return
    early, as described in the next entry.
  - If `GetMsg()` has taken its reply, the late waiter can remove the node a
    second time, which can damage memory. `GetMsg()` marks a reply only
    while a waiter is recorded, and the first waiter cleared that record.
  - A late waiter that is being removed with `RemTask()` can abort it.
- `WaitIO()` can return early if another task is still inside `DoIO()` for
  the same request on a device other than `timer.device` and `audio.device`.
  Until the device's `BeginIO()` returns, the quick flag that `DoIO()` set
  makes the request look complete. The early return also clears the waiting
  mark of that `DoIO()`. Until the `DoIO()` has returned, the program must
  not use the request again or close it: the bridge no longer refuses that,
  so a request that the device has queued can be linked twice or freed, which
  can damage memory. A console read is not affected. Two results of the same
  window:
  - `WaitIO()` can return `IOERR_NOCMD` although nothing was sent again. This
    happens if the device clears the quick flag between the two tests that
    `WaitIO()` makes, or if a third task's early return has cleared the
    waiting mark. Only the result is wrong, the request is left alone.
  - A task that is stopped by `RemTask()` in this `WaitIO()` marks the request
    free. If the device has already set the message type and then queues the
    request, it looks complete while it is in flight. `DoIO()` can then
    return early, and sending the request again can damage memory.
- A task waiting in `WaitIO()` or `DoIO()` on a device other than
  timer.device, or in a DOS call that blocks, is not served chipset
  interrupts until the call returns, except during a private `WaitForChar()`
  or `Read()` with timer service before a drain. Handlers that require the
  Process port or retain a reply port after replying are unsupported.
  A handler that never replies stops every task of the program, as during
  the native call.
- `WaitForChar()`, `Read()`, `Write()`, `ReadArgs()` and the buffered calls
  (`FGetC()`, `FGets()`, `FRead()`, `FPutC()` and the like) hold the program
  lock until DOS returns. Until then no input handler and no other task of
  the program runs, also when the call waits for a console. If the tasks of
  one program read and write the same `PIPE:`, a reader that comes first or a
  writer that sends more than the pipe holds therefore stops the program for
  good. Interrupt handlers run only during a private wait. A `Read()` has
  none while no chipset interrupt can be delivered at the caller's interrupt
  level and no device reply interrupt of the caller is still to run.
- `Cause()` runs the software interrupt before it returns, also under
  `Disable()`: it is not queued behind a pending interrupt of a higher
  level, as exec does.
- Device reply interrupts cover the final reply of a request on a
  `PA_SOFTINT` port that the program built itself. Use one submitting task
  per such port. Borrowed native ports, the separate audio start message and
  ordinary `PutMsg()` or `ReplyMsg()` traffic do not get them. A native call
  that blocks outside `wait_until()` delays them until it returns, and so do
  `WaitIO()` and `DoIO()` on the timer device.
- A device reply interrupt runs in the task that waits. A long handler makes
  its `Delay()`, `WaitTOF()`, `Wait()`, `WaitForChar()` or `Read()` return
  late, and one that never returns holds it for good.
- `Wait()` does not lift a `Disable()` as Exec does. A program that waits
  under `Disable()` for a signal only its device reply interrupt sends
  never wakes.
- The action of a reply port counts when the request is submitted. If the
  program changes it while the request is in flight, that reply runs no
  interrupt. After a change from `PA_SOFTINT` to `PA_SIGNAL` it also signals
  the private bit instead of the program's own.
- Task exit disarms the twin of a `PA_SOFTINT` port for later messages. A
  native sender can already have read the task pointer and signal the task
  after it has exited.
- `workbench.library` App* registrations succeed with a token, but no
  AppMessage is ever delivered.
- `Layer.Lock` in the layer copy of a window or a title bar is private to
  the program. A program that holds it does not exclude Intuition, nor a
  task that locked the layer through `LockLayer()`, and they do not
  exclude it. Intuition can move the window between two drawing calls.
  Closing the window does not wake a task that waits for the lock. If a
  window closes where the bridge does not see it, and a new window that the
  bridge has not copied gets both native addresses, of the window and of its
  layer, the old copy answers for it with the lock as the program left it.
- `Screen.LayerInfo.Lock` in the copy that `OpenScreen()` gave the program
  is private to the program too. `ObtainSemaphore()` on it does not exclude
  Intuition or a task that uses `LockLayerInfo()`. The other fields of that
  Layer_Info read zero, `top_layer` among them.
- `Layer.front` after `WindowToBack()` or `WindowToFront()` is an answer to
  that call and not the order of the layers. It is there until the task's
  next library call, and a wait ends only if the answer differs from what
  the program compares it with. `Layer.back` is always zero. What follows
  from that:
  - `WindowToFront(w); while (w->WLayer->front) ;` does not end while the
    title is shown. The program sees the title bar there also if another
    window is in front.
  - With the title unchanged two depth calls give the same answer. A wait
    after the second one for a change since the first does not end.
  - After `ShowTitle(FALSE)` `front` reads zero, and the answer to the next
    depth call is zero too. A program that reads `front` between the two
    calls and then waits for it to change does not go on. One that read it
    before `ShowTitle()`, while it named the title bar, does.
  - A wait that makes a library call before each compare, such as
    `do Delay(1); while (w->WLayer->front == old);`, sees zero each time and
    does not end if `old` is zero.
  - A program must keep the pointer that it read. Two reads of `front` with
    a library call between them do not agree. A lock taken through the first,
    as with `LockLayer(0, w->WLayer->front)`, and released through the second
    is not released: the second read gives zero.
  - If the title bar has no pair, because the program's heap or the record
    table is full, the answer is zero.
  - A `ShowTitle()` of another program on the screen is not seen.
  - `MoveWindowInFrontOf()` and the depth calls of `layers.library` give no
    answer. Neither does a call on a window that is no backdrop window, on a
    window of a class, on a requester, or on a screen that the program did
    not open. `front` stays zero, and a wait for a change does not end.
- `FindSemaphore` on a system semaphore returns a handle whose fields the
  program cannot read.
- A 68k seglist that `CreateNewProc` copied for a child started with
  `NP_FreeSeglist` FALSE, or by `CreateProc`, stays in the program's memory
  until the arena is freed; the native seglist is not unloaded on that path.
- `AddTask()` requires a stack in program RAM (`tc_SPLower`, `tc_SPUpper`
  and `tc_SPReg`). A task without one is refused and logged. On normal
  teardown, only the `tc_MemEntry` blocks that match a heap record exactly
  are freed (Processes of the Program); the others stay allocated until the
  context ends.
- Remote `RemTask()` returns without faulting the program if a native call
  exceeds the removal bound or polling `WaitIO()` still sees an incomplete
  request at the reply bound after any native abort returns. The Task
  address can be reused immediately. The stopped runner executes no more
  68k code and keeps its native resources until it unwinds. Late teardown
  skips `tc_MemEntry` entirely. A call returning at the last sample can
  still lead to detachment. Pre-start and teardown waits have no
  deadline. A refusal is logged and leaves the target's state unchanged.
- Ending an AddTask runner can leave semaphores held, nodes queued for the
  blitter, a native audio allocation with no Paula attachment, or an audio
  request still attached to Paula when close defers.
- The root stack must fit above the ROM area while leaving the terminal heap
  chunk. User, interrupt, callback and child stack policies are separate.
- A program screen opens in the mode of an explicit `SA_DisplayID`, or in a
  mode of the default public screen's display that has exactly the requested
  size, when the display database has one that is available and supports the
  public screen's depth; otherwise in the public screen's mode and size. If
  Intuition refuses the mode chosen that way the open fails: the bridge does
  not try again in the public screen's mode. Whenever there is a default
  public screen the native depth is that screen's, not the one the program
  asks for. Plain `OpenScreen()`
  reads neither `ns_ViewModes` nor the tags of an `ExtNewScreen`. The
  screen's `sc_BitMap` has at most 8 planes.
- `m68k_to_native_struct()` sizes the native copy as 3 × the m68k size rather
  than the real native size.
- The hand-assigned shadow type tags 30–42 overlap the generated numbering
  (see [Registry](#registry)).
- The shadow registry holds 1024 entries; a program that never replies its
  messages fills it, and further native objects are refused with a log message.
- The shadow layouts tell a pointer by a native member of 8 bytes; 32-bit
  targets need a generator that recognises 4-byte pointers.
- No FPU without an engine that has the FPU profile: the CPU is an LC040,
  and a program without its own FPU emulator faults on F-line instructions.
  With the profile, a form the engine does not implement (a packed
  decimal operand, the reserved FPCR precision where an instruction
  uses it, an undefined `FMOVECR` selector) still is a Line-F
  exception, vector 11.
  The trigonometric, inverse and hyperbolic instructions follow the
  rounding policy of the exponential and logarithm instructions. See
  `ENGINE.md`, section 2, for their bounds and the differences from
  the emulated 68040 with the FPSP active.
  Overflow in `FSCALE`, `FMOD` and `FREM` also sets INEX2. The reference
  68040 emulation with the FPSP active did not set INEX2 in those cases.
  For `FSCALE` below the extended exponent range or with a denormal
  destination, the reference can omit INEX2 on underflow and truncate
  where the engine rounds. With single or double precision, the
  reference can leave a denormal destination scaled by zero unchanged,
  while the engine rounds it to the FPCR precision.
  Enabled exceptions for these five instructions follow the engine's
  register-destination rules. No enabled exception reached the program's
  handler in the reference run, so delivery remains unconfirmed.
  With UNFL enabled and a tiny `FREM` result, the engine writes the
  default result with 1.2 delivery. The reference left a different,
  normalized value in the destination.
  Packed decimal operands and the reserved FPCR precision also decline
  for `FETOX`, `FETOXM1`, `FTENTOX`, `FLOGN`, `FLOG10` and `FLOGNP1`.
  See `ENGINE.md`, section 2, for rounding limits and differences from
  the emulated 68040 reference with the FPSP active.
  The host delivers enabled arithmetic FP exceptions (vectors 49 to 54)
  reported with `M68KENG_CAP_FPU_EXC` negotiated. With the FPU profile alone
  they stay Line-F exceptions. With delivery, an arithmetic exception that
  reaches the fault stub can enter the task's `tc_TrapCode`.
  Still open there: there are no non-maskable traps, an out-of-range `FMOVE.L`
  stores the saturated value and, with OPERR enabled, takes OPERR at
  once, where behind the FPSP the reference program saw no exception
  and 0 stored, FRESTORE never brings an exception back, an FSAVE in the
  handler writes the engine's E1 or E3 frame, overflow also sets INEX2, a
  trace pending at the trapping instruction is lost, and an odd PC in a
  format 3 frame stops the program (`ENGINE.md`, sections 2 and 10).
