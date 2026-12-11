# Roadmap

arqDC emulates the Sega Dreamcast, NAOMI, NAOMI 2 and the Sammy Atomiswave, written from scratch in C11
on Arqulators. `docs/PLAN.md` holds the design and the reasons for it; this file says where each part
stands and what comes next, in order. Other emulators' code is read for notes only
(`docs/notes/flycast.md`), never copied.

## Where it stands (December 2026)

| Part | State |
| --- | --- |
| SH-4 | Interpreter of every instruction, FPU bit for bit, MMU, store queues. Recompiler for x86-64 and AArch64, laid out as arqGBA's, with Balanced float. |
| PowerVR2 | Tile accelerator, software renderer, GPU renderer on Vulkan and GL/GLES 3.0 (upscaled). |
| AICA | 64 slots, DSP, ARM7, G2 DMA, CD-DA. |
| GD-ROM and images | `.gdi`, `.cdi`, `.chd`, `.cue`, `.iso`, `.ccd`, `.mds`, `.ecm`, `.m3u`. |
| Maple | Pads, sticks, wheel, fishing controller, gun, mouse, keyboard, VMU, vibration. |
| Product | libretro core with options, save states, run-ahead, VMU saves; the SDL2 app; nightly builds. |
| Atomiswave | Cartridges, decryption, inputs, flash. |
| NAOMI | Large VRAM and sound RAM, M1, M2 and M4 cartridges, MIE and JVS I/O, cartridge EEPROM, drive board on MIDI. The MIE runs up to the CPU's clock before each Maple frame. |
| NAOMI 2 | Second CLX2, the Elan's registers, command buffer, RAM and texture DMA. Transform and lighting written on the `elan-tl` branch, not yet run. |

## Next

1. **The Elan's transform and lighting** (`elan-tl`). Run the NAOMI 2 cartridge sets, check the
   projection, culling, clipping, modifier volumes and lighting against the hardware's behaviour, and
   merge to main once the Dreamcast and NAOMI hashes are unchanged.
2. **Arcade devices.** Card readers (the games that stop at a connection error without one), the
   medal hopper, the floor mat, then the light guns and wheels the boards' games use.
3. **The NAOMI GD-ROM DIMM board.** The DIMM board with its DES key from the cartridge's PIC; needs the
   GD BIOS sets.
4. **The 315-5881 in Arqulators.** Move it out of arqSAT for both emulators, once the two give the
   same bytes.
5. **Arcade survey.** Every Atomiswave, NAOMI and NAOMI 2 set run on the test machines, pictures and
   sound kept, failures grouped and fixed by cause. No game-specific code: tables keyed by CRC only.
6. **Speed.** Balanced and Fast at or above Flycast on the Nova; the RK3566 profile and its fixes; the
   texture atlas once the shared GL change allows it. Every speed change checked for equal hashes.
7. **Modes in lockstep.** Exact, Balanced and Fast checked against each other; states that load across
   modes and hosts.
8. **Release.** Options laid out as Arqulators' `docs/OPTIONS.md` asks, the controls named for
   remapping, packages for the libretro cores and the app, then LTS and RetroForge.

## Devices and targets

| Device | Aim |
| --- | --- |
| Raspberry Pi 5 | All four systems at full speed, 2x resolution where it fits. |
| RK3566 (RG353M) | Dreamcast, Atomiswave and NAOMI at native resolution and full speed for most games; NAOMI 2 as far as it goes. |
| SM8550 (Retroid Pocket Nova) | Everything at full speed, upscaled. |
| x86-64 | Everything, upscaled. |

## Rules that hold throughout

- Written from scratch; other emulators are read for notes only.
- No game-specific behaviour. A table may say what a board or cartridge has, keyed by CRC.
- Shared code goes to Arqulators only when every emulator using it is measured no slower.
- Every change is checked by frame and sound hashes before and after.
