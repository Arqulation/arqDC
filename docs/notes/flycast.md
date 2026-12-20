# Notes from Flycast

arqDC is written from scratch. Flycast is read for notes: what the hardware does where the manuals are
silent, what the BIOS and the games need, and where Flycast takes a shortcut. Our code comes from the
manuals and from these notes in our own words, never from Flycast's code, copied or translated. Where
Flycast and a manual disagree, `docs/OPEN.md` asks Jake. Flycast's behaviour isn't evidence of the
hardware's: a test on a console, or data read from one, is.

Read from the libretro build's sources at commit `c57b2e1aa775c21f6ddcd090607f4b3ba1a1baa1` (on this
machine under `/home/jake/distribution/sources/flycast-lr/`). Paths below are under its `core/`.

## The SH-4 (`hw/sh4/`)

Where things are: the interpreter in `interpr/` (`sh4_opcodes.cpp` for the integer instructions,
`sh4_fpu.cpp` for the FPU), the recompilers in `dyna/`, the on-chip modules in `modules/` (BSC, CCN,
CPG, DMAC, INTC, the MMU in two versions, RTC, SCIF, TMU, UBC), the event scheduler in `sh4_sched.cpp`,
the store queues in `storeq.cpp`, the caches in `sh4_cache.h`.

Against what arqDC does (section numbers are the SH-4 Software Manual's):

| | Flycast | arqDC |
| --- | --- | --- |
| MAC.L and MAC.W with SR.S set | Not done: stops with an error. So nothing Flycast runs uses them | The manual's description (`docs/OPEN.md` 1 and 2) |
| MAC.L's order of reads | @Rm, then @Rn (+4 when n = m) | @Rn, then @Rm, as the manual's code |
| DIV1 Rn,Rn | Reads Rm before the shift, as the manual | The same |
| SLEEP | Polls the interrupt controller up to 1000 times, then steps back to run SLEEP again; an interrupt returns past it | Sleeps with the PC past it; the same return |
| SR.RB with SR.MD clear | Kept; bank 0 used | The same |
| RTE's delay slot | SR from SSR before the slot (it quotes the manual's rule), but R0-R7 are swapped only after the slot, so the slot runs on the old bank | The bank SSR selects, as 7.1 says |
| LDC.L @Rm+,SR | SR first, then Rm += 4 on the new bank (the manual's code, read literally) | Rm += 4 on the bank that was current (as the SingleStepTests set). `docs/OPEN.md` 9 |
| An exception with SR.BL set | Stops with a fatal error | A manual reset, as 5.5 says |
| SR.FD | Checked: FPU disable exceptions taken | The same, and in slots |
| LDS to FPSCR | Bits 22-31 kept | Masked, as the manual's code |
| FPU exceptions, FPSCR's cause and flag bits | None. Rounding mode and DN are set on the host's FPU | All of section 6, with the host left in round to nearest |
| NaNs | The host's, unless built with STRICT_MODE (then the SH-4's H'7FBFFFFF) | The SH-4's, always |
| FTRC | NaN gives H'80000000; above H'7FFFFF80 gives H'7FFFFFFF; no invalid exception | The same values, with the exception |
| FIPR, FTRV | Products and sum in double, rounded to single | The chip's method (`src/sh4/sh4fipr.h`, `docs/OPEN.md` 8): truncated products, aligned by truncation, rounded once, and the FPSCR behaviour measured on a console |
| FCNVSD, FCNVDS with PR clear; FSCA, FSRRA, FIPR with PR set | A warning in the log, nothing done | The defined form for FCNVSD and FCNVDS (`docs/OPEN.md` 5); FSCA, FSRRA and FIPR do nothing (but trap if inexact is enabled), as measured on a console |
| FSCA | A table of 32768 sines for half a turn (angles 0 to H'7FFF), the other half built by negating it, cosines by a quarter-turn offset. The table is the same as `fsca-table.bin` in the BIOS folder, said to be read from a console. No FPSCR change | The chip's method (`src/sh4/sh4fipr.h`, `docs/OPEN.md` 6), the same values as that table, and inexact always |
| FSRRA | `1.f / sqrtf(x)` on the host | The chip's method (`src/sh4/sh4fipr.h`, `docs/OPEN.md` 7), and the FPSCR behaviour measured on a console |

On FSCA's table: arqDC's values are the same as all 32768 of it, computed by the chip's method rather than
read from a table (`docs/OPEN.md` 6). Where Flycast and the chip differ is outside the table: a comment
in Flycast says one game needs the sine of a half turn (H'8000) to be exactly zero, and Flycast's negated
half gives -0 there where the chip gives +0; and Flycast leaves FPSCR alone where the chip always raises
inexact.

## The bus state controller (`hw/sh4/modules/bsc.cpp`)

The BIOS's first wait is on this unit (dcrun stops there).

- RFCR (H'FF800028), the refresh count, is a constant 17 in Flycast and read-only. The BIOS waits for it
  to count past 16; arqDC counts refreshes as the hardware manual says (one per RTCOR compare match, the
  refresh timer counting on CKIO).
- PDTRA (H'FF800030), port A's data: bits 8-9 are the video cable (Flycast's setting: 0 VGA, 2 RGB, 3
  composite; arqDC's is composite for now), and bits 0-3 answer a handshake on PCTRA's lowest bits with
  values Flycast took from another emulator, without explanation. arqDC's reading of the BIOS's code is
  simpler: the BIOS drives pins 0 and 1 in turn and expects the other to follow, so the board joins them
  (`docs/OPEN.md` 10). On NAOMI the port reads the board's ID.
- The other registers are plain storage with the manual's reset values and writable bits (BCR1 writable
  bits H'033EFFFD, BCR2 H'3FFD, WCR1 H'77777777, WCR2 H'FFFEEFFF).

## Holly's system block (`hw/holly/`)

- `sb.cpp` lists the system block's registers with their names (SB_C2DSTAT ... SB_PDLEND), which bits
  each keeps and which are read or write only. arqDC's `hollySbBits()` doesn't take that table: it
  follows the fields in Sega's System Architecture manual (§8.4.1), with KallistiOS's addresses
  (`dc/asic.h`, `hardware/g2dma.c`, `dc/maple.h`); `docs/OPEN.md` 12 says where they differ. Its
  power-on values: SB_SBREV H'0B, SB_G2ID H'12, SB_G1SYSM 1, SB_TFREM 8, SB_PDAPRO and SB_GDAPRO H'7F00.
  SB_FFST always reads 0. SB_SFRES resets the machine on H'7611. A few registers are written with 0 by
  the BIOS and nothing more is known (H'005F68A4, 68AC, 78A0-78B8); H'005F74E4 takes the GD-ROM's unlock
  code.
- `holly_intc.cpp`: the three status registers and nine masks; a level's request is any status bit
  under its mask; SB_ISTNRM's bits 30 and 31 read whether SB_ISTEXT and SB_ISTERR have anything set;
  writing 1 clears SB_ISTNRM's and SB_ISTERR's bits; SB_ISTEXT isn't cleared by writing (its sources
  are). Levels 6, 4 and 2 are IRL 9, 11 and 13. KallistiOS agrees (`hardware/asic.c`).
- MAME (`src/mame/sega/powervr2.cpp`) gives the PowerVR2's ID H'17FD11DB and revision H'11 too.

## The SPG (`hw/pvr/spg.cpp`)

A line is SPG_LOAD.hcount + 1 clocks of 27 MHz, or 13.5 MHz with FB_R_CTRL.vclk_div clear, as arqDC.
Interlaced, Flycast halves the line and runs all vcount + 1 lines in each field, so the vblank-in line
(260 for NTSC) comes halfway down the field; MAME doubles the interrupt lines instead. arqDC counts
lines in the field (`docs/OPEN.md` 11). The field number flips at line 0 when interlaced. SPG_STATUS's
bits: line, field, blank, hsync, vsync.

## The GD-ROM drive (`hw/gdrom/gdromv3.cpp`)

The registers are ATA's at H'005F7000 + 4 n: alternate status / device control (H'18), data (H'80),
error / features (H'84), interrupt reason / sector count (H'88), sector number (H'8C: the disc's format
above, the drive's state below), byte count (H'90, H'94), drive select (H'98), status / command (H'9C).
Reading the status register clears the interrupt (SB_ISTEXT bit 0). The ATA commands Flycast takes:
NOP (aborted), H'08 reset (the ATAPI signature H'EB14 in the byte count), H'90, H'A0 packet, Sega's
H'A1 identify (80 bytes: "SE", "CD-ROM DRIVE", "6.43"), H'EC (aborted with the signature), H'EF set
features. A packet's 12 bytes are written as 6 words; data goes to the host with IO set and CoD clear,
DRQ and an interrupt; the command ends with IO, CoD and DRDY set and an interrupt. Sega's packet
commands: H'00 TEST_UNIT, H'10 REQ_STAT (10 bytes), H'11 REQ_MODE and H'12 SET_MODE (a 32-byte block,
10 settable), H'13 REQ_ERROR (H'F0, sense key, additional code and qualifier; then cleared), H'14
GET_TOC, H'15 REQ_SES, H'16 CD_OPEN, H'20 to H'22 play, seek, scan, H'30 and H'31 reads, H'40 GET_SCD,
H'70 and H'71 (the disc's check: H'71 answers a block Flycast captured from a drive). Device control is
ignored ("not implemented on Dreamcast"). arqDC's drive, with no disc yet, follows this protocol
(`docs/OPEN.md` 13 for where it and MAME's `src/devices/bus/ata/gdrom.cpp` differ).

## The CPU's version register (`hw/sh4/modules/ccn.cpp`)

H'FF000030 reads H'040205C1, "what a real SH7091 in a Dreamcast returns" (and H'040204D0 on one PAL
console); later NAOMI BIOSes check it. The hardware manual's appendix J gives the SH7750's as
H'040205xx. PRR (H'FF000044) reads 0.

## The NAOMI's video RAM (`hw/pvr/pvr_mem.cpp`)

The NAOMI has 16 MB of video RAM, two 8 MB halves. On the 32-bit path (H'05000000) the address's bit 23
picks the half, the rest interleaved within it as the Dreamcast's 8 MB are; the 64-bit path's
addresses just run on into the second half.

## The NAOMI 2 (`hw/pvr/elan.cpp`, `hw/holly/holly_intc.cpp`)

Two CLX2s, each rendering half the screen: the second's system block and registers at H'025F6800 and
H'025F8000 (H'02000000 above the first's), its video RAM at H'07000000; area 2's H'085F6800 and
H'085F8000 write both. Each has its own SB_ISTNRM (the address's bit 25 picks it) and interrupt masks;
render-done and list-end interrupts are raised on both. The Elan (VideoLogic's geometry and lighting
chip) has its registers at H'08800000 (H'00 reads H'E1AD0000, H'04 its revision H'10, H'0C the command
queue's fill, H'74 interrupt status, cleared by writing ones), its command buffer at H'09000000 and its
32 MB of RAM at H'0A000000.

Each CLX2 draws the tiles its own region array names (the BIOS puts the first's and the second's at the
same place in their own video RAM, the tiles between them like a chessboard's squares); an Elan
texture DMA writes both CLX2s' video RAM.

## The NAOMI's EEPROMs and drive board (`hw/naomi/naomi.cpp`, `naomi_flashrom.cpp`, `midiffb.cpp`)

The BIOS keeps its settings (the game's ID, the screen's orientation, the cabinet's players, the
coins) and the game's own in the MIE's EEPROM; the main board's EEPROM and the cartridge's X76F100 hold
serials, read only. When the settings are another game's, Flycast writes them for the cartridge from
its header, so that a vertical game or a 4-player one passes the BIOS's check without the test menu.
A driving game's drive board is on the AICA's MIDI: 4-byte packets each way (a command, two 7-bit
bytes, their XOR), the board answering every packet with the wheel's position; after a reset the game
checks the wheel moves with the torque it asks for until it turns the motor off.

## Where its speed comes from (commit `7adbf3caef251b153e348df3f469a0f35878339d`)

Read on 2026-12-19 to explain why it runs the same games faster. Each is a shortcut against the
hardware's timing or arithmetic; arqDC keeps its exact versions unless a measured, bounded rule says
otherwise (the heuristics standard).

- Cycles by the block (`hw/sh4/dyna/decoder.cpp`, `rec-ARM64/rec_arm64.cpp`): each block's issue
  cycles are summed once when it is built, and the block subtracts them from the counter at its start,
  with one compare. Events are checked only there, so an access inside a block happens at the block's
  start time; the timeslice (`SH4_TIMESLICE`) is 448 cycles.
- Memory (`GenReadMemoryFast`): a load is three instructions (keep the low 29 bits, add the context's
  size, load from the base register), with no alignment test and no call. A fault on a non-RAM page
  rewrites that access into a call.
- Code written over (`hw/sh4/dyna/blockmanager.cpp`): RAM pages holding code are write-protected, so
  stores carry no check. The first write to a page unprotects it for good and drops its blocks; blocks
  built on such a page then compare their own code bytes on entry (`CheckBlock`).
- The sound CPU (`hw/aica/aica.cpp`, `hw/mem/addrspace.cpp`): the ARM runs one sample's cycles every
  4535 SH-4 cycles (44.1 kHz), as a scheduled event. Sound RAM is mapped into the SH-4's address space,
  so the SH-4 reads it with a plain load and never brings the ARM up to date first: a game polling a
  word the ARM writes sees it change at the next sample.
- The FPU (`rec_arm64.cpp`): FADD, FMUL and the rest are the host's own instructions on host registers;
  FMAC is one FMADD (fused, so not the SH-4's rounding); FIPR and FTRV are four-lane NEON multiplies and
  adds. FPSCR's cause and flag bits are not worked out. Blocks are built for the FPSCR mode they start in.
- Registers (`hw/sh4/dyna/ssa.cpp`, `ssa_regalloc.h`): each block goes through constant propagation,
  dead code and dead register removal, expression simplification and shift combining, then guest
  registers, floating-point ones too, are allocated to host registers across the block.
- SPG_STATUS is a plain register that a per-scanline event updates (`hw/pvr/spg.cpp`).
