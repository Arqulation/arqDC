# arqDC

arqDC is Arqulation's emulator for the Sega Dreamcast, the Sega NAOMI and NAOMI 2, and the Sammy
Atomiswave, written from scratch in C11. It is built as a libretro core, with a headless runner for the
checks, on the Arqulators submodule like the other Arqulators.

It is at the start. What there is:

- **The SH-4** (the SH7091): an interpreter of every instruction, written from Renesas's manuals, with
  the exceptions, the register banks, the FPU in single and double precision (rounded the same way on
  every host), FIPR, FTRV, FSCA and FSRRA by the chip's own method (bit for bit), the store queues, the
  cache and TLB controller's registers, and the on-chip modules the BIOS uses first: the bus state
  controller with its refresh timer and port A, the clocks, the interrupt controller and the timer unit.
  The operand cache's RAM is in; the MMU's translation, the caches as caches and DMA transfers are not
  yet.
- **A machine around it**: the boot ROM, the flash and the main RAM; Holly's system block (its interrupt
  controller and registers), the PowerVR2's registers with the video timing (SPG) and the video RAM; the
  ch2 DMA; the tile accelerator, building the object lists and the polygons' parameters in video RAM; and
  a software renderer, the PowerVR2's tiles drawn on the CPU (depth and sorting, modifier volumes, every
  texture format but palette VQ, blending, fog, the scaler); the AICA's registers, clock and sound RAM,
  its ARM7DI (Arqulators' ARM core) with the timers and interrupts; the Maple bus with a standard
  controller on each port the frontend asks for; and the GD-ROM drive with its packet commands and the
  GD-DMA. The BIOS sets everything up, starts its sound driver on the ARM, reads the controllers, draws
  its boot logo and menus, and boots a disc: it checks it, loads its program and runs it. The flash's
  writes aren't in yet, so the BIOS asks for the date at every boot. The AICA's sound is next.
- **Disc images** (`src/disc/`): `.gdi` and DiscJuggler's `.cdi` (in a `.zip` too), GD-ROM and CD
  `.chd`, the CD images Arqulators' disc library reads (`.cue`, `.iso`, `.ccd`, `.mds`, `.ecm`), and
  `.m3u` for several discs, changed through the frontend's disk control.
- **The libretro core**, which loads and runs that machine with the disc it is given (or none) and the
  RetroPads as controllers and shows its framebuffer (no sound yet); **dcrun**, which runs it headless,
  says where the CPU got to, can save the framebuffer, press buttons and show the drive's packets; and
  **gdinfo**, which shows what the drive reads from an image.

`docs/PLAN.md` is the plan: what comes next and in what order. `docs/OPEN.md` lists the questions the
manuals leave open and what was chosen for each.

## Building

```sh
git submodule update --init
cmake -S . -B build
cmake --build build
```

This builds `arq_dc_libretro.so`, `dcrun`, `gdinfo`, the SH-4's tests `sh4test`, `sh4sst` and
`fscatest`, Holly's `hollytest`, the renderer's `coretest`, the AICA's `aicatest`, Maple's `mapletest`,
the drive's `gdromtest` and the image reader's `gdimagetest`. `ctest` in the build folder runs
`sh4test`, `hollytest`, `coretest`, `aicatest`, `mapletest`, `gdromtest` and `gdimagetest`; `sh4sst` too
when CMake was given `-DARQ_DC_SST=<folder>` with the SingleStepTests SH-4 set, and `fscatest` when
given `-DARQ_DC_FSCA=<file>` with a console's table of FSCA's sines (`tests/README.md` says where
each comes from).

## The BIOS

The core reads `dc/dc_boot.bin` (the Dreamcast's 2 MB boot ROM, needed) and `dc/dc_flash.bin` (its
128 KB flash, optional) from the frontend's system folder. dcrun reads the same two files from the folder
it is given:

```sh
build/dcrun --bios <folder> --frames 60 --trace 100 --shot picture.ppm
build/dcrun --bios <folder> --disc <image> --frames 1500 --packets --press right@620 --press a@730
build/gdinfo <image> --sector 45150
```

A frame is a field of the video timing the BIOS sets (50 or 60 a second). `--disc` puts an image in the
drive, `--packets` shows each packet command the drive takes, `--press button@frame` holds a button
for 6 frames (the BIOS's date screen wants the cursor moved to its Select and A), and `--clock now`
sets the AICA's clock to the host's time.

## Licenses

arqDC is GPL-2.0-or-later (`LICENSE`). No other emulator's code is in it: Flycast is read for notes
(`docs/notes/flycast.md`), and the code is written from the manuals and those notes. The PowerVR2 (its
registers, the tile accelerator and the renderer) follows Sega's "Dreamcast/Dev.Box System
Architecture" manual (segaretro.org), and the GD-ROM drive Sega's "GD-ROM Protocol SPI (Sega Packet
Interface) Specifications" (segaretro.org). Where Sega's own manuals aren't to hand (Holly's system
block), it is written from KallistiOS's drivers
(BSD-3-Clause) and the community's register notes, with Flycast and MAME read as places to look; the
AICA from Sega's AICA manual (`tests/README.md`) and KallistiOS's sound drivers. The one exception is
`src/sh4/sh4fipr.h`, the values of FIPR, FTRV, FSCA and FSRRA, which follows Stefanos Kornilios Mitsis
Poiitidis's bit-exact models of the chip (`sh4_fpu_approx.h`, https://gist.github.com/skmp/4bd7b38149fc455978b5104201573236) and is MIT,
under their notice (in the file). The Arqulators submodule is
GPL-2.0-or-later, with the licenses of its own third-party parts in its `LICENSES` folder. The
SingleStepTests set the tests use is MIT and is not part of this repository.
