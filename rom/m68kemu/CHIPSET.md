<!--
    Copyright (C) 2026, The AROS Development Team. All rights reserved.
-->

# m68kemu.library: the interface of an optional library of custom chips, version 1

This is the contract between `m68kemu.library` and a library that emulates
the Amiga's custom chips and CIAs for one 68k program, in place of the set
m68kemu has of its own. `m68kemu_chips.h` is the interface in C, installed
with the system's includes as `<libraries/m68kemu_chips.h>`;
`m68kemu_chips.c` is m68kemu's side of it. A program gets such chips only
when it asks for them by name; nothing here runs otherwise.

The interface is new and has one user so far. It may still change with its
number.

## 1. Design in one paragraph

m68kemu's own chips (`m68kemu_chipset.c`) are a bridge: they forward what a
program does with Paula, the CIAs and the blitter to the native devices, and
they run on the host's clock. That serves a program that touches a few
registers and otherwise uses the system. A program that takes the whole
machine needs chips that behave as one machine in the program's own time. A
library can supply them. m68kemu stays the owner of the CPU, of the
program's memory and of interrupt delivery; the library owns the chips and
whatever it makes of their picture and sound. m68kemu lends it the low part
of the program's memory as Chip RAM, tells it the program's time, passes it
every access to the CIA and custom pages, and reads back `INTENA`, `INTREQ`
and the time at which the chips could next matter to the program.

## 2. Discovery, versions and sizes

`M68KEMU_CHIPSET` is read once by `RunHunk` and `RunFile`, as `M68KEMU_CPU`
is, before the engine is selected and the program is loaded. Unset, empty or
`internal` is m68kemu's own set. Any other value of up to 30 characters is
the name of chips the library is asked for.

m68kemu opens `chipset.library` (any version) and calls its first function,
at offset 5, with `M68KCHIPS_INTERFACE` in D0 and the size of
`struct M68KChipsOps` in D1. The function returns the table, or NULL for an
interface or a size it does not know. m68kemu accepts a table whose
`size_of` is at least its own, whose `interface` is `M68KCHIPS_INTERFACE`
and which has all five functions.

A request that cannot be met is never replaced by other chips. `RunHunk` or
`RunFile` returns -1 with `ERROR_INVALID_RESIDENT_LIBRARY` and one line in
the log that says why, before any 68k instruction:

| The line ends with | When |
| --- | --- |
| `chipset.library is not there` | the library did not open |
| `chipset.library has no chips for interface 1` | its first function returned NULL |
| `the library's table is not one of interface 1` | size, number or a missing function |
| `the program's memory is already in use` | something was allocated before the choice |
| `the library has no chips of that name` | `open` returned `M68KCHIPS_ERR_NAME` |
| `the chips have no memory` | `M68KCHIPS_ERR_NOMEM` |
| `the chips cannot use the program's memory` | `M68KCHIPS_ERR_RAM` |
| `the chips failed` | any other status of `open` |
| `the chips' answer is not one of interface 1` | no handle, no clock, a first time other than 0, or a Chip RAM size outside the limits of section 4 |

## 3. Calls, ownership and concurrency

Every call is made by a task of the program that holds the program's lock:
one call at a time for one set of chips. The library may be open for several
programs at once, each with its own chips.

- `open(host, name, opened, state)` makes the chips. `host` and what it
  points to stay valid until `close` returns. It fills `opened` and the
  first `state`.
- `close(chips)` ends them. m68kemu calls it once, before the program's
  memory is freed, and then closes the library. It is also called for the
  handle of an `open` that returned OK with an answer m68kemu refuses (the
  last line of the table above).
- `advance`, `read` and `write` are section 5 and 6.

Every call but `close` returns a status: `M68KCHIPS_OK`, or the reason the
chips can no longer be the program's. After a status that is not OK m68kemu
calls nothing but `close`, writes one line that ends with `the program is
stopped`, and ends the program as it does after a fault.

`ram_written(host, addr, size)` is the one call in the other direction: the
chips wrote the program's memory themselves, as disk or blitter DMA does.
The library calls it from inside one of the calls above, for every such
range, so that an engine never runs a translation of code that has changed.

## 4. Chip RAM

`host->ram` is the program's memory from its address 0 and `host->ram_size`
the most the chips may take of it (2 MiB today). `open` answers in
`opened.ram_size` how much of it is the chips' Chip RAM: at least 512 KiB,
at most what was offered. m68kemu ends the program's Chip memory there
before anything is allocated from it: `AllocMem(MEMF_CHIP)` and the memory
list agree with the chips, and so does `MaxLocMem` of the program's
ExecBase from the program's first instruction on.
The memory between that end and the 2 MiB mark is not used.

All of low memory is the program's. m68kemu's own 68k code (the return of
an exception, the entry of an interrupt, the default trap code) is at
`0xF81000` in the ROM area for a program with a library's chips, 192 bytes
that the program cannot write, and not at `$100` among the exception
vectors, where a program that takes the machine over puts vectors or code
of its own. The first eight bytes stay m68kemu's: a write to them is
dropped, and address 4 holds the program's ExecBase.

The program's own writes to this memory do not pass through the library.
m68kemu guarantees instead that the chips are at the program's time before
any byte below `opened.ram_size` changes (section 5).

## 5. Time

Every time of the interface counts from `open`, in a unit the chips choose
and state in `opened.clock_hz` (a PAL colour clock is 3546895 in a second).
The chips have no clock of their own: they are where the last call brought
them, in `state.time`.

The program's time is m68kemu's to say. The interpreter counts CPU cycles
and takes two of them for one unit: the rate of a 68000 on a colour clock,
with no claim about how long one instruction of the CPU Moira plays would
take on that machine.

The chips may lag behind the program for as long as the program cannot tell.
After every call they say until when that is: `state.deadline`, the first
time at which they could change something the program can see (an interrupt
request, a DMA write), or `state.follow` when they cannot say, which makes
every instruction count. m68kemu brings them to the program's time with
`advance(chips, time, state)`:

- after an instruction, when the program's time has reached the deadline or
  `follow` is set;
- before the program writes a byte of their Chip RAM;
- before an exception or a library call, which may write that memory
  natively;
- at the clock step of the interrupt poll.

`read` and `write` carry the time of the access and bring the chips there
first. After a call that returned OK the chips are at the time of the call,
not past it, and `state.time` says so: chips that answer another time are
no longer the program's (section 3), with the reason `the chips are not at
the program's time`. A time never goes back; `M68KCHIPS_ERR_TIME` answers
one that does.

While the program waits in a native call (`Wait`, `Delay`, a slow library
function), no time passes for the chips: they stand still. A program that
sleeps until one of its interrupt servers signals it does not wake. This is
the main limit of version 1.

Only the interpreter counts cycles. A program with a library's chips runs on
it: `M68KEMU_CPU=auto` says so in its line, `M68KEMU_CPU=jit` is refused
like an engine that is not there.

## 6. Registers

`read(chips, time, addr, size, value, state)` and `write(...)` are the
program's accesses to the CIA pages (`$BFD000` to `$BFEFFF`) and the custom
page (`$DFF000` to `$DFFFFF`), at the address the program used, one or two
bytes wide. A value is the bytes in the program's order, in the low bits.
m68kemu splits a long word into two words. A register the chips do not have
is `M68KCHIPS_ERR_ACCESS`, which ends the program: the chips answer for the
whole of both ranges.

Before the program's first instruction m68kemu writes what Exec has set up
on a running machine: `DMACON` `$8240` (master and blitter), `INTENA`
`$E008` (master, PORTS and EXTER), CIA-A DDRA `$03` and PRA `$00` (the
power light on, which is also the audio filter).

## 7. Interrupts

Delivery is m68kemu's: the vectors of the program's ExecBase, the server
chains, the program's own autovectors and the return. After every call
m68kemu copies `state.intena` and `state.intreq`, which read as `INTENAR`
and `INTREQR` do, and its dispatcher works from them.

What Exec does to the two registers on a real machine m68kemu does through
`write`:

- a request Exec has served is cleared with a write to `INTREQ`;
- `AddIntServer` sets the source in `INTENA`, `RemIntServer` of a chain's
  last server clears it;
- an audio request that nobody of the program takes is cleared in both.

No interrupt of the chips starts while the program waits in a native call
(section 5).

## 8. The end of the program

`state.stop` set after any call ends the program without a fault and without
a line: the chips' own way out, for a window the user closed or a key that
means quit.

## 9. Picture, sound and input

They are no part of this interface. The library shows what its chips draw
and plays what they play, to whoever it has arranged that with; m68kemu does
not know what a frame is. The bridges of m68kemu's own chips to
`audio.device`, to the screens of Intuition and to the input handler do not
see a library's chips: a program that uses both is in two machines at once,
and m68kemu's own set is the right one for it.

A program with a library's chips has a display of its own, and so its Views
are its own. `LoadView()` sets the `ActiView` of the program's GfxBase and
does not reach AROS, whose display stays as it was; a View outside the
program's memory is refused with a line in the log. `RemakeDisplay()` and
`RethinkDisplay()` make the native call and then bring back the View of the
program's screens. No Copper list is built from a View: the chips show what
the program writes to them.

## 10. Scope

Version 1 is the interpreter, with the limits above. Not in it, and the
next steps in this order: time that passes while the program waits in a
native call, with the chips' interrupts served there; the engine, with the
program's time counted in instructions and the budget of a run taken from
the deadline; a rate of the program's time that can be set.
