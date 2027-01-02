# chipset.library

The custom chips of a classic Amiga for 68k programs that take the whole
machine: demos, games and their loaders. `m68kemu.library` runs the program's
68k code and asks this library for the chips through
[`<libraries/m68kemu_chips.h>`](../../../rom/m68kemu/m68kemu_chips.h); the
interface is described in [CHIPSET.md](../../../rom/m68kemu/CHIPSET.md).
`m68kemu.library` works without this library, and a program gets these chips
only when it is started for them.

`C:ChipsetRun` is the launcher:

```
ChipsetRun WINDOW SOUND FILE ARGS
```

It asks m68kemu for these chips and for the interpreter, runs `FILE`, shows
the picture in a window on the default public screen (`WINDOW`) and plays
Paula through `ahi.device` (`SOUND`). The template is
`WINDOW/S,SOUND/S,GIVETIME/S,MIDI/K,LIMIT/K/N,FILE/A,ARGS/F`.

It ends with the program. A program may start its work in a process of its own
and let its first one return: the window, the sound and the input then stay
until the last process of the program has ended, and the result is the one of
the first. `LIMIT`, the window's close gadget and, once the first process has
returned, Ctrl-C end the processes that are left. One that does not end within
five seconds, because it waits in a system call, is left behind without a
receiver, and ends when it uses the chips again. `LIMIT` is in emulated
seconds; when the chips stand still for that long after the first process has
returned, it counts real ones.

The program finds `FILE` as its command name, as if the Shell had started it.

While the window is active the program has the keyboard, a mouse in port 0
and a joystick in port 1. The mouse is the pointer's movement over the
window and its three buttons. The joystick is made of keys: the cursor keys,
or 8, 4, 6 and 2 of the numeric pad, for its directions, and the right Alt
key, or 0 of the numeric pad, for its button. Those keys reach the program's
keyboard as well. The pointer is not held in the window: a click outside it
makes another window active, and the keys and buttons are released for the
program.

[docs/kaffeine/custom-chips.md](../../../docs/kaffeine/custom-chips.md) says
what has been run with it and what has not.

## Where the code comes from

Both parts are the work of Jaime Dias.

| Part | Source | License |
| --- | --- | --- |
| `src`, `native`, `include` | [aros-jst-chipset](https://github.com/JJDSNT/aros-jst-chipset) at `8a05edc`, with the changes below | MIT, [LICENSE](LICENSE) |
| The chips | [Rigel](https://github.com/JJDSNT/rigel), fetched when the library is built | MIT, in its archive |

Changes to aros-jst-chipset in this copy:

- The library answers m68kemu's own interface, so it needs no private copy of
  `m68kemu.library` and none of that project's patches to it.
- The frame receivers are a function of the library.
- The library keeps a list of the programs that have its chips, so that
  `ChipsetRun` can tell when the last process of one has ended.
- The picture is the whole visible raster with its borders, in one size.
- `mmakefile.src` builds it as part of the system, not as contributed software.

That project's host tests, its checks inside AROS and its demo scripts are not
copied here.

## Rigel

`deps/rigel.rev` is the revision and `deps/rigel.url` the repository it comes
from. AROS's build takes the archive `<revision>.tar.gz` from its ports
sources directory if it is there and downloads it otherwise.
`deps/rigel-sources.mk` lists the files that are compiled.

The pinned revision is a commit of Rigel's own `main`. The repository in
`deps/rigel.url` is a fork that has it on its branch `kaffeine/integration`:
a correction that Rigel has not merged yet is kept on that branch, and listed
here, until it is merged.

Nothing is waiting now. These changes were found by running programs with
this library, or asked for in the reviews of the ones before, and are all in
Rigel's `main`:

| Change | Merged with |
| --- | --- |
| The copper takes its slot before the blitter | [pull request 1](https://github.com/JJDSNT/rigel/pull/1) |
| The first pixel of a blitter line is written where BLTDPT points | [pull request 2](https://github.com/JJDSNT/rigel/pull/2) |
| The inclusive fill keeps the edge that ends a span | [pull request 3](https://github.com/JJDSNT/rigel/pull/3) |
| The copper reads one word in a bus cycle, every second clock | [pull request 5](https://github.com/JJDSNT/rigel/pull/5) |
| A bitplane pointer written during its line takes effect at once | [pull request 6](https://github.com/JJDSNT/rigel/pull/6) |
| The display window line by line, and a frame of the whole raster | [pull request 7](https://github.com/JJDSNT/rigel/pull/7), after [issue 4](https://github.com/JJDSNT/rigel/issues/4) |
| One half of a bitplane pointer written after the last fetch of its line keeps the other | [pull request 8](https://github.com/JJDSNT/rigel/pull/8) |
| A SKIP compares the beam one copper cycle earlier | [pull request 9](https://github.com/JJDSNT/rigel/pull/9) |
| The frame of the whole raster can be left out of the build; this library keeps it | [pull request 10](https://github.com/JJDSNT/rigel/pull/10) |
| The frame's geometry takes DIWHIGH for the same writes as the picture | [pull request 11](https://github.com/JJDSNT/rigel/pull/11) |
| A line without bitplanes in a high resolution frame keeps its sprites in place in the frame of the whole raster | [pull request 12](https://github.com/JJDSNT/rigel/pull/12) |
| The long frame bit keeps its value without interlace, and VPOSW writes it | [pull request 13](https://github.com/JJDSNT/rigel/pull/13) |
| In low resolution the fetch unit that contains DDFSTOP is finished | [pull request 14](https://github.com/JJDSNT/rigel/pull/14) |

Rigel's author reviewed and merged them. His reviews name cases they do not
cover; pull requests 8 to 12 answer five of them, one is open there as
follow-up work, and [custom-chips.md](../../../docs/kaffeine/custom-chips.md#rigel-and-its-corrections)
names it.

## Building

```
make workbench-libs-chipset
```

It is part of `workbench-libs` on x86_64 and AArch64, the processors it has been
built and run on. On AArch64 that was one native system, AROS for the Raspberry
Pi in QEMU, with small test programs only;
[custom-chips.md](../../../docs/kaffeine/custom-chips.md#what-has-been-run) has
the details.

## Bringing in a newer revision

Copy `src`, `native` (without `client.c`) and `include` from the adapter's
tree, and `rigel.rev`, `rigel.url` and `rigel-sources.mk` from its `deps`.
Check `rigel-sources.mk` against the pinned Rigel's own `CMakeLists.txt` when
the pin moves.
