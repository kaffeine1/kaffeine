# Custom chips for programs that take the machine

> **Status, 2 January 2027.** The demos, intros and games below ran on hosted
> x86_64 only. On AArch64 the library is built and has run small test programs
> under QEMU (`raspi3b`). Nothing here has run on a real machine yet.

kaffeine aims to be the AROS that runs classic Amiga software as it is. Most
68k applications use the system and touch the hardware little or not at all:
`m68kemu.library` serves them with its own small set of chip registers. A
demo, a game or a loader such as JST or WHDLoad takes the whole machine: it
turns the system off, writes its own copper list, moves bitplane pointers
while the beam runs and counts on the blitter finishing at the right clock.
Such a program needs chips that behave as one machine in the program's own
time.

[`chipset.library`](../../workbench/libs/chipset/README.md) supplies them. It
wraps [Rigel](https://github.com/JJDSNT/rigel), an emulator of the OCS and ECS
chipset, behind the interface `m68kemu.library` defines in
[CHIPSET.md](../../rom/m68kemu/CHIPSET.md). Rigel and the library are the work
of Jaime Dias: Rigel is his emulator, and the library comes from his
[aros-jst-chipset](https://github.com/JJDSNT/aros-jst-chipset) project, which
first put Rigel under `m68kemu.library`. kaffeine builds them with the rest of
the system.

## How a program gets them

A program is started for these chips; nothing changes for the others.

```
ChipsetRun WINDOW SOUND C:JST Demo.slave
```

`ChipsetRun` sets `M68KEMU_CHIPSET` for the program it starts, so
`m68kemu.library` opens `chipset.library`, lends it the low part of the
program's memory as Chip RAM and passes it every access to the CIA and custom
chip pages. The picture goes to a window on the default public screen and the
sound to `ahi.device`.

Choosing by hand is the first step. The aim is that the system notices a
program that takes the machine and gives it the chips by itself.

## What has been run

On AROS hosted on Linux x86_64, with the interpreter, through JST 7.3 and
without sound. One frame every half second was compared by eye with the same
program on a reference emulator; the table says how far each one was followed.

| Program | Followed |
| --- | --- |
| State of the Art (Spaceballs) | all scenes of the first 150 seconds |
| Eon (The Black Lotus) | the first 46 seconds |
| Voyage (Razor 1911) | the first 30 seconds |
| Techno Trance III (Bastards) | the first 30 seconds |
| Hardwired (Crionics and Silents) | the first 40 seconds |
| Software (WFMH) | the first 60 seconds |
| Terminator (Status OK), Synthesis (Underground) | the first 30 seconds |
| Prime 90 (Mirage) | up to its menu |
| Inside the Machine (Desire) | does not start: it fails in the same way with JST on the reference emulator, without AROS |
| Tell It To My Heart (Algotech) | not run: it wants 2 MB of Chip RAM |

The checks of the aros-jst-chipset project inside AROS pass with the library
built here.

### Programs started directly

An intro is often one executable that takes the machine by itself, with no
loader in front. Such a program counts on what a running Amiga has left in
the chips and in memory: a display and its Copper lists, the vertical blank
enabled, long frames, chip memory from the bottom, and a processor that
stands still while a blit has priority.
[CHIPSET.md](../../rom/m68kemu/CHIPSET.md) lists what `m68kemu.library` sets
up for it.

48 intros from Aminet for OCS and ECS were each started with
`ChipsetRun WINDOW` and left to run for 30 seconds, one picture every two
seconds looked at by eye:

- 44 show their picture. Three of them were compared with a reference
  emulator after a fault was corrected; the others were only looked at.
- One opens a screen of the system and does not take the machine. It runs
  without `ChipsetRun`.
- One waits for the right mouse button on a text that is not in the window.
- One shows a disordered picture. A reference emulator with Kickstart 1.3
  shows a text that scrolls across the whole width there: the fault is on
  this side and is not corrected yet.
- One does not start: it is a file that the reference refuses as well.

36 larger demos from Aminet for OCS and ECS, each one executable as well,
were run for 40 seconds and looked at in the same way. No reference was run
for them, so "shows" means that the picture looks like a demo, not that it
is right:

- 30 show their pictures.
- Two more do when they find what they ask for: one a library from its own
  archive in `LIBS:`, the other a disk by the name `DF0:`.
- One shows a picture that is sheared sideways.
- One stays black. It moves and sizes a window of the Shell, which these
  runs do not have.
- One has its Copper list and bitplanes above the first megabyte of Chip
  RAM, and the chips are given one megabyte.
- One expects to start in user mode and goes to supervisor mode by itself.
  `m68kemu.library` runs a program in supervisor mode, and the demo stops
  after 15 seconds.

24 free games from Aminet were tried in the same way, 40 seconds each with
a key and a mouse click sent to them, and looked at by eye. No reference
was run for them, so "shows" means that the picture looks like the game,
not that it is right:

- 20 show their title or the game: 19 with `ChipsetRun`, and one without
  it, as it opens a screen of the system. Six of them were seen to go from
  the title, or from a text on a screen of the system, into the game with
  the fire button. One of the 20 builds a View of its own with
  graphics.library, and needs the font that it brings in `FONTS:`.
- One draws on a screen of the system and stays black there: its palette
  is in a user Copper list, and those have no effect on the screen yet.
- One draws on a screen of the system and was not taken past its first
  picture.
- One builds a View of its own and stays black: it goes on only where
  Exec's base says that the display has 60 frames a second, and these chips
  are PAL. In a test without that check it shows its title.
- One asks for libraries of its own that were not installed.

Two of the games, one in each of the first two lines, start their work in a
process of their own and let their first one return. `ChipsetRun` stays with
such a program until its last process has ended.

### AArch64

On 2 January 2027 `m68kemu.library`, `chipset.library` and `ChipsetRun` were
built for raspi-aarch64 with GCC 10.5.0, together with the kernel, the boot
package and a Workbench from the same source. That system was started in QEMU as
a Raspberry Pi 3 (`-M raspi3b`) and `ChipsetRun` ran small 68k programs on the
interpreter, without sound:

- Programs that use the Copper, the blitter, a blitter interrupt, a vertical
  blank server with `Wait()`, the low memory, `SetSR()` and the cache
  instructions returned the results they should.
- One did not: a program that counts the chips' frames during a `Delay()` of one
  second counted 21 instead of about 50. The chips made only about 14 frames a
  second in this emulated machine, which would explain it, but the cause was not
  looked into.
- A program that changes the background colour with the Copper every sixteen
  lines and shows one bitplane in front of it had the right picture in the
  window: 720 by 512 pixels of a screenshot were compared with the picture
  worked out from the program, and none was different. It was not compared with
  a run on x86_64.

QEMU translated every instruction there: 999 frames, 20 seconds of the chips'
time, took 73 seconds. That says nothing about the speed of a real machine.

## What is not there yet

- **The JIT.** A program with these chips runs on the interpreter; the engine
  is refused for it.
- **Demos and games on AArch64.** Only the test programs above have run there,
  in an emulated machine and without sound. How fast the chips are on a real
  Raspberry Pi has not been measured.
- **Sound.** Paula plays through AHI, but these runs were made without sound
  and nobody has listened to them.
- **WHDLoad itself.** The programs above were started with JST, which loads
  WHDLoad slaves. A slave that wants a Kickstart image has not been tried.
- **More than 1 MB of Chip RAM**, **AGA**, **NTSC**.
- **Input.** The program has the keyboard, a mouse in port 0 and a joystick
  in port 1 that is made of keys (the cursor keys and the right Alt key, or
  the numeric pad), and a test program reads each of them. A real joystick
  or pad, a second joystick and a pointer held in the window are not there.
- **Choosing by itself.** A program is started with `ChipsetRun`.

## Rigel and its corrections

Running these programs showed faults in Rigel. Each one was isolated with a
test of its own and corrected, and the corrections went back to Rigel's
author as pull requests. The thirteen made so far are merged, so kaffeine
builds a commit of Rigel's own `main`; a later correction is kept on a fork
until it is merged too. The [library's README](../../workbench/libs/chipset/README.md#rigel)
lists them.

Jaime Dias reviewed each of them, pointed out that BRDSPRT belongs to AGA
before the display window correction was sent, and agreed in
[issue 4](https://github.com/JJDSNT/rigel/issues/4) on how the window should
be modelled. His reviews also found cases the corrections did not cover.
Five are answered and merged: a SKIP right at the position it compares
with, one half of a bitplane pointer written after the last fetch of its
line, the memory the frame of the whole raster costs a host that does not
use it, DIWHIGH read differently by Rigel's two pictures, and a sprite in
the frame of the whole raster on a line without bitplanes of a high
resolution frame. One is open as follow-up work: the lines on which Agnus
fetches bitplanes, which do not follow the display window the way the
picture does.

Two more came from the intros above: the long frame bit, which a display
without interlace keeps and a program may wait on, and the count of words
Agnus fetches in low resolution when DDFSTOP falls inside a fetch unit.

## Credits

The custom chips are [Rigel](https://github.com/JJDSNT/rigel), written by
Jaime Dias, and `chipset.library` and `ChipsetRun` come from his
[aros-jst-chipset](https://github.com/JJDSNT/aros-jst-chipset); both are under
the MIT license. What kaffeine adds is the interface in `m68kemu.library`, the
build with the system and the corrections above, which are his to keep in
Rigel.
