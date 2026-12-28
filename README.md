# Kaffeine: a 68k JIT engine for AROS

Michele Dipace ([@kaffeine1](https://github.com/kaffeine1)) originally
developed the 68k-to-AArch64 JIT translator for Kaffeine's earlier
`kaffeine.library` ([original integration commit](https://github.com/kaffeine1/kaffeine/commit/9f9868df8522d0b1c09ac2547d89043da0434284)).
He adapted that translator for AROS as `m68kjit.library`, merged into AROS
mainline on 24 November 2026 in [PR #2360](https://github.com/aros-development-team/AROS/pull/2360)
([merge commit](https://github.com/aros-development-team/AROS/commit/6dd961775f6dbd26ba2e3ef599208953160a0b62)).

AROS's `m68kemu.library` owns 68k compatibility and keeps Moira as the
default interpreter. The [optional engine interface](https://github.com/aros-development-team/AROS/pull/2359)
loads [m68kjit.library](workbench/libs/m68kjit/README.md) when selected through
`M68KEMU_CPU`. AROS ships code generators for AArch64, x86-64 and RISC-V 64.
This repository keeps the historical `kaffeine-jit68` name for its
[standalone engine source and host checks](experimental/kaffeine-jit68/README.md).
See the [technical case study](docs/kaffeine/jit-case-study.md) for the
architecture and validation, and [Licenses and provenance](docs/kaffeine/LICENSING.md#kaffeine-jit-provenance)
for attribution and contribution guidance.

**ARM64 is the first host used for the application demonstrations. The 68k is the guest.** A JIT for PowerPC code,
`kaffeine-ppc.library`, is a separate future goal that depends on whether it
proves feasible; nothing of it exists.

The [community preview](https://github.com/kaffeine1/kaffeine/releases/tag/preview-arm64-001)
and most application demonstrations below use the earlier
`kaffeine.library`. Each result names the library, backend and sources it
used. See the [transition record](docs/kaffeine/TRANSITION.md) for the
relationship between the legacy previews and the AROS mainline work.

Read the [project manifesto](docs/kaffeine/MANIFESTO.md)
([original Italian](docs/kaffeine/MANIFESTO.it.md)) for the vision,
architectural boundaries and observable milestones.

## Try the community preview

The first [AROS ARM64 / QEMU tester preview](https://github.com/kaffeine1/kaffeine/releases/tag/preview-arm64-001)
is available as an experimental pilot. It includes a clean matched system,
Kaffeine's 68k JIT and Moira, an original save/reopen test, matching sources
and license notices. Download the ZIP and checksum, extract it, and follow
the included README. Python and QEMU are installed separately.

Actual guest testing covers **macOS ARM64 with QEMU 11.0.0** and a
1024×768×24 desktop. Linux/Windows have offline launcher CI coverage;
their guest boots and physical Raspberry Pi hardware need separate testing.
See the [launch, application import and local report guide](tools/kaffeine-preview/README.md)
and submit findings through the [community test form](https://github.com/kaffeine1/kaffeine/issues/new/choose).
The goal remains AROS mainline integration; this is a matched preview,
not a native installer for arbitrary AROS systems. It carries the legacy
`kaffeine.library`, not `m68kemu.library` of AROS mainline.

<!-- patreon-support:start -->
## Support development

If you would like to support my work on Kaffeine, you can
[join my Patreon](https://www.patreon.com/c/kaffeine1). Contributions are
voluntary; no subscription is required to use this software. They help me
dedicate time to development, testing and documentation. Kaffeine remains
open source, and its code and documentation are public for everyone. This
supports my development work; AROS and the other upstream components,
including the original `m68kemu.library`, retain their respective authors
and licenses.

If you prefer a one-time contribution, you can [support my work on Ko-fi](https://ko-fi.com/kaffeine1).
<!-- patreon-support:end -->

## Current implementation

The active compatibility library and optional JIT are the AROS versions in
[`rom/m68kemu`](rom/m68kemu/README.md) and
[`workbench/libs/m68kjit`](workbench/libs/m68kjit/README.md).
The [transition record](docs/kaffeine/TRANSITION.md) lists the imported
AROS changes and distinguishes them from earlier application results.

Each entry in this section names what it ran on. Unless it says otherwise,
that is the legacy library, `kaffeine.library` from `rom/kaffeine`. The
IBrowse check used a local development build of it that is not published,
and the Amigram check a locally patched AROS `m68kemu.library`.

In the legacy library, an [experimental Kaffeine JIT backend](docs/kaffeine/jit-backend.md)
is selectable on standalone AROS AArch64 with `Set KAFFEINE_CPU jit`.
`m68kemu.library` of AROS mainline does not read that variable.

The current bridge runs 68k HUNK programs inside AROS AArch64 using Moira by default
as the CPU interpreter. Supported library calls reach native AROS services;
targeted graphics and system tests cover AROS windows, owned and public
screens (including 8-bit `LUT8` indexed screens on the Raspberry Pi
framebuffer driver), fonts, layers, regions, bitmaps, menus, gadgets,
cooperative guest child tasks (`AddTask`/`RemTask`), DOS packets and handler
ports, `ExAll`/`ExAllEnd`, and Workbench application objects. CLI programs,
the bzip2 1.0.8 self-test and the IJG JPEG library 9f self-test (`cjpeg`,
`djpeg`, `jpegtran`) run in QEMU. A standalone AArch64 translation probe runs
both on the host and inside native AROS AArch64 (`jit_probe`) as a step
toward the Kaffeine JIT, separate from the production AROS execution path.

The original 68k Personal Paint 7.2.1.0 opens from an icon on the native
AROS desktop in QEMU. The recorded session starts on a 24-bit Workbench,
selects a 1024×768, 256-color canvas inside Personal Paint, draws with
rectangles, circles and text, saves an IFF/ILBM image and returns to the
desktop. The decoded file matches the visible canvas pixel for pixel.
Icon launch uses the standard `CLI` tooltype and CPU blitting; the CPU
backend is Moira. Later JIT checks below cover loading 1024×768 images;
broader application compatibility remains open. A separate native ARM64 regression now
starts an original 68k TOOL through Workbench without the `CLI` tooltype,
using typed `WBStartup` arguments and the Kaffeine JIT. This development
change is not included in community preview 001.

Separate [JIT checks](docs/kaffeine/jit-backend.md#validation) open the same
68k editor from Shell and `Run`, draw and exit normally. A 320×200,
256-color drawing was saved, modified and reloaded with the JIT; the
decoded saved image and restored canvas match pixel for pixel. Saving a
1024×768 IFF now also loads, saves and reopens through Shell and `Run` in
QEMU, with normal exits and all decoded saved pixels unchanged. A palette
PNG of the same size loads in both modes with matching visible pixels.
Menu loading and physical application behavior remain unverified. The
published Personal Paint video uses Moira.

PPC guests, RISC-V hosting, a general hybrid CPU backend and multicore
execution are future work. The manifesto does not claim them as implemented.

## Personal Paint demonstration, 28 October 2026

[![Original Personal Paint 68k running on AROS ARM64, with a drawing made in the application](docs/kaffeine/media/personal-paint-2026-10-28/drawing.png)](docs/kaffeine/personal-paint-demo.md)

**[Watch the video (MP4, 3:41)](docs/kaffeine/media/personal-paint-2026-10-28/personal-paint-68k-aros-arm64.mp4)**
or see the [screenshots, saved drawing, setup and verified limits](docs/kaffeine/personal-paint-demo.md).

The capture starts directly in AROS and shows icon launch, drawing, saving
and return to the desktop. It contains only the guest display; idle waits
are shortened and drawing remains at its original speed. This is an AROS
ARM64/QEMU compatibility demonstration using Moira, rather than a JIT or
physical hardware benchmark.

## TurboText with the Kaffeine JIT, 31 October 2026

The original 68k TurboText 2.0 edits, saves, closes and reopens a text document
on AROS ARM64 with the Kaffeine JIT and a 24-bit Workbench. The saved bytes
were checked after shutdown, and both original `WAIT` invocations returned 0.
See the [framebuffer captures, hashes and checked scope](docs/kaffeine/media/turbotext-2026-10-31/README.md).
Broader editor features and indexed-color composition remain separate checks.

[![Original TurboText 68k displaying its saved document with the Kaffeine JIT backend message](docs/kaffeine/media/turbotext-2026-10-31/jit-reopened.png)](docs/kaffeine/turbotext-jit-demo.md)

**[Watch the JIT video (MP4, 2:18)](docs/kaffeine/media/turbotext-2026-10-31/turbotext-68k-kaffeine-jit-aros-arm64.mp4)**
or read the [launch method, same-session JIT counters and exact saved-file checks](docs/kaffeine/turbotext-jit-demo.md).
This recording uses native AROS Execute with TurboText's `WAIT` option.

## AmiPixelShop with the Kaffeine JIT, 2 November 2026

AmiPixelShop 0.6.1, built for a Motorola 68020 without an FPU, draws, saves,
reopens and edits a two-layer project on AROS ARM64 with the Kaffeine JIT.
The recording starts on a 24-bit AROS desktop and uses two native CLI
project icons. Both application invocations return 0; saved layers and
captured canvases were checked after shutdown.

[![AmiPixelShop 68k displaying its reopened and resaved drawing on AROS ARM64 with the Kaffeine JIT backend message](docs/kaffeine/media/amipixelshop-jit-2026-11-02/amipixelshop-jit-preview.png)](docs/kaffeine/media/amipixelshop-jit-2026-11-02/README.md)

**[Watch the JIT video (MP4, 2:20)](docs/kaffeine/media/amipixelshop-jit-2026-11-02/amipixelshop-68k-kaffeine-jit-aros-arm64.mp4)**
or see the [launch method, same-session JIT counters and saved-project checks](docs/kaffeine/media/amipixelshop-jit-2026-11-02/README.md).

## IBrowse and Amigram checks, 14 November 2026

Two separate sets of QEMU checks on two different libraries. Neither uses
a network, and each was made with a build that differs from the published
code as stated below.

[![Original IBrowse 68k showing a second local test page reached by a typed address and Return, on a local development build of kaffeine.library with the Kaffeine JIT](docs/kaffeine/media/ibrowse-local-2026-11-14/second-page.png)](docs/kaffeine/media/ibrowse-local-2026-11-14/README.md)

The original 68k IBrowse 3.0a with the original 68k MUI 3.8 opens a local
page, takes a typed address, loads a second local file on Return and, in a
separate execution, quits normally with return code 0. These executions
used a local development build of `kaffeine.library` with guest task
scheduling changes that are not published here. There is no network
access, web site, `Run` start or physical hardware in this check. See the
[frames, setup and limits](docs/kaffeine/media/ibrowse-local-2026-11-14/README.md).

[![Amigram 0.1 showing its built-in sample screen, fixed sample chats and not a session, on AROS ARM64 with a locally patched AROS m68kemu.library](docs/kaffeine/media/amigram-m68kemu-2026-11-14/amigram-run.png)](docs/kaffeine/media/amigram-m68kemu-2026-11-14/README.md)

[Amigram](https://github.com/kaffeine1/telegram-amiga) 0.1, started with
`--gui-test`, shows its built-in sample screen and exits normally from the
Shell and from `Run`. Every chat, name and message in the picture, the
`Connected - DC4` line and the sentence about a 68030 are fixed sample text
compiled into the program: no account, login, network or message was
involved, and it is not a performance result. This check ran on a locally
patched AROS `m68kemu.library` with Moira: AROS master plus five changes of
mine that are not submitted upstream yet. It did not use
`kaffeine.library`. See the
[frames, setup and limits](docs/kaffeine/media/amigram-m68kemu-2026-11-14/README.md).

## Documentation and tests

- [Community preview download, portable launcher and local test reports](tools/kaffeine-preview/README.md).
- [Upstream m68kemu comparison and contribution candidates](docs/kaffeine/upstream-pr1905-comparison.md).
- [Patches for `m68kemu.library`: HUNK and 68k library loading, and the lifetime of a child's seglist copy, with host regression results](docs/kaffeine/hunk-host/README.md). The original bundle is historical. AROS merged the loader changes in [PR #2342](https://github.com/aros-development-team/AROS/pull/2342).
- [Personal Paint demonstration and downloadable media](docs/kaffeine/personal-paint-demo.md).
- [TurboText 68k demonstration with the Kaffeine JIT](docs/kaffeine/turbotext-jit-demo.md).
- [AmiPixelShop 68k demonstration with the Kaffeine JIT](docs/kaffeine/media/amipixelshop-jit-2026-11-02/README.md).
- [IBrowse 68k local pages and normal Quit on a local development build](docs/kaffeine/media/ibrowse-local-2026-11-14/README.md).
- [Amigram 0.1 sample screen on a locally patched AROS m68kemu.library](docs/kaffeine/media/amigram-m68kemu-2026-11-14/README.md).
- [Current behavior, architecture and verified limits](README.KAFFEINE.md) and the [status of the transition to `m68kemu.library`](docs/kaffeine/TRANSITION.md).
- [AROS compatibility host regressions](developer/debug/test/m68kemu_host/regressions/README.md) and [JIT host checks](developer/debug/test/m68kjit_host/README.md).
- [Legacy Kaffeine host tests](developer/debug/test/kaffeine_host/README.md).
- [Bounded native backfill hooks](docs/kaffeine/native-backfill.md).
- [Tracked window refresh](docs/kaffeine/window-refresh.md) and [typed keyboard mapping](docs/kaffeine/keymap.md).
- [Standalone AROS AArch64 JIT probe](developer/debug/test/kaffeine_native/README.md).
- [AROS target programs and QEMU runner](developer/debug/test/kaffeine_target/README.md).
- [Legacy library implementation](rom/kaffeine/README.md), [internals reference](rom/kaffeine/INTERNALS.md) and [CPU backend contract](rom/kaffeine/BACKENDS.md).
- [Licenses and provenance](docs/kaffeine/LICENSING.md).

The project builds on AROS and its `m68kemu.library`. Most published results
were made with the legacy `kaffeine.library` in `rom/kaffeine`. AROS
mainline now includes `m68kjit.library` as a separate optional engine.
The [custom chips](docs/kaffeine/custom-chips.md) for programs that take the
whole machine are [Rigel](https://github.com/JJDSNT/rigel) and the library of
[aros-jst-chipset](https://github.com/JJDSNT/aros-jst-chipset), both by Jaime
Dias. Emu68 remains a design reference. Application software retains its own
licenses.

## Upstream AROS documentation

The content below comes from the upstream AROS repository. References to
nightlies and CI services describe the upstream project.

---

[![AROS Logo](http://aros.org/images/toplogo.png?v=1.0)](http://developers.aros.org)
# AROS Git Repository [![Codacy Badge](https://app.codacy.com/project/badge/Grade/8dd5a86f87064c14ba75f291c045e788)](https://app.codacy.com/gh/aros-development-team/AROS/dashboard)

> This is the main repository for active development of the AROS Operating System.
> The repository contains the main Operating System components, SDK and Build System.


## Nightly Test Builds


* Builds are scheduled to run starting at 00:00 UTC. LLVM builds generally start 2hrs later.
* The builds are made using the scripts/azure-pipelines.yml file. Further details can be found in that file.
* GCC 6.5.0 builds are configured using default toolchain settings. Newer GCC builds may also use newer versions of binutils.
* The main AROS target and distfiles are built for each arch.
* The builds are downloadable via http://www.aros.org/nightly1.html [![Download AROS Research Operating System](https://img.shields.io/sourceforge/dt/aros.svg)](http://www.aros.org/nightly1.html).

<table>
  <tr>
    <td style="text-align:center">BUILD Arch</td>
    <td colspan=9 style="text-align:center"><em>Status</em></td>
  </tr>
  <tr>
    <td rowspan=2 style="text-align:center"><code>Toolchain</code></td>
    <td colspan=6 style="text-align:center">GNU</td>
    <td colspan=3 style="text-align:center">LLVM</td>
  </tr>
  <tr>
    <td style="text-align:center">6.5.0</td>
    <td style="text-align:center">9.5.0</td>
    <td style="text-align:center">10.5.0</td>
    <td style="text-align:center">13.5.0</td>
    <td style="text-align:center">15.2.0</td>
    <td style="text-align:center">16.2.0</td>
    <td style="text-align:center">11.0.0</td>
    <td style="text-align:center">20.1.0</td>
    <td style="text-align:center">23.1.0</td>
  </tr>
  <tr>
    <td>amiga-m68k</td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=14&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-amiga-m68k?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>pc-i386</td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=16&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-pc-i386?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>pc-x86_64</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=17&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-pc-x86_64?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=40&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-pc-x86_64-llvm?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>pc-x86_64-smp</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=15&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-pc-x86_64-smp?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=42&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-pc-x86_64-smp-llvm?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>raspi-armhf</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=19&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-raspi-armhf?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=43&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-raspi-armhf-llvm?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>raspi-aarch64</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=44&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-raspi-aarch64-llvm?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>raspi-aarch64-smp</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=47&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-raspi-aarch64-smp-llvm?branchName=master"></a>
    </td>
  </tr>
  <tr>
    <td>sam440-ppc</td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=20&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-sam440-ppc?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>sbi-riscv64</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=45&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-sbi-riscv64?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=46&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-sbi-riscv64-llvm?branchName=master"></a>
    </td>
  </tr>
    <tr>
    <td>sbi-riscv64-smp</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=48&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-sbi-riscv64-smp?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>linux-i386</td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=21&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-linux-i386?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=41&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-linux-i386-llvm?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>linux-x86_64</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=18&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-linux-x86_64-gnu?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=26&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-linux-x86_64-llvm?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>linux-arm</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=29&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-linux-arm?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>linux-armhf</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=28&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-linux-armhf?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>darwin-i386</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=24&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-darwin-i386?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>darwin-x86_64</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=22&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-darwin-x86_64?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>darwin-ppc</td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=25&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-darwin-ppc?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>mingw32-i386</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=23&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-mingw32-i386?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
  <tr>
    <td>mingw32-x86_64</td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center">
      <a href="https://dev.azure.com/aros-development-team/AROS/_build/latest?definitionId=30&branchName=master"><img alt="Build Status" src="https://dev.azure.com/aros-development-team/AROS/_apis/build/status/aros-development-team.AROS-mingw32-x86_64?branchName=master"></a>
    </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
    <td style="text-align:center"> --- </td>
  </tr>
</table>

## Incorporated components

AROS contains a number of projects that have been donated to the codebase, you can find links to them here.


* [![AHI](https://github.com/aros-development-team/AROS/blob/master/images/Logos/AHI.png?raw=true)](../master/workbench/devs/AHI/README.md) - The de-facto standard retargetable audio system for AROS, AmigaOS, and MorphOS.

* [Poseidon](../master/rom/usb/README.md) - Modular USB host stack for Amiga-like systems.



## Contributing

Please see the [CONTRIBUTING.md](CONTRIBUTING.md) file for details on joining the GitHub organization, and guidelines on contributing to the AROS project.

## License

This project is licensed under the APL License - see the [LICENSE](LICENSE) file for details

## Acknowledgments

AROS contains parts built upon external components - see the [ACKNOWLEDGEMENTS](ACKNOWLEDGEMENTS) file for details

