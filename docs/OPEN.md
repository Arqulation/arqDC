# Open questions

Where the manuals leave something open or say two things, what arqDC does now, and what would settle
it. `docs/STRUCTURE.md` in Arqulators asks for every such case to go to Jake; these are the SH-4's.
Section numbers are the SH-4 Software Manual's (REJ09B0318-0600).

## The manual against itself

1. **MAC.L with SR.S set** (9.54). Flycast doesn't do either MAC with SR.S set: it stops. The description says only MAC's lower 48 bits count and the result
   saturates at 48 bits. The code adds MACH's sign the wrong way round (it adds `MACH | 0xFFFF0000` when
   bit 15 is clear) and keeps MACH's upper 16 bits. arqDC follows the description for the sum (the lower
   48 bits, sign-extended) and the code for MACH's upper 16 bits (kept).
2. **MAC.W with SR.S set** (9.55). The description says an overflow sets MACH's lowest bit; the code
   leaves MACH alone. arqDC sets the bit, as the description and the SH-1 and SH-2 do.
3. **A denormalized operand with FPSCR.DN set** (9, `data_type_of`). The code writes a zero back into the
   source register; the description says nothing of it, and the SingleStepTests set leaves the register
   alone. arqDC leaves it alone.
4. **SLEEP** (9.91). Its code doesn't advance the PC. The hardware manual (9.3.2) says an interrupt ends
   sleep but not what SPC then holds. arqDC sleeps with the PC past SLEEP, so the interrupt returns to the
   instruction after it.

## What the manual leaves undefined

5. **FPU instructions in the other precision**: FCNVSD and FCNVDS with FPSCR.PR clear; FMAC, FIPR, FTRV
   and FSRRA with it set; FPSCR.PR and FPSCR.SZ both set. arqDC does the defined form (the double
   conversions; the single arithmetic; FMOV's pairs). The SingleStepTests set does nothing for FCNVSD and
   FCNVDS. A test on a console would settle it. FSCA with PR set does nothing at all (but traps if
   inexact is enabled), as measured on a console by the model `src/sh4/sh4fsca.h` follows (6); the same
   author measured FIPR, FTRV and FSRRA with PR set too (nothing done), not yet used here.
6. **FSCA's values: settled.** The SH7091's method is Hitachi's (US patent 6,327,605): 64 nodes a turn,
   a 17-word table of sines, and a cubic in the offset from the nearest node, evaluated on FIPR's
   truncated multipliers, then rounded once to single precision by FPSCR.RM. `src/sh4/sh4fsca.h` follows
   Stefanos Kornilios Mitsis Poiitidis's bit-exact model of it (MIT; Jake's decision, 7 December 2026,
   after our own fit had reproduced the first node's constants from the dump but not the multiplier's
   truncation), and matches the console's table of 32768 sines (`fsca-table.bin`) bit for bit
   (`tests/fscatest.c`). From the same model, measured on a console: the cosine is the sine a quarter
   turn on; the sine of a half turn is +0 (Flycast gives -0); FSCA always raises inexact and traps if it
   is enabled; FPUL's upper 16 bits are ignored. The rounding toward zero and the cosines are the model's
   (checked on a console by its author); the table only covers rounding to nearest and the sines.
7. **FSRRA's values.** arqDC gives 1/sqrt(x) rounded to nearest; so does Flycast (single precision on
   the host). The chip's is an approximation whose error the manual doesn't give. The model FSCA follows
   (6) has a bit-exact FSRRA too (a 34-word table and a cubic on the same multipliers), checked on a
   console by its author: the same choice as FSCA's, for Jake.
8. **FIPR and FTRV** (9.31, 9.47). The manual describes the steps (products cut to 28 bits, aligned to
   30, added, rounded) and says the result differs from FMUL and FADD. arqDC follows the description.
   Where the SingleStepTests set's result is more than its tolerance away, sh4sst checks that arqDC's is
   within two units in the last place of the exact sum (or overflows where that does). Flycast sums in
   double precision and rounds once. Console results would pin the last bit: the model FSCA follows (6)
   has bit-exact FIPR and FTRV, with their FPSCR behaviour, checked on a console by its author (the
   products from the same truncated Booth multiplier, aligned by truncation, rounded once).
9. **LDC.L @Rm+,SR when the bank changes** (9.50). The manual's code loads SR, then adds 4 to Rm, which
   read literally is the new bank's Rm, as Flycast does. arqDC adds 4 to the Rm it loaded from, in the
   bank that was current, as the SingleStepTests set does. A test on a console would settle it.

## Where the SingleStepTests set departs from the manual

The set was made with Reicast's interpreter. `sh4sst` counts each of these apart (tests/README.md);
arqDC follows the manual in all of them:

- TRAPA does nothing in the set; privileged instructions in user mode and FPU instructions with SR.FD
  set run as if allowed; no FPU exception is taken and FPSCR's flag and cause bits are never set.
- SR.RB is cleared when SR.MD is clear (the manual keeps it, 2.2).
- RTE's delay slot runs on the old bank (the manual: the bank SSR selects, 7.1).
- LDS to FPSCR keeps bits 22-31 (the manual masks them).
- DIV1 Rn,Rn divides by the shifted Rn (the manual reads Rm first).
- SLEEP stays on itself (see 4).
- FIPR and FTRV are summed in single precision, so they overflow early and lose bits (see 8).

## Not done yet

- The MMU's translation (MMUCR.AT): addresses go through as if it were off, and the store queues always
  use QACR0 and QACR1. Needed for the Windows CE games.
- The caches as caches, the operand cache's RAM mode, and the pipeline's stalls (an instruction takes
  its issue clocks).
- The on-chip modules besides the CCN: BSC, DMAC, CPG, RTC, INTC, TMU, SCIF, UBC. The BIOS's first wait
  is on the BSC's refresh counter (RFCR at H'FF800028), after setting BCR1, BCR2, WCR1, WCR2, MCR,
  RTCSR, RTCOR and SDMR3.
