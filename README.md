<p align="center"><img src="assets/branding/a3do-logo.png" alt="a3DO" width="320"></p>

# a3DO

A 3DO Interactive Multiplayer emulator for phones, tablets and desktops
(Android application id `com.izzy2lost.a3do`). Its historical reference exposure is disclosed in
[core/docs/PROVENANCE.md](core/docs/PROVENANCE.md).

One C++ codebase builds for Android, macOS, Linux and Windows. There is no
per-platform front end: SDL provides the window, input, audio and GPU on every
target, and Dear ImGui draws the launcher and the in-game overlay.

> **Status: games run.** A real 3DO BIOS passes its power-on self test, CD media
> is mounted through XBUS/MADAM DMA, and the ARM, CEL, matrix and DSP paths run
> commercial titles. Compatibility is still in progress, but Road Rash and The
> Need for Speed both boot into correctly rendered gameplay. See
> [Roadmap](#roadmap) and the [Opera parity audit](core/docs/OPERA_AUDIT.md).

## Built-in BIOS

a3DO ships with [opera-boot](https://github.com/trapexit/opera-boot), an
open-source replacement for the retail 3DO boot ROM: it initialises the
machine, loads the operating system mastered on the game disc and hands over
to it. A user therefore needs only their games. A real BIOS is optional and can
be chosen in **Settings → System BIOS**, which can also switch back to the
built-in one. On Android the chosen file is copied into private app storage.

The complete opera-boot source is vendored in
[`third_party/opera-boot/`](third_party/opera-boot/) so it can be changed. It
is compiled with the 3DO DevKit's ARM SDT tools, which the normal build does
not need: the build embeds the checked-in
[`prebuilt/opera-boot.bin`](third_party/opera-boot/prebuilt/) (via
`cmake/embed_binary.cmake`). After changing the ROM's source, rebuild that
image with:

```sh
tools/build-opera-boot.sh /path/to/3do-devkit
```

and commit the source and the new image together. Set `-DA3DO_BUILTIN_BIOS=`
to embed a different image without replacing the file.

## High-resolution rendering

**Settings → System → Resolution** (also in the in-game menu) draws the CEL
engine's output at 2x to 6x the machine's 320x240. Polygons, rotated and
scaled sprites keep their true sub-pixel edges instead of stair-stepping on
the logical grid, and the frame comes out at 320 x scale wide. VRAM is still
drawn exactly as the hardware draws it, because games read it back; the finer
picture is a shadow of it (`core/core/hires.*`), so anything the CPU draws
itself, such as full-motion video, simply stays at native resolution. Native
is the default. Each step costs more drawing, so phones may want 2x or 3x.

## Portable mode

Create an empty portable.txt file in the same directory as executable.

## Why this exists as a separate core

Two reasons, and the second is the one with a deadline attached.

**It is written to be fast on a phone.** The widely-used 3DO cores descend from
a 1990s desktop emulator. Their CPU is a plain interpreter that re-decodes every
instruction on every execution, their graphics chip is scalar C, and they
present frames from inside the emulation thread — so a slow present stalls
emulation, and the machine appears to run slow when it is really being
throttled. This core decodes each instruction once and caches it, and never
presents from the emulation path at all.

**Its current architecture is project-owned and auditable.** The former
direct-port routines have been replaced with implementations structured around
public ARM/3DO documentation, patents and focused tests. The project is still
historically reference-exposed; replacing code does not make its development
history clean-room. [core/docs/PROVENANCE.md](core/docs/PROVENANCE.md) records both facts.

## Building

### Linux and Windows

```sh
cmake -S . -B build -DRETRO3DO_USE_SYSTEM_SDL=ON
cmake --build build -j
./build/retro3do
```

Run `./build/retro3do --demo` to boot the core's original hardware
demonstration ROM, which needs no BIOS or game.
The 1.7 KB bare-metal ARM ROM drives MADAM/VDLP video, DSPP audio and PBUS input
through the emulator's normal hardware paths. Its complete source and
reproducible build are in [`demo/`](demo/).

Drop `-DRETRO3DO_USE_SYSTEM_SDL=ON` to build the vendored SDL from source
instead, which is what the mobile targets do.

### Tests

```sh
./build/retro3do_tests
```

They run on the host, with no window and no device. A bug found on hardware gets
reproduced here before it gets fixed.

### Android

First run asks for one thing: the games folder. Everything else, including an
optional real BIOS, is in Settings.

```sh
cd android
./gradlew :app:bundleDebug -PBUILD_WITH_CMAKE=1
```

Gradle drives the same root `CMakeLists.txt` the desktop build uses; there is no
separate Android copy of the emulator.

On Android the app requests the fastest full-resolution panel mode up to
120 Hz and keeps SDL presentation vsynced to it. The 3DO itself remains at its
hardware-correct 50/60 Hz field rate; presentation refresh never changes game
or audio speed. A 60 Hz-only panel therefore remains at 60 Hz.

The Settings panel and in-game overlay offer optional 125% and 150% ARM boosts.
Only the emulated ARM instruction budget changes: video fields remain at 50/60
Hz, DSP output remains 44.1 kHz, and CD timing remains native. This can reduce
CPU-bound slowdown without fast-forwarding sound or FMV; it cannot raise a
frame rate deliberately capped by the game.

The Android Settings page can sign in to a registered RetroMedia account and
download one selected artwork piece per matched 3DO title (2D cover,
screenshot, thumbnail or title screen). Sessions are encrypted with the
Android Keystore; passwords are never written to the emulator settings. Media
is resized and cached in private app storage, then shown directly on library
cards. Downloads happen only when the user presses **Download Missing
Artwork**, and use that account's normal daily allowance/credit balance.

### macOS

```sh
macos/build-macos.sh          # universal a3DO.app
```

macOS-only, and deliberately so — a Linux cross-build can make something that
sideloads but never something submittable, and `actool` (the app icon) and
`codesign` exist nowhere else.

It has not been run: everything else in this repository is built and tested from
Linux. [docs/APPLE_BUILD.md](docs/APPLE_BUILD.md) is the handover — what is set
up, what to expect on the first real Xcode run, and how to sign and notarise.

### iOS

The iPhone and iPad application is **not here**. It is
[Clio](https://github.com/CrownParkComputing/Clio), its own repository and its
own application, written in Swift against the same core: this repository builds
the Android and desktop applications, Clio builds the iOS one, and both carry
`core/` as the same submodule pinned to the same commit.

That is not tidiness. Apple rejected the family under guideline 4.3 because the
apps were one workbench shipped several times with a different accent colour, so
the iOS app has to be a genuinely different application rather than this one
with a new icon — which means its own interface, its own repository, and no
shared UI code at all.

An iOS configure of *this* project fails on purpose, with a message naming Clio,
rather than stopping later on a missing `Info.plist` that reads like a corrupted
checkout.

## Layout

### On-screen controls

Android and desktop use the C++ `retro_touch_pad` controller also used by
Retro-Saturn and Retro-Dosbox, with a 3DO profile: D-pad, A/B/C, L/R and Stop/Play.
Open **Settings → On-screen controller → Edit Layout**, or **Menu → Edit Layout**
while playing. Drag a group to move it; tap it to adjust size, spacing, visibility
and opacity, switch between a D-pad and stick, or add individual buttons.
**Done** returns to the previous screen; Escape/Back closes the settings popup
first, then exits the editor.

Layouts are saved as `pad_layout_3do.json` beside `settings.cfg`, using the same
JSON format as the other apps. Older individual-button settings start with the
grouped 3DO layout. The first shared-pad build imported those buttons as extras;
those layouts are now backed up as `pad_layout_3do.json.legacy` and replaced
automatically. New shared-pad customisations are retained. **Reset Layout**
restores the grouped defaults. Connecting a physical controller hides the touch
pad without changing its enabled setting.

The shared overlay is kept in `src/ui/retro_touch_pad.{h,cpp}` (imported from
Retro-Dosbox revision `dac7fc2`); `src/ui/touch_pad.*` adapts it to the 3DO input
API and settings. Clio remains a separate iOS application.

### Source tree

```
core/           submodule: the 3DO itself, reached only through retro3do.h
src/app/        the front end's own non-UI parts: settings, paths, pad layout
src/platform/   SDL: window, events, presentation
src/ui/         Dear ImGui: launcher and overlay
tests/          host-side tests for what this repository owns
android/        Gradle shell around the shared CMake tree
macos/          the same, for the desktop bundle: plist, entitlements, script
assets/apple/   asset catalogue, compiled into the icon by actool
```

`core/` is [retro3do-core](https://github.com/CrownParkComputing/retro3do-core),
which used to be `src/core/` here. It moved out because a second application --
[Clio](https://github.com/CrownParkComputing/Clio), the iOS one -- needs the
same emulator, and a core that only builds inside one app gets copied into the
other and then the two drift apart.

### The boundary

This application reaches the core through **`retro3do.h` and nothing else**. It
is a plain C interface over an opaque handle, and the core's CMake target
exports only its `include/` directory, so a machine header cannot be included
from this side even by accident. That is deliberate: the other application is
written in Swift, and an interface only one of the two can consume is not an
interface.

What that means in practice:

- **The core owns the emulator thread and the pacing policy.** The application
  asks it to start, stop and pause; it does not own a thread of its own. The
  previous 3DO core stacked three independent frame-droppers on top of each
  other and reported itself healthy while dropping most of its frames -- one
  policy in one place is the fix, and two front ends each carrying a copy of it
  is how that fix would be lost.
- **The machine's tests live with the machine.** ARM60, the bus, MADAM, CLIO,
  VDLP, SPORT, the DSP, discs and CHD are checked in the core repository, along
  with a suite that drives `retro3do.h` exactly as an application does. What is
  tested here is what this repository owns.
- **Instruments go with the core too.** `gamecheck` and the Opera oracle read
  the machine's internals, which is what makes them useful and what no front end
  may do.
- If something in `core/` ever needs a platform header, it belongs in
  `src/platform/` instead. If the application needs something the core will not
  tell it, the answer is to add it to `retro3do.h` -- never to widen the include
  path.

### Checking the front end without a screen

The unit tests cannot tell you that frames are reaching the window, because a
front end is the one part of an emulator they cannot reach. This can:

```sh
SDL_VIDEODRIVER=offscreen SDL_AUDIODRIVER=dummy \
    ./retro3do --selftest 10 /path/to/bios.bin /path/to/disc.chd
```

It runs the whole application -- window, event pump, emulator thread,
presentation -- for ten seconds with nobody in front of it and reports frames
emulated, frames displayed, and how much of the last picture is content rather
than one flat colour. It exits non-zero if the machine emulated nothing or never
drew anything, so a build machine with no display can still tell a working
application from one that comes up blank.

## Roadmap

- [x] ARM60 CPU with a decoded-instruction cache
- [x] Memory map and big-endian bus
- [x] SDL application shell, ImGui launcher
- [x] Android and iOS build paths off one CMake tree
- [x] macOS bundle target, icons and signing set up (unrun: see docs/APPLE_BUILD.md)
- [x] CLIO — interrupts, timers, video counters
- [x] VDLP — display list to framebuffer
- [x] MADAM — the CEL engine: affine mapping, indexed and direct cels
- [x] DSP — instruction engine, DMA inputs and DAC output
- [x] Disc images: ISO, BIN, CUE, with sector layout detected not assumed
- [x] SPORT — page copy and fill; the ROM does not pass its self test without it
- [x] XBUS + MADAM DMA: animated startup and disc loading
- [x] Emulation on its own thread, with one pacing policy and a triple-buffered frame mailbox
- [x] Audio output path: lock-free ring, SDL sink
- [x] Controller: keyboard and gamepad through SDL
- [x] File browser, so the app is usable without a keyboard
- [x] Android scoped storage (SAF): the user grants folders, the app requests no storage permission
- [x] On-screen controls, movable, saved per device
- [x] Settings that survive a restart
- [x] Original built-in no-BIOS hardware demonstration ROM
- [x] Built-in open-source boot ROM (opera-boot), optional user BIOS
- [x] RetroMedia account artwork downloads and illustrated library cards (Android)
- [x] Scanline-timed VDLP updates
- [x] High-resolution CEL rendering, 2x to 6x
- [ ] Full MADAM CEL pause/status timing
- [ ] Remaining CD queries, CD audio and additional PBUS peripherals
- [ ] Save states

## Licence

Project-owned code is MIT licensed; see [LICENSE](LICENSE). The bundled
opera-boot ROM is GPL-2.0-only, with its complete source in
`third_party/opera-boot/`. Bundled components retain their own terms, collected in [core/docs/THIRD_PARTY.md](core/docs/THIRD_PARTY.md).
The distribution and historical reference-source notices in [NOTICE](NOTICE)
and [core/docs/PROVENANCE.md](core/docs/PROVENANCE.md) are part of the release record.
