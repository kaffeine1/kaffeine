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

[docs/kaffeine/custom-chips.md](../../../docs/kaffeine/custom-chips.md) says
what has been run with it and what has not.

## Where the code comes from

| Part | Source | License |
| --- | --- | --- |
| `src`, `native`, `include` | [aros-jst-chipset](https://github.com/JJDSNT/aros-jst-chipset) at `8a05edc`, with the changes below | MIT, [LICENSE](LICENSE) |
| The chips | [Rigel](https://github.com/JJDSNT/rigel), fetched when the library is built | MIT, in its archive |

Changes to aros-jst-chipset in this copy:

- The library answers m68kemu's own interface, so it needs no private copy of
  `m68kemu.library` and none of that project's patches to it.
- The frame receivers are a function of the library.
- The picture is the whole visible raster with its borders, in one size.
- `mmakefile.src` builds it as part of the system, not as contributed software.

That project's host tests, its checks inside AROS and its demo scripts are not
copied here.

## Rigel

`deps/rigel.rev` is the revision and `deps/rigel.url` the repository it comes
from. AROS's build takes the archive `<revision>.tar.gz` from its ports
sources directory if it is there and downloads it otherwise.
`deps/rigel-sources.mk` lists the files that are compiled.

The pinned revision is Rigel's `main` with these corrections on top. Each one
leaves the pin when it is merged there.

| Correction | Where it stands upstream |
| --- | --- |
| The copper takes its slot before the blitter | [pull request 1](https://github.com/JJDSNT/rigel/pull/1) |
| The first pixel of a blitter line is written where BLTDPT points | [pull request 2](https://github.com/JJDSNT/rigel/pull/2) |
| The inclusive fill keeps the edge that ends a span | [pull request 3](https://github.com/JJDSNT/rigel/pull/3) |
| The copper reads one word in a bus cycle, every second clock | not sent yet |
| A bitplane pointer written during its line takes effect at once | not sent yet |
| The display window line by line, and a frame of the whole raster | a trial, discussed in [issue 4](https://github.com/JJDSNT/rigel/issues/4) |

## Building

```
make workbench-libs-chipset
```

It is part of `workbench-libs` on x86_64, the only processor it has been built
and run on.

## Bringing in a newer revision

Copy `src`, `native` (without `client.c`) and `include` from the adapter's
tree, and `rigel.rev`, `rigel.url` and `rigel-sources.mk` from its `deps`.
Check `rigel-sources.mk` against the pinned Rigel's own `CMakeLists.txt` when
the pin moves.
