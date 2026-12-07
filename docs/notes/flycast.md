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
