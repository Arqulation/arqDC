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

5. **FPU instructions in the other precision**: FCNVSD and FCNVDS with FPSCR.PR clear; FMAC, FIPR, FTRV,
   FSCA and FSRRA with it set; FPSCR.PR and FPSCR.SZ both set. arqDC does the defined form (the double
   conversions; the single arithmetic; FMOV's pairs). The SingleStepTests set does nothing for FCNVSD and
   FCNVDS. A test on a console would settle it.
6. **FSCA's values.** The SH7091 has its own method. arqDC computes the sines (a Taylor series in double
   precision, no library calls, so every host gets the same bits) and rounds them to single. Flycast
   uses a table of the chip's values for half a turn, the same as `fsca-table.bin` in the BIOS folder and
   said to be read from a console: about half of arqDC's values match it, the rest are off by up to
   1.2e-7, which near zero is up to 2011 units in the last place (`docs/notes/flycast.md`). Choices:
   keep computing; read the table from the system folder like a BIOS file when it is there; or work out
   the chip's method from the table and test it bit for bit against the file. The last gives exact
   results with nothing extra for players to supply, and is what I'd do. Also open: the sine of a half
   turn (H'8000) is +0 here and -0 in Flycast, and the table doesn't cover it.
7. **FSRRA's values.** arqDC gives 1/sqrt(x) rounded to nearest; so does Flycast (single precision on
   the host). The chip's is an approximation whose error the manual doesn't give.
8. **FIPR and FTRV** (9.31, 9.47). The manual describes the steps (products cut to 28 bits, aligned to
   30, added, rounded) and says the result differs from FMUL and FADD. arqDC follows the description.
   Where the SingleStepTests set's result is more than its tolerance away, sh4sst checks that arqDC's is
   within two units in the last place of the exact sum (or overflows where that does). Flycast sums in
   double precision and rounds once. Console results would pin the last bit.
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
