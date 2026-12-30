# arqDC: the plan

arqDC is Arqulation's emulator for the Sega Dreamcast, the Sammy Atomiswave, the Sega NAOMI and the
NAOMI 2. Like the other Arqulators it is GPL-2.0-or-later, built with the Arqulators submodule, and
ships as a libretro core, a standalone app (Arqulators' `app/`) and a headless runner for the checks.
This file is the plan for what it is based on and the order it is built in.

## What it is based on

| Candidate | License | What it has | Fit |
| --- | --- | --- | --- |
| Flycast (flyinghead/flycast) | GPL-2.0; its own files GPL-2.0-or-later, the NAOMI boards' code from MAME BSD-3-Clause and LGPL-2.1+ | All four systems (and System SP); SH-4 interpreter and recompilers for AArch64 and x86-64; GLES, GL4 and Vulkan renderers; the AICA with its ARM7 and DSP; GD-ROM, CHD, GDI, CDI; NAOMI M1, M2, M4 and GD-ROM boards, Atomiswave carts, JVS; the only open implementation of NAOMI 2's Elan | GPL-2.0, but chosen against: a place to look |
| MAME | GPL-2.0-or-later; the Dreamcast and NAOMI files BSD-3-Clause or LGPL-2.1+ | The machines and the board encryption Flycast's comes from | Slow, software PowerVR, NAOMI 2's 3D not emulated: a place to look, not a base |
| lxdream | GPL-2.0 | Dreamcast only, x86 recompiler only | Unmaintained since 2014 |
| Deecy | MIT | Dreamcast only, in Zig, x86-64 recompiler only, WebGPU renderer | Experimental, no arcade boards, no ARM recompiler |
| Redream (its open years), WashingtonDC | GPL-3.0 | | Can't join GPL-2.0-or-later |
| From scratch | ours | Hitachi's SH-4 manuals are public; Sega's hardware documents are not, nothing at all describes the Elan, and the cartridge encryption is known only from MAME | **Chosen.** More work; the Elan is the risk |

**Decision (the maintainer, 7 December 2026): written from scratch, in C11, taking notes from Flycast.** Flycast
is not copied, blindly or otherwise: it is read for what the hardware does where the manuals are silent,
what the BIOS and games need, and where it takes shortcuts, and that goes into `docs/notes/flycast.md` in
our own words. The code is written from the manuals and those notes, and no other emulator's code is
copied or translated. The sources, in the order `docs/STRUCTURE.md` gives them:

1. The manufacturers' manuals: Renesas's SH-4 Software Manual and SH7750 Group Hardware Manual (both
   public), and Sega's own hardware documents where we have them.
2. Hardware test results: homebrew tests run on consoles with published results, and the
   SingleStepTests SH-4 set for regressions (it was made from Reicast's interpreter, so a failure there
   is a place to look, not a verdict).
3. Register and protocol notes where no manual is public (Holly, the PowerVR2, the AICA, the GD-ROM's
   commands, Maple, JVS): KallistiOS's drivers (BSD-3-Clause) and the community's notes.

Flycast's notes, and MAME's, Redream's and the others' where they help, show where to look; they are not
evidence of the hardware. Where they disagree with each other or with a manual, the maintainer decides
(`docs/OPEN.md`). Arqulators' shared code is still used where it fits:
`cpu/arm` for the AICA's ARM, `disc/`, `gfx/`, `emit/`, `libretro/`, `app/`, and arqSAT's 315-5881
once it is moved there.

The Elan is the hard case: nothing documents it, so it is worked out from what the NAOMI 2 BIOS and
games send it and what comes out on screen. It comes last and may run past the month.

Games are never named. NAOMI and Atomiswave sets are found by the CRC-32s their zips list (read from
the zip's directory, without unpacking), so the board table holds chip names, offsets, keys and CRCs,
no titles and no set names. A clone set's parent is the zip
beside it that holds the other CRCs.

## The SH-4

- **Interpreter**, from the SH-4 Software Manual: one flat state struct as `docs/STRUCTURE.md` asks,
  with the bus as macros the machine defines, and each instruction's issue group and latency from the
  manual's pipeline chapter for Exact. It has the integer and FPU instructions (single, double and paired moves, and
  FIPR, FTRV, FSCA and FSRRA by the chip's own method), the MMU and its TLB (used by the Windows CE games),
  store queues, the operand cache's RAM mode, and the on-chip units: CCN, BSC, DMAC, INTC, TMU, RTC,
  SCI and SCIF, CPG, UBC. The instruction cache and operand cache as caches are for Exact.
- **The SH-2 is a relative, not a share.** arqSAT's (Mednafen) and arqGEN's (ares) SH-2s and the SH-4
  overlap in most integer instructions, but differ in banks, the FPU, the MMU and the pipeline, and no
  other emulator has an SH-4. It stays in arqDC; what is shared is how its recompiler is written.
- **Recompiler** (`src/jit`), laid out as arqGBA's is, with the same names and mechanisms: blocks keyed
  by address and mode, the lookup table, links patched in place, careful copies for the instructions an
  event falls in, the code map and self-modifying code by 64 KB pages, the code memory in stretches with
  hot and cold parts, and waiting loops skipped. One backend for each host, `x64/backend.c` and
  `a64/backend.c`, on Arqulators' `emit/`. The integer instructions, the loads and stores and the
  branches with their delay slots are compiled; the FPU's, the MMU's and the cache's instructions, and
  those that write SR, run on the interpreter's own code from compiled code, so their results are the
  interpreter's bit for bit on both hosts. Memory: RAM and the boot ROM inline, the store queues for
  32-bit stores, the rest through the bus. Every change is checked against the interpreter
  (`dcrun --jit --hashes`), on x86-64 and on AArch64. What arqGBA has that the Dreamcast doesn't need
  is in the README.
- **Checks**: the SingleStepTests SH-4 set (MIT, made from Reicast's interpreter, so it catches
  regressions, not hardware truth; about 130 MB, kept outside the repository), tests of our own from the
  manual (`tests/README.md`), and a lockstep runner for interpreter against recompiler. Where the manual
  leaves something open, `docs/OPEN.md` says what was chosen.

## The PowerVR2 (CLX2)

- **The chip**: the SPG (video timing and its interrupts), the tile accelerator's FIFO and the parsing of
  its lists into polygons (opaque, punch-through, translucent, and the modifier volumes), the region
  array, the texture formats (twiddled, VQ, 4 and 8 bit palettes, YUV, bump maps), render to texture
  and framebuffer writes back to VRAM.
- **Software renderer** (`src/holly/core.inc`): the CORE as Sega's System Architecture manual describes
  it, tile by tile on the CPU, every pixel the same on every host. It is the reference the GPU renderer
  is checked against, and what the core shows until that is in.
- **Renderer** (`src/gpu/`): written on Arqulators' `gfx/`, so one renderer runs on Vulkan and on GLES
  3.0, at 1 to 8 times the console's resolution. The machine hands it each render as a scene: every
  tile's polygons once, set up by the software renderer's own code. Its shaders shade a pixel as
  `core.inc` does, with the same 8-bit arithmetic (texture modes, offset colour, fog table, colour clamp,
  bump maps, mipmaps with tri-linear's two passes). The depth buffer holds Z by its logarithm, so a 24-bit
  one is as fine far off as near. It is made for small GPUs: of the translucent polygons
  that the hardware sorts, the pixels that let nothing through are drawn first, with their depth, and the
  see-through ones after them, sorted per polygon on the CPU (one all at one depth stays whole, in its
  order); the opaque modifier volumes through the stencil buffer (insides counted, then area 1 drawn
  again with the second parameters or the shadow's intensity), textures made from VRAM as it stores them
  and made again when that VRAM is written (4 KB pages, counted by render). A render into the frame
  buffer stays on the GPU and is shown when the output reads that frame buffer; a render to a texture is
  drawn at 1x and read back into VRAM. Still to do: the translucent modifier volumes, per-pixel sorting
  of see-through pixels (an option for desktop GPUs), the secondary accumulation buffer, region arrays
  that draw a tile in
  several passes, and the shown frame buffer copied back for games that read it.
- **Threads**: in RetroArch the GPU is ours only inside `retro_run`, so the emulation runs on a worker
  thread and `retro_run` draws the lists it hands over; the CPU waits for the renderer only when it
  reads what was drawn. The emulation stays single threaded and deterministic.

## The AICA, the GD-ROM and CHD

- **AICA**: its ARM7DI is ARMv3. Arqulators' `cpu/arm` is the ARM7TDMI, so it gets a compile-time switch
  that leaves out Thumb and the ARMv4 additions (what the chip does with those encodings is checked,
  not assumed). The 64 channels, envelopes, LFO, filter, the DSP, timers, interrupts, the RTC and the G2
  DMA, from the register notes and tests on hardware. The DSP is interpreted first; a recompiler only if profiles ask. The Saturn's SCSP
  in arqSAT is the AICA's predecessor: their DSPs are compared before anything is shared.
- **GD-ROM**: the drive's registers and Sega's packet commands, CD-DA through the AICA, the high-density
  area from LBA 45000 and the BIOS's disc check.
- **Discs**: `.gdi`, `.cdi`, and CHDs made from either (CHT2 metadata), MAME's GD-ROM CHDs for the NAOMI
  DIMM sets (CHGD), and `.m3u` for several discs. The Dreamcast sets here are CHGD CHDs. The GD-ROM's
  layouts are in arqDC's `src/disc/` for now, on Arqulators' `disc/` (CDs), CHD reader and in-place zip
  reading: only arqDC reads GD-ROMs, and Arqulators' `disc/` changes only when its other emulators come
  out no slower. They move there if another emulator needs them.

## NAOMI, Atomiswave and NAOMI 2

- **Atomiswave** first: a Dreamcast's board with its own BIOS, flash and cartridges whose addresses and
  data are scrambled.
- **NAOMI**: 32 MB of RAM, the larger VRAM and sound RAM, its BIOS and EEPROM, the MIE (the Maple to JVS
  bridge) and the JVS I/O boards, and the cartridges: plain ROM boards, M1 (compressed), M2 (the
  315-5881), M4, and the GD-ROM DIMM board with its DES key from the cartridge's PIC. The 315-5881 is the
  chip arqSAT's ST-V carts have: arqSAT holds the only copy (`src/stv_5881.c`, Mednafen's C port of
  MAME's), so it moves to Arqulators and both use it, after the two are shown to give the same bytes.
  Light guns, wheels and card readers come after the pads.
- **NAOMI 2**: a second CLX2 and the Elan, which takes models, matrices and lights and makes the
  polygons the CLX2s draw. Nothing documents it (see above). Its transform and lighting run in the
  renderer's shaders, so the A55 isn't doing them.

## The devices

| | CPU | GPU | Aim |
| --- | --- | --- | --- |
| Raspberry Pi 5 | 4 Cortex-A76, 2.4 GHz | VideoCore VII: GLES 3.1, Vulkan 1.3 | All four systems at full speed, 2x resolution where it fits |
| RK3566 (RG353M) | 4 Cortex-A55, 1.8 GHz | Mali-G52: GLES 3.1 on Panfrost | Dreamcast, Atomiswave and NAOMI at native resolution and full speed for most games; NAOMI 2 as far as it goes |
| x86-64 (mini PC, halftop, desktop) | | Vulkan, GL 3.3 | Everything, upscaled |

AArch64 and x86-64 only: no recompiler for 32-bit ARM. The libretro cores are built by Arqulators'
`package/cores`, the app as AppImages and later the Android APK.

## Modes

- **Exact**: the interpreter, the caches as caches, the MMU always on, the GD-ROM's and the buses'
  timing. Slow; the reference the others are checked against.
- **Balanced**: the recompiler with the same timing, the same frames as Exact.
- **Fast**: the recompiler with the waits skipped, the page table's direct paths, the threaded renderer.
  Frames close to Exact, deterministic, states that load in the other modes.

## Milestones

The month runs from 6 December 2026. Written from scratch, the Dreamcast and the cartridge boards fit in
it; NAOMI 2's Elan probably runs past it. Once the SH-4 and the bus are in, the renderer, the AICA, the
discs and the recompiler don't depend on each other, so they can go to separate sessions at once.

1. **Skeleton** (7 December, this session): CMake, the Arqulators submodule, a libretro core that loads,
   the runner `dcrun`, LICENSE and README. Then the SH-4 interpreter, with its tests.
2. **The bus and the BIOS** (by 13 December): the memory map, Holly's system block (interrupts, the G1,
   G2, PVR and Maple DMAs), the flash and the boot ROM, the SPG. The BIOS runs to its first frames; the
   2D framebuffer is shown.
3. **In parallel** (by 22 December): the PVR2 renderer on `gfx/`; the GD-ROM and the disc formats in
   Arqulators; Maple (pads, VMU, rumble, keyboard, mouse, light gun); the AICA; the SH-4 recompiler.
   Dreamcast games start.
4. **A core to play** (by 29 December): the libretro core's options as `docs/OPTIONS.md` lays them out,
   save states, VMU saves, the app's `app.cmake`; full speed on the Pi 5. A survey of every Dreamcast
   set, frames hashed.
   - 8 December: the options, VMU saves, save states (checked by hashes, run-ahead included) and
     `app.cmake` are in, the app run on the Nova. The survey of the 114 discs found three common
     failures: the region (the console's was the flash's, so Japanese and European discs stopped at the
     BIOS; now the disc's), the MMU (the Windows CE discs; now in, and they reach their own code) and
     discs that wait with a black screen for something still unknown (about 20). Speed: on the Nova most
     games run above 60 frames a second, 3D ones near half; next is compiling the FPU's instructions.
5. **Arcade** (by 5 January): Atomiswave, then NAOMI's cartridges, JVS and the DIMM board, the 315-5881
   in Arqulators. The arcade sets surveyed.
6. **NAOMI 2 and speed** (after): the Elan and the second CLX2; the RK3566 profile and its fixes; Exact,
   Balanced and Fast checked in lockstep. Then LTS and RetroForge.

## What goes to Arqulators

- The 315-5881, out of arqSAT, for both.
- GD-ROM's formats in `disc/`, if another emulator needs them (they are in arqDC's `src/disc/` now).
- Floating point in `emit/a64emit.h` and `emit/x64a64.h`.
- The ARMv3 switch in `cpu/arm`.

Each is a change made the way `docs/STRUCTURE.md` asks: outputs compared before and after, and nothing
that makes another emulator slower. Everything else stays in arqDC.
