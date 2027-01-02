# m68kemu.library — Motorola 680x0 Emulation for AROS

**Author:** Fabian Schmieder ([metaneutrons](https://github.com/metaneutrons))

A transparent emulation layer that allows classic AmigaOS m68k binaries to run
on any AROS port (x86_64, aarch64, etc.) by emulating the m68k CPU and routing
AmigaOS API calls to native AROS implementations.

## How It Works

### Overview

When AROS encounters an m68k hunk executable, `dos.library` detects the hunk
magic (`0x000003F3`) and routes execution through `m68kemu.library` instead of
attempting native execution. The emulator loads the binary into a contained
memory space, emulates the m68k CPU instruction by instruction, and intercepts
all AmigaOS library calls to forward them to the native AROS implementations.

```plain
┌───────────────────────────────────────────────────┐
│  m68k binary (e.g. LZX, SysInfo, DPaint)          │
│  runs inside Moira CPU emulator                   │
│                                                   │
│  JSR -offset(A6) ──► A-line trap ──► thunk        │
│                                        │          │
│  ┌────────────────────────────────┐    │          │
│  │  32 MB containment memory      │    │          │
│  │  (big-endian, m68k layout)     │    │          │
│  └────────────────────────────────┘    │          │
└────────────────────────────────────────┼──────────┘
                                         │
                  ┌──────────────────────▼────────────┐
                  │  Native AROS (x86_64/aarch64)     │
                  │                                   │
                  │  exec.library    dos.library      │
                  │  intuition.library  graphics.lib  │
                  │  ... 17 libraries, ~910 thunks    │
                  └───────────────────────────────────┘
```

### CPU Emulation

The m68k CPU is emulated by [Moira](https://github.com/dirkwhoffmann/Moira),
a cycle-accurate Motorola 680x0 emulator written by Dirk W. Hoffmann. Moira is
integrated as a git submodule and provides instruction-level emulation of the
M68040 instruction set. The emulator runs as an M68LC040 (no FPU: F-line
instructions trap, and a program's own FPU emulator gets them; with
`M68KEMU_CPU` set to `jit` or `auto` and an engine with the FPU profile, the
engine executes the MC68040 FPU instructions, and with 1.2 exception delivery
selected the host delivers the engine's enabled arithmetic FPU exception
reports to the program's vector handler or the running task's `tc_TrapCode`
fallback as described in `ENGINE.md`) with a proper
`Supervisor()` implementation that executes user functions in supervisor
mode, enabling CPU detection code used by programs like SysInfo.
With the active FPU profile, the 68k ExecBase reports a 68040 with
`AFF_68881`, `AFF_68882` and `AFF_FPU40`. Unsupported forms still take
Line-F. The dedicated input handler CPU shares these flags but cannot
execute FPU instructions.

`AddTask()` leaves `tc_TrapData` and any nonzero `tc_TrapCode` untouched.
It fills a zero `tc_TrapCode` from the current 68k ExecBase `TaskTrapCode`,
copies the current `TaskTrapAlloc`, and clears the task's `tc_TrapAble`.
A supplied handler address is checked at exception dispatch.

**Not emulated**: Interrupts, DMA.

An optional engine, a separate library that implements the interface of
`m68kemu_engine.h`, can run the 68k code between library calls under the
interpreter: `M68KEMU_CPU` set to `jit` or `auto` selects it. The library
looked for is `m68kjit.library`, a translator for aarch64, x86_64 and riscv64
targets; where
it is absent `jit` refuses the run and `auto` uses the interpreter. Without
the variable the interpreter runs everything, as before. See `INTERNALS.md`,
The Optional Engine.

Only standalone aarch64, riscv64 and x86_64 builds install `ENVARC:M68KEMU_CPU`
containing `auto` alongside `m68kjit.library`. Setting `M68KEMU_CPU` to
`interpreter` selects the interpreter.

### Containment Memory Model

All m68k code and data lives inside a 32 MB memory block ("containment memory").
This block uses big-endian byte order, matching the m68k architecture. A
first-fit heap allocator with coalescing handles `AllocMem`/`FreeMem` requests
from emulated code. The m68k stack, hunk segments, and all dynamically allocated
memory reside within this block.

```plain
Address Map (32 MB, default stack):
0x000000 - 0x0003FF  Exception vectors (1 KB)
0x000400 - 0x0103FF  Library base region (64 KB) — fake jump tables
0x010400 - 0x01FEFFFF  Heap (grows upward, first-fit with coalescing)
0x01FF0000 - 0x01FFFFFF  Stack (64 KB minimum, grows downward)
```

`RunHunk` and `RunFile` reserve their requested root stack before loading
code, with a minimum of 64 KB and longword alignment. A larger stack reduces
the heap below it. Requests that would reach the ROM area or leave less than
one free heap chunk above it fail. A zero stack size retains direct execution
with the default stack; nonzero sizes retain the native-process launch path.

### Custom Chip Register Emulation

Programs that touch Amiga custom chip registers (`$DFF000-$DFFFFF`) and the two
CIAs (canonical `$BFEx01` CIA-A odd bytes and `$BFDx00` CIA-B even bytes; bits
1-7 ignored, wrong-lane bytes and word accesses fall through to guest memory)
are served by `m68kemu_chipset.c`. `M68KEMU_CHIPSET` names the set of chips a
program gets: unset, empty or `internal` is this one, and any other value is
the name of chips asked of an optional `chipset.library`, for a program that
takes the whole machine ([CHIPSET.md](CHIPSET.md)); a program that cannot
have the chips it asked for is not run
([INTERNALS.md](INTERNALS.md#custom-chip-and-cia-emulation)). This set covers:

- **Beam position**: **VPOSR/VHPOSR** (`$DFF004`/`$DFF006`) and
  **VPOSW/VHPOSW** (`$DFF02A`/`$DFF02C`), PAL 313 lines x 227 color clocks with
  LOF bit and PAL Agnus ID 0. Each custom register read advances the beam by 2
  color clocks (there is no per-instruction cycle counting).
- **DMA, interrupt and ADK control**: **DMACONR/DMACON** (`$DFF002`/`$DFF096`),
  **INTENAR/INTENA** (`$DFF01C`/`$DFF09A`), **INTREQR/INTREQ**
  (`$DFF01E`/`$DFF09C`), and **ADKCONR/ADKCON** (`$DFF010`/`$DFF09E`); writes to
  `DMACON`, `INTENA`, `INTREQ`, and `ADKCON` use bit 15 set/clear semantics,
  while the paired read registers return stored bits or status. At startup
  `DMACONR` reads `$03F0` (no audio), `ADKCONR` reads `$1100` and `INTENAR`
  reads `$602C` (INTEN, EXTER, VERTB, PORTS and SOFTINT). VERTB and SOFTINT
  are readback only until the program adds a server or writes the corresponding
  `INTENA` bit. Clearing VERTB masks delivery while frames still set `INTREQ`.
  A `SetIntVector()` handler reads its pending bit in `INTREQR` and clears
  it by writing `INTREQ`. Exec acknowledges server chains at the end.
- **Vertical blank** follows a 50 Hz schedule from the native E clock.
  Late polls preserve the next boundary, including fractional E ticks.
  A parked program uses the same schedule when waiting for VERTB.
- **Blitter**: **BLTDDAT** (`$DFF000`, read-only), **BLTCON0/BLTCON1/BLTCON0L**,
  **BLTAFWM/BLTALWM**, **BLTxPTH/L**, **BLTxMOD**, **BLTxDAT**, **BLTSIZE**,
  and ECS **BLTSIZV/BLTSIZH** (`$DFF040-$DFF074`). Supports area mode (ascending
  and descending, shifts, masks, minterms, fill, `BZERO`) and line mode; runs
  synchronously when `DMAEN | BLTEN` are set and raises `INTF_BLIT` on
  completion.
- **Paula audio**: **AUD0..3 LCH/LCL/LEN/PER/VOL** (`$DFF0A0-$DFF0D8`),
  forwarded to native `audio.device` (either the program's allocated channels or
  a private allocation for register-only players). Each channel keeps its own
  allocation key, so independent opens can play together. Freeing or losing
  one channel leaves the others playing. If two opens wait for one channel and a
  native program takes it between their grants, the bridge can take the wrong
  open for the last, and the channel stays silent. On the private allocation,
  single-buffer completion latches `INTF_AUD0..3` in `INTREQ`. `AUDxDAT` (PIO
  audio) is ignored. A failed private write clears the channel bit in `DMACONR`
  without changing `INTREQR`. To restart, the program sets that bit again
  in `DMACON`. Clearing a playing channel or the DMA master stops sound.
  Each subsequent word end requests the channel interrupt until a word
  ends with the request still pending or DMA resumes.
  With a pending `ADCMD_LOCK` and an audio interrupt enabled at DMA start,
  or later but before a new length is written,
  each accepted pass takes the current pointer and length before requesting
  a level 4 interrupt. If the write finishes during service of that channel,
  the next pass waits for the handler to return and uses the updated
  registers. With the interrupts masked, a new length makes the buffer
  repeat without a gap. `INTREQR` then shows the request of the start and of
  each later pass, timed from the length and period. The program collects
  the lock reply and frees the channel.
  Without a lock, an enabled audio `SetIntVector()` handler can serve the
  channels of one allocation started by the same `DMACON` write. They latch
  their pointers and lengths before requesting interrupts and reload
  together after the last write completes and interrupt service permits.
  A handler can poll `INTREQR` as independent allocations finish their passes.
  On the native mixer, the interrupt marks logical
  sample consumption. The nominal delay over direct AHI playback is 65 ms,
  and a late handover can cause a gap.
  The mixer requires `ahi.device` V6 or later for 32-bit stereo output.
  With stereo panning, headroom for two channels per side and center pan
  together lower each channel by about 12 dB compared with separate AHI voices.
- **POTGOR** (`$DFF016`) reads `$5500` (no buttons pressed).
- **CIA-A and CIA-B**: Port registers (`PRA/PRB/DDRA/DDRB`), 16-bit timers A and
  B scaled from native `timer.device` E-clock ticks to the 709379 Hz PAL E-clock,
  24-bit TOD counters scaled directly from native E-clock ticks (50 Hz CIA-A,
  15625 Hz CIA-B, with latch/stop-resume), `ICR` mask and pending status that
  latch `PORTS` (level 2) and `EXTER` (level 6) requests in Paula `INTREQ`
  (delivered according to `INTENA`, CPU mask, and installed handlers), and
  `CRA/CRB` control registers. `SDR` and TOD alarm interrupts are not emulated.
- **Byte accesses**: Custom byte reads return the high or low byte of the word
  register; custom byte writes to `DMACON`, `INTENA`, `INTREQ`, `ADKCON`,
  blitter, and Paula channel registers mirror the byte into both lanes (OCS/ECS
  bus behavior). See `INTERNALS.md` for the full register tables.

### A-Line Trap Mechanism

AmigaOS programs call library functions via `JSR -offset(A6)`, where A6 holds
the library base address. In the emulator, each library's jump table contains
`A-line` opcodes (`0xA000`). When the m68k CPU executes one of these, Moira
raises a Line-A exception. The exception handler:

1. Determines which library and function (LVO) was called based on the PC
2. Checks `dos.library` calls during a private wait and returns on refusal
3. Looks up the thunk: manual thunks first, then auto-generated (manual override)
4. Pops the JSR return address from the m68k stack
5. Executes the corresponding native thunk function
6. Returns control to the m68k code via an RTE instruction

After the call the program finds the result in D0 and the condition codes
of `TST.L D0`, as it would after a 68k library function that ends by loading
its result. A thunk that computes its own codes (the math libraries) supplies
them instead. X is preserved. Calls answered by 68k code keep that code's
flags.

Unimplemented LVOs that reach lookup return 0 with a debug log message.

A direct `WaitForChar()` on an interactive stream can run the program's
interrupt handlers while waiting. The bridge sends one packet using a
private reply port per task. The caller must be a Process with a normal
DOS port, outside nested calls and interrupt service.
Only interrupt handlers gain from this. The other tasks of the program stand
still until the call returns, as with the native call.
Streams that do not report interactive keep the native call.
A `Read()` from a file, a console or a pipe uses the same private port while
the program has a chipset interrupt handler that can be delivered at the
caller's current interrupt level, or while the interrupt for a device reply
to the caller is still to run.
AROS `PIPE:` reports interactive, so eligible pipe waits use the private
port. The pipe handler does not implement `ACTION_WAIT_CHAR`. On either
path the program gets zero and `IoErr()` returns `ERROR_ACTION_NOT_KNOWN`.

A `Read()` buffer must lie in one allocated block of the program's memory or
in its root stack. If an interrupt handler frees that block during the read,
the free takes effect when the read ends. This covers the block as
a whole: parts that the program manages in it with its own `Allocate()` and
`Deallocate()` are not tracked. Other buffers keep the native call.

If the bridge cannot allocate the private port it calls native DOS.
After submission, a fault, removal, missing timer or unexpected message
leaves the task collecting the reply without running handlers.
A handler that never replies stops the program and can prevent exit.

During a private wait, a server can call local DOS functions such as
`IoErr()` and `DateStamp()`. The dispatcher refuses restricted `dos.library`
vectors on that task with `ERROR_OBJECT_IN_USE`. A void call has no return
value to tell the program it was refused. The outer reply sets its own
error last. Program packets retain their existing checks.

The guard only checks `dos.library`. Calls such as `OpenLibrary()` and
`OpenDiskFont()` can still do DOS I/O in native code and delay the server.
A file packet sent with `PutMsg()` or `SendPkt()` to a projected file port
is answered with `ERROR_OBJECT_IN_USE` without any I/O.

An A-line word the dispatcher does not claim takes vector 10 in the
program's vector table, with the stacked PC pointing at the word. If the
slot is zero or still points at the startup RTE, the fault stub reports
exception 10 and stops the program. Installing a handler leaves library
calls working through the same dispatcher.

### Thunk System

Thunks bridge the gap between the m68k calling convention (registers D0-D7/A0-A6)
and native AROS C functions. There are two kinds:

- **Auto-generated thunks** (764 across 17 libraries): Created by
  `m68kemu_thunkgen.py` from Amiga FD files and NDK clib prototype headers.
  The generator parses C prototypes for full type information, automatically
  emitting correct pointer translation code: `m68k_to_host_or_shadow` for
  struct pointers (231 uses), `m68k_to_host` for string pointers (132 uses),
  `m68k_to_native_taglist` for TagItem arrays (66 uses), `resolve_rp` for
  RastPort resolution (61 uses), and `shadow_create_by_name` for return values
  that need shadow wrapping (28 uses).

- **Manual thunks** (~160) for functions needing special handling:
  - **exec**: `OpenLibrary` (fake base creation + m68k library fallback),
    `AllocMem`/`FreeMem`/`AllocVec`/`FreeVec` (containment heap),
    `CreatePool`/`AllocPooled`/`FreePooled` (fake pool handle),
    `FindTask` (Process shadow with pr_CLI), `RawDoFmt` (custom %s/%d),
    `AddTask`/`RemTask` (start a task or stop it and wait for teardown or detachment),
    `WaitPort`/`GetMsg`/`ReplyMsg` (IDCMP shadow management),
    `Supervisor` (68020 exception frame trampoline),
    `Forbid`/`Permit`/semaphores (no-ops — single-threaded)
  - **dos**: `Open`/`Close`/`Read`/`Write`/`Seek` (BPTR pass-through),
    `WaitForChar` (private wait on interactive streams), `Read` (private wait
    on files while an interrupt handler can be delivered at the caller's level),
    `ReadArgs`/`FreeArgs` (host-side array translation),
    `Lock`/`UnLock`/`CurrentDir`, `AllocDosObject`/`FreeDosObject`,
    `Execute`/`SystemTagList`/`RunCommand`, `VPrintf`/`VFPrintf`,
    `GetProgramName` (from context), `MatchFirst`/`MatchNext`/`MatchEnd`
  - **intuition**: `OpenScreen`/`CloseScreen` (NewScreen translation + shadow),
    `OpenWindow`/`OpenWindowTagList`/`CloseWindow` (NewWindow translation +
    RPort/UserPort/WScreen sub-shadows), `AutoRequest` (IntuiText chain
    translation)
  - **graphics**: `OpenFont` (TextAttr translation), `LoadRGB4` (big-endian
    byte-swap, and a ViewPort in the program's memory), `Move`/`Draw`/`Text`/`RectFill`/`SetAPen`/`SetBPen`/`SetDrMd`/
    `SetABPenDrMd`/`ScrollRaster`/`TextLength`/`SetFont` (RastPort shadow
    resolution via `resolve_rp`)

### Device I/O

Device I/O is supported through the exec thunks. The full chain works:

1. `CreateMsgPort` → native MsgPort, returns shadow address
2. `CreateIORequest` → native IORequest, returns shadow address
3. `OpenDevice` → resolves IORequest shadow, calls native OpenDevice
4. `DoIO`/`SendIO`/`WaitIO`/`CheckIO`/`AbortIO` operate on native requests.
   Timer `DoIO()` calls `BeginIO()` once and returns directly on quick completion.
   The E clock units and `ReadEClock()` count PAL ticks (709379 Hz) on every
   native clock. The program's `GfxBase` reports PAL to match.
   Pending `timer.device` `WaitIO()` and `DoIO()` serve interrupts between sleeps
   using the task's private timer. A missing CPU or private timer, a missing
   reply port or a recursive lock hold leaves the native wait in use.
   A live polling `WaitIO()` makes one release and one obtain. A recursive
   release can leave the lock held. When the poller sees the stop, it
   aborts an eligible incomplete request once. The reply bound starts after
   any native abort returns. An incomplete request at the final locked
   sample lets the remover return while the stopped runner keeps polling.
   The program must keep the request and buffers live until completion. On
   collection the bridge clears pending and marks `NT_FREEMSG` if the mapping
   still matches. A runner stopped during native `DoIO()` or `WaitIO()`
   skips result copy-out on return.
5. `CloseDevice`/`DeleteIORequest`/`DeleteMsgPort` → cleanup

An asynchronous reply on a `PA_SOFTINT` port the program built itself runs
the port's interrupt on the submitting task, also during `Wait()` and a
private `WaitForChar()` or `Read()`. The handler can collect the request with
`GetMsg()` and submit it again. If it leaves the reply queued, `WaitPort()`
returns that request without removing it.

Shadow layouts exist for IORequest, IOStdReq, IOClipReq, IOExtSer, IOExtTD, IOAudio,
IODRPReq, IODRPTagsReq, and several printer IO structs.

A copy of an open non-audio request gets its own native request when
`io_Device` and `io_Unit` match an open in the same program.

For `clipboard.device`, use a 52-byte `IOClipReq` and set `mn_Length` to
52. If 52 bytes fit in program memory, a length of at least 52 enables
`io_ClipID` at byte 48. Keep the returned ID and
offset between `CMD_WRITE` calls and finish with `CMD_UPDATE`. Reset both
fields to zero before a new transaction. Repeat `CMD_READ` until
`io_Actual` is zero.

For a shorter or unset length or when 52 bytes do not fit, the ID stays in
the native request. Use the same request through update or the final
read and reset the offset for the next transaction. Both current-ID
queries return `IOERR_BADLENGTH` locally. Never declare more bytes than
the request has: the bridge writes the ID into them.

The bridge sets `io_Error` to `IOERR_NOCMD` for
[unsupported commands](INTERNALS.md#known-bugs-and-limitations)
that use clipboard hooks (`CBD_CHANGEHOOK`) or deferred posting (`CBD_POST`),
disk change interrupts, extended `trackdisk.device` requests, keyboard
reset handlers or `IND_ADDEVENT`.

When the program holds the lock and waits for input.device in
`DoSyncAction()`, its 68k input handlers pass the chain on when they detect the wait,
including events added by Intuition. They miss that chain and cannot
filter it later. See [Device I/O Path](INTERNALS.md#device-io-path).
If another handler replaced the original event before the program slept,
a bid already in progress checks for the wait on a 1 ms timer.

**Known limitation**: After `DoIO`/`WaitIO` complete, the native IORequest
fields (io_Error, io_Actual, etc.) are not synced back to the m68k shadow.
Programs reading these fields from m68k space will see stale values. See
[INTERNALS.md](INTERNALS.md) for details.

After the task waiting in `DoIO` or `WaitIO` is removed, the program
cannot rely on the request fields to tell when native access has ended.

### C Startup Library Auto-Open

Classic Amiga C compilers (SAS/C, Lattice, Aztec, DICE) embed a table of
library base pointer slots followed by library name strings in the binary.
`M68KEmu_AutoOpenLibs()` scans containment memory after hunk loading for this
pattern and pre-fills the base pointer slots with fake library bases, enabling
multi-hunk C programs to find their libraries without executing the startup
code's OpenLibrary loop.

### Shadow Struct System

The central challenge: m68k structs have different field offsets and sizes than
native AROS structs (32-bit vs 64-bit pointers, different alignment). When a
native function returns a struct pointer (e.g., `OpenWindow` returns a
`Window *`), the m68k code expects to read fields at m68k offsets.

The shadow system solves this by maintaining parallel m68k-layout copies of
native structs in containment memory. When a native function returns a struct
pointer, a shadow is created: a block of containment memory with fields copied
from the native struct at the correct m68k offsets. Pointer fields are
recursively resolved.

The shadow layout toolchain generates **297 struct layouts** from the NDK
and AROS headers. This covers virtually all
public AmigaOS structs across exec, dos, intuition, graphics, utility, workbench,
devices, libraries, resources, and datatypes. The offset extractor recurses into
embedded sub-structs (Node, Message, IORequest, Task, etc.) to map every scalar
leaf field at its actual offset. The most thoroughly mapped structs include
GfxBase (65 fields), Screen (62), Process (51), Window (26), ColorMap (19),
and IOStdReq (16). See [INTERNALS.md](INTERNALS.md) for the complete struct list.

The `OpenScreen` and `OpenWindow` thunks create shadows with properly wired
embedded structs: the Screen shadow includes registered ViewPort (offset 44) and
RastPort (offset 84) sub-shadows, and the Window shadow includes RPort, UserPort
(for IDCMP WaitPort/GetMsg), and WScreen back-pointer.

After graphics `WaitTOF` or DOS `Delay`, a program can see the first
pending IntuiMessage in `UserPort->mp_MsgList` on a window it opened
through `OpenWindow`, `OpenWindowTagList` or `OpenWindowTags`. This also
works with a program port shared between such windows. `WaitPort` returns
the copy and leaves it in place. `GetMsg` and `GT_GetIMsg` take it before later input.
Closing that window or disabling its IDCMP retires its published copy.

System requesters and native classes keep their input on the native
queue. A verify request or an earlier device reply must be collected
before later input can appear. A loop without `WaitTOF` or `Delay` sees
no new copies. See [IDCMP Message Flow](INTERNALS.md#idcmp-message-flow).

A program can draw through `Window.WLayer->rp` or `Window.RPort`. Both
name the same RastPort. The Layer and RastPort go together when
`CloseWindow` or `FreeSysRequest` closes the window. When window.class
closes it, both stay until the program ends. The Window and LayerInfo
fields of this Layer read zero. So do `front` and `back`, but for one case:
after `WindowToBack` or `WindowToFront` on a backdrop window of the
program, on its own screen, `front` names the title bar if the title is
shown, until the next library call of that task. It is not the order of
the layers. A program must keep the pointer it read, and some waits for a
change of `front` do not end: `INTERNALS.md` lists them. `DeleteLayer`
refuses to delete such a layer. The Lock of the Layer starts free and
works among the program's own tasks. It does not exclude Intuition or a
task that uses `LockLayer`.

`Screen.BarLayer` supplies the title bar's drawing port through its
`rp` field. On the program's own screen it also names the Layer_Info of
that screen, for library calls: its fields are zero there, and its lock is
private to the program. On another program's screen the pair lasts while
the program has the screen locked, and BarLayer is zero otherwise.
Successful `CloseScreen` and `CloseWorkBench` retire the identified
screen's copies.

`WhichLayer` reuses these layers. The border of a mapped GimmeZeroZero
window and a requester in a mapped window give a separate copy whose
`rp` is zero. It returns zero for an untracked window, a bar with no
live pair or any other layer without a known owner. Layer updates
refresh borrowed copies. The layer copy of a child window stays as at
the open.

A layer that the program makes on a Layer_Info from `NewLayerInfo`, or
on that of a screen, has a drawing port of its own in `rp` too. Its
bounds, LayerInfo and SuperBitMap can be read, `front` and `back` read
zero, and `WhichLayer` gives the address that the creator gave.
`DeleteLayer` ends the layer and its port. On a Layer_Info from
`NewLayerInfo` the BitMap can be a planar one that the program built
itself, with limits that `INTERNALS.md` lists. If the program disposes
of the Layer_Info or closes the screen first, the layers left there stay
allocated and cannot be used any more: calls on them do nothing and
return zero, and drawing through their `rp` draws nothing. On a
Layer_Info that the program set up with `InitLayers` a layer has no
port.

The shadow registry is a flat array (max 64 entries) with linear scan lookup.
Type tags distinguish shadow kinds: 1=Window, 3=RastPort, 4=MsgPort, 5=Screen,
6=ViewPort, 17=List, 20+=auto-generated layouts, 401=Layer pair.

### m68k Library Loading

Libraries without native AROS equivalents (e.g., `reqtools.library`) are loaded
as m68k hunk files. They belong in `LIBS68K:`. The loader searches in this order:

1. `LIBS68K:<name>` — dedicated assign for m68k libraries
2. `SYS:Libs68k/<name>` — the default when `LIBS68K:` is not assigned
3. `LIBS:m68k/<name>` — subdirectory
4. `LIBS:<name>` — fallback for compatibility

Only hunk files are taken from any of them, so the native AROS libraries in
`LIBS:` are never mistaken for m68k ones. To keep the m68k libraries
elsewhere:

```
Assign LIBS68K: Work:Libs68k
```

The loader:

1. Parses the hunk file (CODE/DATA/BSS/RELOC32)
2. Scans for `RTC_MATCHWORD` (`0x4AFC`) and reads the `RTF_AUTOINIT` function table
3. Builds a JMP absolute long jump table — m68k-to-m68k calls work with no traps
4. Handles both absolute and relative function pointers in the init table

Non-AUTOINIT libraries are not supported.

### Threading

GUI programs that block on `WaitPort` would freeze AROS if run in the main
process. `RunFile` uses `CreateNewProc(NP_Synchronous=TRUE)` to run the emulator
in a child process, allowing the AROS event loop to continue.

### dos.library Integration

To run m68k binaries transparently, two functions in `dos.library` need patching:

- **RunCommand**: Checks `GetSegListInfo(GSLI_68KHUNK)` — if the seglist is an
  m68k hunk binary, opens `m68kemu.library` and calls `RunHunk` instead of
  native execution.
- **CreateNewProc**: Same detection — m68k processes created via `CreateNewProc`
  are also routed through the emulator.

This makes m68k binary execution fully transparent: no special commands needed.

### Execution Lifecycle

1. `dos.library` detects hunk binary, calls `RunHunk(segList, stackSize, argPtr, argSize)`
2. `RunHunk` creates a 32 MB containment buffer and heap
3. Hunk segments are loaded into containment memory (with relocations applied)
4. exec.library and dos.library fake bases are set up with A-line trap jump tables
5. ExecBase shadow is initialized at address 4
6. `AutoOpenLibs` scans for C startup library tables and pre-fills them
7. Sentinel address (`0x00DEAD00`) is pushed as return address
8. After root CPU selection, AttnFlags is set once (0x007F with the active FPU
   profile, 0x000F otherwise). Moira CPU starts executing at the entry point in M68LC040 mode
9. Library calls trigger A-line traps → thunk dispatch → native AROS calls
10. When the program does RTS to the sentinel, execution stops
11. Context is destroyed, exit code returned to AROS

## Supported Libraries

The following 17 libraries are natively thunked (m68k calls → native AROS):

| Library | Auto | Manual | Total | Key Coverage |
|---------|------|--------|-------|-------------|
| exec.library | 70 | 46 | 115 | Memory, tasks, signals, semaphores, messages, devices, libraries |
| dos.library | 110 | 52 | 159 | File I/O, locks, CLI, pattern matching, ReadArgs, packets |
| intuition.library | 125 | 18 | 138 | Windows, screens, gadgets, menus, IDCMP, requesters |
| graphics.library | 169 | 15 | 184 | Rendering, text, blitting, layers, fonts, colors |
| layers.library | 14 | 28 | 40 | Layer management |
| utility.library | 42 | — | 42 | TagItem processing, hooks, date functions |
| gadtools.library | 16 | 2 | 18 | GadTools gadget toolkit |
| asl.library | 8 | 8 | 8 | File/font/screenmode requesters (the manual thunks take over all eight calls) |
| commodities.library | 29 | — | 29 | Input event handling |
| cybergraphics.library | 22 | 16 | 24 | RTG (retargetable graphics) |
| datatypes.library | 30 | — | 30 | Multimedia data type system |
| diskfont.library | 3 | — | 3 | Disk-based font loading |
| expansion.library | 22 | — | 22 | Expansion board management |
| icon.library | 21 | — | 21 | Workbench icon handling |
| iffparse.library | 40 | — | 40 | IFF file parsing |
| keymap.library | 4 | — | 4 | Keyboard mapping |
| locale.library | 33 | 1 | 34 | Localization |
| **Total** | **764** | **~160** | **~911** | |

Libraries not in this list are loaded as m68k code and executed
within the emulator.

## Tested Programs

| Program | Size | Type | Status |
|---------|------|------|--------|
| LZX | 83 KB | CLI archiver (commercial) | ✅ Full functionality |
| olha | 291 KB | SFX archiver (6 hunks, relocations) | ✅ LH5 decompression, CreateDir |
| ROLEX | 13 KB | Clock (custom screen, GUI loop) | ✅ Opens screen, event loop works |
| SysInfo 4.4 | 62 KB | System info (7 hunks, custom screen) | ✅ Renders full UI (title, menus, buttons, text) |
| Directory Opus 4.12 | 328 KB | File manager (GUI, m68k libraries) | ✅ Loads dopus.library, shows AutoRequest dialog, responds to button click |
| AmigaTerm 1.0 | 82 KB | Terminal emulator (GUI) | ✅ Opens window, clean exit |
| Textcraft Plus | 208 KB | Word processor (GUI, custom screen) | ✅ Opens screen/window, sets colors, clean exit |
| reqtools.library | 56 KB | m68k shared library (29 functions) | ✅ |

## Known Limitations

### CPU

- The 68040 MMU registers support supervisor MOVEC readback with translation disabled.
  PTEST leaves MMUSR intact.
- The program's interrupt handlers can run between instructions and during
  signal waits (including signal-based `WaitPort()`), timer-backed `Delay()`
  (also used by `WaitTOF()` and blitter waits), serviced timer device
  `WaitIO()` and `DoIO()` calls, sliced socket `WaitSelect()` calls and
  private `WaitForChar()` and `Read()` waits with timer service before a
  drain.
  Blocking native DOS transfers can delay delivery.
- Audio periods are PAL ones. On a native NTSC audio clock they are
  rounded to its nearest period, which can shift the pitch slightly.
- The CPU samples timed chipset requests on clock polls. A program can
  also observe an audio word end after DMA stops by reading `INTREQR`.
  At short periods this delay can leave a stopped channel idle after a
  single request.
- If a vector handler leaves a request set, delivery retries at a later
  clock poll or wait service pass.
- Several missed vertical blanks produce only one interrupt request.
- Single-threaded: one m68k instruction at a time, no cycle counting

### Memory

- Fixed 32 MB containment; requested root stacks must fit above the ROM and a free heap chunk
- A 68k seglist copied for a child started with `NP_FreeSeglist` FALSE, or by `CreateProc`, stays allocated until the program ends
- No MEMF_CHIP/MEMF_FAST distinction (requirements parameter ignored)
- No memory protection within containment

### Thunks

- `RawDoFmt` only handles %s, %d, and %ld; other specifiers get basic fallback
- `CreatePool` returns fake handle; pool semantics not preserved
- An accepted `RemTask(other)` ends a task started by the program with
  `AddTask()` and normally returns after the runner's teardown. The remover
  abandons the wait on a program fault or its own removal. The bridge logs
  a refusal and leaves the target's state unchanged if the caller lacks
  task state or lock ownership at depth one, is in a callback or interrupt,
  or has raised IPL. The bound counts 50 one-tick delays from samples under
  the lock and resets on excluded samples. Pre-start and teardown have no
  deadline. If a native call exceeds the bound or polling `WaitIO()` still
  sees no reply 50 ticks after any abort returns, the remover returns
  without faulting the program. `AddTask()` can reuse the Task address
  immediately. The old runner executes no more 68k code and keeps the
  context alive until it unwinds, possibly indefinitely. Late teardown
  skips `tc_MemEntry` entirely, leaving those blocks for the program or
  arena cleanup. A call returning at the last sample can still cause
  detachment. Restoring `Forbid()` or `Disable()` nesting can still wait
  for an active engine call.
- An AddTask runner with its own task state normally uses its timer for
  `Delay()` even without a chipset deadline, and checks for removal between
  fallback ticks. After a full lock release and when the runner is scheduled,
  the private signal wakes the timer wait so it can reap the request.
  On the orphan task state, Delay can take the older native route and wait its full duration.
- Ending an AddTask runner can leave semaphores held, including grants from
  an unfinished `ObtainSemaphoreList()`, blit nodes queued or a native audio
  allocation without a Paula attachment. An audio close can defer and leave
  an existing attachment, and a Paula reclaim can lead to later native calls
  while the runner unwinds.
- `Forbid`/`Permit`/semaphores are no-ops (single-threaded assumption)
- A commodities broker stays registered when its program ends. Object deletion
  can leave stale handles, a deleted parent can leave its children linked to
  freed storage, and a live object can still name a deleted port.
- `LockBitMapTagList` with `LBMI_BASEADDRESS` returns NULL when the bitmap's
  pixels are not in the program's memory.

### Device I/O

- Endianness issues for structured (non-byte) io_Data buffers
- Use one submitting task per `PA_SOFTINT` reply port. Ordinary messages and
  separate audio start messages do not run the port's interrupt.
- A stalled native `audio.device` worker can block its caller indefinitely,
  including during the last `CloseDevice()` and at the exit of a task that
  locked playing channels.
- `CloseDevice()`, task exit and context teardown poll eligible in-flight
  requests for a bounded time before closing or deferring; a close that
  defers stays deferred until a later `CloseDevice()` retry or context
  teardown. A request retained on a departed Process port cannot be closed
  by a surviving task. Requests a child leaves outstanding hold only that
  child's storage until those slots are collected, released or resubmitted
  after completion, or until teardown, and outstanding I/O at teardown can
  keep the program's memory allocated.

### Shadow System

- Max 1024 simultaneous shadows (linear scan lookup)
- Max 64 libraries, looked up by name in the same table; jump tables sized
  from each library's highest LVO
- Max 32 tasks of one program (its own process and the ones it creates)
- 1 of 298 structs lacks a shadow layout (RegionRectangle — no scalar fields)

### Custom Chips

- No copper, bitplane/display/playfield (`BPL*`, `DIW*`, `DDF*`, `FMODE`),
  sprite (`SPR*`), color palette (`COLOR00-31`), disk (`DSK*`), serial/UART
  (`SER*`), joystick/mouse/pot (`JOY*`, `POT0/1DAT`, `POTGO`), collision
  (`CLX*`), or PIO audio (`AUDxDAT`) emulation
- `ADKCON` stores bits 0-14 for readback via `ADKCONR`, with no effect on
  audio modulation, disk, or UART
- Non-blitter/non-audio `DMACON` bits (copper, bitplane, sprite, disk, `BLTPRI`)
  are stored and read back in `DMACONR` with no hardware effect
- A locked audio channel started with the interrupts of its key masked sets
  its requests by the clock, also if the interrupt is enabled after a first
  length was written. If a request comes before the real end of a buffer, a
  new length can replace the buffer that still waits, which is then not heard
- After the theft of a locked audio channel, or if the device refuses its
  first write at once, `INTREQR` does not show the request of the DMA start. A
  program that polls for it can wait forever
- An unlocked audio channel that the program allocated shows no request in
  `INTREQR` while it plays from its registers, unless it belongs to a group
  served by a vector as above
- Installing or enabling an audio vector after DMA starts does not change
  ordinary unlocked playback. Each allocation needs an enabled vector
  on a newly started channel to form a group. Otherwise a later `LEN` write
  can queue an indefinite repeat.
- Reopening a lost private Paula allocation interrupts other voices and
  requires all four audio channels to be available together.
- Blitter executes synchronously when `DMAEN | BLTEN` are set; beam advances
  only on register reads (2 color clocks per read), not per-instruction
- CIA `SDR` serial shift register, external `CNT` pulses, TOD alarm writes/IRQs,
  and physical port-pin side effects (LED, overlay, disk motor) are not emulated

### Hunk Loader

- Max 100 hunks per binary
- Overlaid files (HUNK_OVERLAY) only through RunFile, and only their root: no
  overlay nodes loaded by dos (HUNK_BREAK)
- No HUNK_DEBUG or HUNK_SYMBOL support
- Non-AUTOINIT m68k libraries not supported

## File Structure

### Core

| File | Description |
|------|-------------|
| `m68kemu.conf` | AROS library definition (LVO 5: RunHunk, LVO 6: RunFile) |
| `m68kemu_intern.h` | Context struct, fake lib bases, inline helpers, memory accessors |
| `m68kemu_moira.cpp` | Moira subclass, A-line exception handler, sentinel detection |
| `m68kemu_run.c` | RunHunk/RunFile entry points, process creation, ExecBase shadow init |
| `m68kemu_engine.c` | The optional engine: selection by `M68KEMU_CPU`, its map of the program's memory, invalidation, the end |
| `m68kemu_memory.c` | Containment memory allocation, heap allocator, hunk loaders |
| `m68kemu_init.c` | Library init/open/close |
| `m68kemu_stubs.c` | AROS library stubs |
| `mmakefile.src` | Build rules (C++20 for Moira, links stdc++/stdcio/stdc/posixc) |

### Thunks

| File | Description |
|------|-------------|
| `m68kemu_thunks.h` | THUNK_D/A/PTR/DPTR/SET_D/SET_A macros, thunk entry/table structs |
| `m68kemu_thunks.c` | ~160 manual thunks, shadow registration, OpenLibrary with auto-registration |
| `m68kemu_thunks_gen.c` | 764 auto-generated type-aware thunks across 17 libraries |
| `m68kemu_thunkgen.py` | Generator: reads FD files + NDK clib protos → emits C thunks with correct pointer translation |

### Shadow Struct System

| File | Description |
|------|-------------|
| `m68kemu_shadow.h` | Field type enums (SF_BYTE/WORD/LONG/PTR), M68KFieldMap, M68KStructLayout |
| `m68kemu_shadow.c` | Generic shadow engine: create/sync/destroy with recursive sub-layouts |
| `m68kemu_shadow_layouts.h` | **Generated**: 297 struct layouts, 3,161 field mappings; native offsets by `offsetof()` |

### Shadow Layout Toolchain

| File | Description |
|------|-------------|
| `gen_offset_extractor.py` | Scans NDK headers → emits C file with `offsetof()` + `sizeof()` for every struct field |
| `gen_shadow_layouts.py` | Reads `m68k_offsets.txt` and emits `m68kemu_shadow_layouts.h` |
| `m68k_offsets.txt` | m68k struct offsets (3,318 field lines, 298 structs), each mapped field with its native member; checked in |

#### Regenerating Shadow Layouts

The header is written from `m68k_offsets.txt` alone:

```bash
python3 gen_shadow_layouts.py m68k_offsets.txt > m68kemu_shadow_layouts.h
```

The m68k offsets are fixed (AmigaOS binary compatibility) and are the only
numbers in it. Each row names the native member, and the compiler of the target
fills in the rest: the offset by `offsetof()`, and for a 4-byte field whether
the native member has 8 bytes and so is a pointer. The header therefore needs
no regeneration for another target, or when a public struct changes.

An `OFF` line of `m68k_offsets.txt` ends in the native member, a `SIZ` line in
the header that declares the struct:

```
OFF|Library|ln_Name|10|4|lib_Node.ln_Name|
SIZ|Library|34|exec/libraries.h|
```

A field without a member is not mapped.

To add new structs to the m68k side (requires `m68k-amigaos-gcc`):

```bash
python3 gen_offset_extractor.py > offsets_src.c
m68k-amigaos-gcc -S -o m68k.s offsets_src.c -I $NDK_INCLUDE
grep -oP '(OFF|SIZ)\|[^"]*' m68k.s | sed 's/#//g' > new_offsets.txt
```

Merge the new lines into `m68k_offsets.txt` instead of replacing it (see
INTERNALS.md). The extractor writes the member as the NDK headers have it. Where
AROS names or nests it differently, or lacks it, the build of `m68kemu_shadow.c`
stops at that row: correct the member, or remove it to leave the field unmapped.

### m68k Library Loader

| File | Description |
|------|-------------|
| `m68kemu_m68klib.c` | Loads .library hunk files from LIBS:, scans for RTC_MATCHWORD, builds JMP table |

### Moira Submodule

| Path | Description |
|------|-------------|
| `Moira/` | Git submodule: [github.com/dirkwhoffmann/Moira](https://github.com/dirkwhoffmann/Moira) |

### Tests

| File | Description |
|------|-------------|
| `tests/m68kemu_host/test_m68kemu.cpp` | Host-side unit tests: context, heap, endian, pointer translation, lib bases |
| `tests/m68kemu_host/test_moira_exec.cpp` | Host-side Moira execution tests: MOVEQ/RTS, ADD, loops, memory access |
| `tests/m68kemu_host/test_hello_thunks.cpp` | Host-side end-to-end: A-line trap → thunk dispatch → return |
| `developer/debug/test/m68kemu/test_m68kemu.c` | AROS-side test: opens m68kemu.library (execution test incomplete) |

## Building

### Prerequisites

- AROS source tree with the `emu68-hosted` branch
- GCC 14 (GCC 15 crashes the AROS linux-x86_64 hosted build)
- C++20 support (for Moira)
- Python 3 (for code generators)

### Build Commands

```bash
cd $AROS_BUILD_DIR
rm -rf bin/linux-x86_64/gen/rom/m68kemu
make kernel-m68kemu
```

The built library appears at `bin/linux-x86_64/AROS/Libs/m68kemu.library`.

### Installation

Copy `m68kemu.library` to `AROS:Libs/`. With the `emu68-hosted` branch,
`dos.library` automatically detects m68k hunk binaries and routes them through
the emulator — no configuration needed.

Without the dos.library patch, use the `RunM68K` CLI tool:

```
RunM68K <m68k-binary> [arguments]
```

### Running Tests

```bash
# Host-side unit tests (no AROS required)
cd tests/m68kemu_host
make
./test_m68kemu

# Moira execution tests (manual build)
g++ -std=c++20 -I../../rom/m68kemu/Moira -o test_moira_exec \
    test_moira_exec.cpp -DNO_INLINE_STDARG

# AROS-side test (built with AROS)
make test-m68kemu
```

## Dependencies

| Dependency | Version | License | Purpose |
|------------|---------|---------|---------|
| [Moira](https://github.com/dirkwhoffmann/Moira) | HEAD | MIT | M68000 CPU emulation core |
| AROS SDK | — | MPL | Target platform headers and libraries |
| GCC | 14.x | GPL | C/C++ compiler (C++20 for Moira) |
| Python | 3.x | PSF | Code generators (thunks, shadow layouts) |
| m68k-amigaos-gcc | 15.x | GPL | m68k cross-compiler (only for regenerating m68k_offsets.txt) |
| AmigaOS NDK | 3.2 | Hyperion | m68k struct definitions (via m68k-amigaos-gcc sysroot) |

## Further Reading

- [INTERNALS.md](INTERNALS.md) — Deep technical reference: memory model, shadow
  engine internals, complete struct layout list, thunk generator details, device
  I/O analysis, and known bugs.

## Author

- **Fabian Schmieder** ([@metaneutrons](https://github.com/metaneutrons)) — Architecture, design, implementation, and AROS system integration.

## Acknowledgments

This project would not be possible without:

- **Dirk W. Hoffmann** — Author of [Moira](https://github.com/dirkwhoffmann/Moira),
  the cycle-accurate Motorola 68000 emulator at the heart of this project. Moira
  is also the CPU core of [vAmiga](https://dirkwhoffmann.github.io/vAmiga/),
  Dirk's outstanding Amiga 500/1000/2000 emulator. His meticulous work on
  accurate m68k emulation made this entire effort possible.

- **The AROS Development Team** — For building and maintaining AROS, the open-source
  AmigaOS-compatible operating system that serves as the host platform.

- **Hyperion Entertainment** — For the AmigaOS NDK 3.2, which provides the
  authoritative struct definitions used to generate the shadow layout tables.

- **The Amiga community** — For keeping the platform alive for over 40 years and
  producing the software that this emulator aims to preserve.

## License

`m68kemu.library` is part of AROS and licensed under the
[AROS Public License (APL)](LICENSE), the same license as AROS itself.

The Moira CPU core is licensed under the
[MIT License](https://opensource.org/licenses/MIT).
See `Moira/LICENSE` for details.
