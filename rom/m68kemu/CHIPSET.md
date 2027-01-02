<!--
    Copyright (C) 2026-2027, The AROS Development Team. All rights reserved.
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

With a library's chips, the Chip RAM heap starts at `$010400`, above the
vectors and library bases. A program gets the low end of the first free
chunk that fits unless it asks for the high end with `MEMF_REVERSE`.
m68kemu uses that flag for the Chip memory header, the idle sprite and
the system Copper lists to keep them clear of writes to low addresses.

All of low memory is the program's. m68kemu's own 68k code (the return of
an exception, the entry of an interrupt, the default trap code) is at
`0xF81000` in the ROM area for a program with a library's chips, 192 bytes
that the program cannot write, and not at `$100` among the exception
vectors, where a program that takes the machine over puts vectors or code
of its own. The first eight bytes are RAM like the rest. Address 4 holds
the program's ExecBase when it starts, and a program that writes there has
what it wrote from then on, as on an Amiga; m68kemu does not read its own
ExecBase back from there.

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
take on that machine. While all tasks of the program sleep, its time is the
host's (below).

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

While every task of the program sleeps in a native call, none of them holds
the program's lock, and the program's time is the host's: what the host's
clock counts from the task that lets go of the lock to the task that takes
it again is added to the program's time, in the chips' unit. Of one sleep
at most a tenth of a second is added: more than that, with nobody taking
the chips through it, was no time of the program's. A native call that does
not sleep adds nothing, and the chips stand still for it. On a host without
a clock (no `timer.device`) no sleep adds anything.

The waits m68kemu makes for the program (`Wait`, `WaitPort`, `Delay`,
`WaitTOF`, `WaitIO`, a packet sent to a handler) take the chips through that time
while it passes. Such a wait sleeps 20 ms at a time at most. When a source
of the chips can interrupt it (section 7) it sleeps until their deadline,
or 1 ms when they say `follow`. After each sleep it advances the chips
through the time slept in steps no request can hide in: from deadline to
deadline, or by a raster line of a PAL display (1/15625 s) while `follow`
is set. A native call that sleeps in another way leaves its time to the
program's next instruction, which finds the chips that much later, in one
step.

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

Before the program's first instruction m68kemu writes what the system has
set up on a running machine:

- the display registers nobody reads back, as a PAL Workbench leaves them
  (`DIWSTRT` `$2C81`, `DIWSTOP` `$2CC1`, `DDFSTRT` `$3C`, `DDFSTOP` `$D4`,
  `BPLCON1` 0, `BPLCON2` `$24`, both modulos 0), with `BPLCON0` `$0200`:
  no bitplanes, since there is no Workbench picture;
- `COP1LC` with a copper list of its own, in Chip memory allocated from the
  program's, which sets the eight sprite pointers to an empty sprite and
  then jumps to the second list, as the one of graphics.library does;
  `COP2LC` with a second list that waits for ever, where graphics.library
  has the lists of its View;
- `DMACON` `$83F0` (master, bitplanes, copper, blitter, sprites and disk);
- `INTENA` `$E02C` (master, EXTER, VERTB, PORTS and SOFTINT);
- CIA-A DDRA `$03` and PRA `$00` (the power light on, which is also the
  audio filter);
- `VPOSW` `$8000`, the long frame bit: a display without interlace has long
  frames there, 313 lines in PAL, and a program may wait for line 312.

A program that takes the machine without a word to the system, as many
intros do, counts on this: it writes its own copper list, sometimes only
to `COP2LC`, and expects the DMA on; it writes its own vertical blank
handler into the autovector and expects the request enabled. When the lists
cannot be allocated `COP1LC` and `COP2LC` are not written and `DMACON` is
`$8240`, master and blitter alone.

The two lists are also those of the program's GfxBase, which is made at
the start, whether the program opens graphics.library or not, as it is there
on a real machine. Its address is the data of Exec's blitter vector, at
`$9C` of ExecBase, where programs that take the machine look for it:
Kickstart's graphics.library owns that vector. The base is in the ROM area
with m68kemu's 68k code: a program that takes the machine without opening
the library may already use the low address it would have had. A program
without a library's chips has its GfxBase when it opens graphics.library and
0 there. In the base `copinit` is the first, which a program puts back in
`COP1LC` when it leaves, and `LOFlist` and `SHFlist` are the second, the
list of the frame. Section 7 has what the vertical blank does with them. The
bus has two calls for this, `gfxbase` and `vblank`, that only a set that is
the program's display has.

A program can wait for a blit by setting `BLTPRI` in `DMACON` and clearing
it again. While `BBUSY`, `BLTPRI`, `DMAEN` and `BLTEN` are all set, the next
custom or CIA register access waits, even the write that clears `BLTPRI`.
m68kemu checks every eight chip clocks and lets the access through after
`$100000` clocks even if the blitter is still busy. Ordinary memory accesses
do not wait. On an Amiga a 68000 running from Chip RAM waits on every chip
bus cycle.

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
- an audio request that nobody of the program takes is cleared in both;
- a blitter request that nobody of the program takes is cleared in
  `INTREQ`: graphics.library owns that vector on a real machine, and a
  program may enable the request and leave it to the system;
- at a vertical blank that the system serves, the list of the frame goes
  to `COP2LC`, as graphics.library's server does: the address in
  `GfxBase->LOFlist`, or m68kemu's second list when that is 0 or the
  base could not be made. A program may install its
  Copper list by storing it there, with the interrupts still the system's,
  and never write a Copper register. One that writes `COP2LC` itself and
  leaves the system's vertical blank running loses its list at the next
  frame, there as here.

A program that replaces the level 3 vector gets the interrupt first.
If its handler jumps to the saved Exec vector with the vertical blank still
pending and enabled, the system loads `COP2LC` and serves the request as usual.
If the handler has cleared all requests on that level, the stub just
restores the registers and returns.

The two CIAs are the library's, and `ciaa.resource` and `ciab.resource`
are still m68kemu's. For a CIA that has a vector of the resource's
(`AddICRVector`), m68kemu does the resource's half through the bus: at the
CIA's interrupt it reads the chip's ICR (`$BFED01`, `$BFDD00`), which
clears it there, and calls the vectors of the flags it read; after the
request is cleared in `INTREQ` it reads the ICR once more, for a flag the
chip raised while the vectors ran. `AddICRVector`, `RemICRVector` and
`AbleICR` write the chip's mask, `SetICR` reads the ICR first, and both
set the CIA's request in `INTREQ` when a flag the resource holds is
enabled. A CIA without such a vector is not read: its ICR is the program's
own.

While the program waits (section 5), a request is served where it came up.
The wait stops the chips at the step that brought the request, runs the
program's handlers on the waiting task as Exec would, and then goes on with
the rest of the time slept: two requests of one source in one sleep are two
interrupts, each at its own time. This is for a source that is enabled, has
a server or a handler of the program, and is on a level whose vector is
Exec's and above the interrupt mask of the waiting task, with interrupts
not disabled. A level whose vector the program has replaced is not served
in a wait: its request stays for the program's next instruction after the
call, and requests of one source that came up in between are one.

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
program's screens. `MrgCop()` does not reach AROS either.

The chips show a View that the program builds from its own structures
(`m68kemu_chipsview.c`). `MakeVPort()` succeeds and builds nothing.
`MrgCop()` makes one Copper list for all ViewPorts in the program's Chip RAM
and puts it in the View's `LOFCprList`; called again for the same View it
writes the same list, unless the program cleared that field to have a second
one. `LoadView()` stores the list in `LOFlist` and `SHFlist` of the GfxBase
and in `COP2LC`, where the system's first list, the one in `COP1LC` and
`copinit`, jumps after it has set the eight sprite pointers to an empty
sprite, and turns the DMA of the Copper and the bitplanes on. `COP1LC`
itself is left alone, as a program that takes the machine puts it back from
`copinit`. `LoadView(NULL)` and a View without a list give the Copper an
empty list and turn the bitplanes off. Later calls of `LoadRGB4()`,
`SetRGB4()` and the like change the colours in the list as well as in the
ColorMap, and `ScrollVPort()` the pointers, the delay, the fetch and the
modulo. A ViewPort without a ColorMap has its colours in the lists only, 32
of them and black until they are set. `FreeCprList()` frees such a list.

Shown are low and high resolution without interlace, one ViewPort below the
other, up to six planes with half-brite and hold-and-modify (four in high
resolution), dual playfields, scrolling with `RxOffset` and `RyOffset`, and
the user Copper list of a ViewPort. The Copper has the line above a ViewPort
for its moves: when two touch, the second loses its first row. In a user
Copper list a wait counts from the top of the ViewPort; column 0 is the
start of the line, any other counts low resolution pixels from the left edge
of the ViewPort. What waits for a line below it is left out. Limits:

- an interlaced View shows its first rows only, as if it had no interlace,
  and there is no list for the short frames;
- no AGA: the first 32 colours, four bits a gun, and no `FMODE`;
- high resolution scrolls in steps of two pixels;
- the sprites of graphics.library (`MoveSprite()`, `ChangeSprite()`) and its
  GELs are not shown;
- `ChangeVPBitMap()`, genlock and the mode IDs of a ColorMap do nothing;
  `VP_HIDE` leaves a ViewPort out at the next `MrgCop()`;
- a program's Intuition screens are AROS's, and a View with the ViewPort of
  a screen in it does not show that one.

`WaitTOF()` returns when the chips begin their next frame, `WaitBOVP()` when
they are below the ViewPort, and `VBeamPos()` answers their line. A loop
around `WaitTOF()` so runs once a frame, whatever its work takes. Without a
timer for the wait it lasts a fiftieth of a second of the host's.

A screen that such a program opens is still a screen of AROS, and it opens
behind the others, whatever `SA_Behind` the program gave. A loader opens an
empty screen before it takes the machine, and in front it would cover the
user's display for as long as the program takes to draw. The program can
draw on its screen and bring it to the front with `ScreenToFront()`, and so
can the user.

## 10. Scope

Version 1 is the interpreter, with the limits above. Not in it, and the
next steps in this order: the engine, with the program's time counted in
instructions and the budget of a run taken from the deadline; a rate of the
program's time that can be set; the time of native calls that do not sleep;
a program's own autovectors served while it waits.
