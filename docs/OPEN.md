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

5. **FPU instructions in the other precision**: FCNVSD and FCNVDS with FPSCR.PR clear; FMAC with it
   set; FPSCR.PR and FPSCR.SZ both set. arqDC does the defined form (the double conversions; the single
   arithmetic; FMOV's pairs). The SingleStepTests set does nothing for FCNVSD and FCNVDS. A test on a
   console would settle it. FSCA, FIPR, FTRV and FSRRA with PR set are settled: they do nothing at all,
   as measured on a console by the model `src/sh4/sh4fipr.h` follows (6), but FSCA, FIPR and FSRRA trap
   if inexact is enabled, and FTRV if invalid, overflow, underflow or inexact is.
6. **FSCA's values: settled.** The SH7091's method is Hitachi's (US patent 6,327,605): 64 nodes a turn,
   a 17-word table of sines, and a cubic in the offset from the nearest node, evaluated on FIPR's
   truncated multipliers, then rounded once to single precision by FPSCR.RM. `src/sh4/sh4fipr.h` follows
   Stefanos Kornilios Mitsis Poiitidis's bit-exact model of it (MIT; Jake's decision, 7 December 2026,
   after our own fit had reproduced the first node's constants from the dump but not the multiplier's
   truncation), and matches the console's table of 32768 sines (`fsca-table.bin`) bit for bit
   (`tests/fscatest.c`). From the same model, measured on a console: the cosine is the sine a quarter
   turn on; the sine of a half turn is +0 (Flycast gives -0); FSCA always raises inexact and traps if it
   is enabled; FPUL's upper 16 bits are ignored. The rounding toward zero and the cosines are the model's
   (checked on a console by its author); the table only covers rounding to nearest and the sines.
7. **FSRRA's values: settled.** The chip's is an approximation whose error the manual doesn't give;
   Flycast gives 1/sqrt(x) rounded to nearest (single precision on the host). `src/sh4/sh4fipr.h` follows
   the same model's FSRRA (Jake's decision, 7 December 2026, the same as FSCA's): 17 nodes for each
   parity of the exponent, a 34-word table, and a cubic in the offset from the nearest node on the same
   multipliers, rounded by FPSCR.RM. Its author checked it on a console against every positive normal
   operand rounding to nearest, and [1, 4) rounding toward zero. Measured with it: a positive normal
   number is always inexact, even 1.0 or 4.0; -0 gives -infinity and divide by zero; +infinity gives +0
   and nothing else; a NaN gives the quiet NaN (invalid only for a signaling one); a positive
   denormalized number with DN clear is the FPU error, a negative one invalid; and with inexact enabled
   every FSRRA traps, whatever it raised.
8. **FIPR and FTRV: settled** (9.31, 9.47). The manual describes the steps (products cut to 28 bits,
   aligned, added, rounded) and says the result differs from FMUL and FADD, but not exactly how.
   `src/sh4/sh4fipr.h` follows the same model's FIPR and FTRV (Jake's decision, 7 December 2026), which
   its author checked on a console over tens of millions of operands, both rounding modes and DN set and
   clear: each product from a truncated radix-4 Booth multiplier kept to 28 bits, the products aligned to
   the largest by truncation, added exactly and rounded once; a product whose exponents add up to 75 or
   less is dropped. Measured with it: a finite result is always inexact, and an exact zero is +0 with
   underflow too; with DN clear a denormalized operand goes in as it is, with no FPU error; two or more
   infinities of one sign take product 0's sign; FIPR traps on invalid only when it raises it but
   whenever inexact, underflow or overflow is enabled, FTRV whenever any of the four is. Flycast sums in
   double precision and rounds once.
9. **LDC.L @Rm+,SR when the bank changes** (9.50). The manual's code loads SR, then adds 4 to Rm, which
   read literally is the new bank's Rm, as Flycast does. arqDC adds 4 to the Rm it loaded from, in the
   bank that was current, as the SingleStepTests set does. A test on a console would settle it.
10. **Port A's pins 0 and 1** (the board, not the manual). The BIOS checks them early, in a routine
   it runs from RAM: it drives pin 0 and expects pin 1 to read the same, then the other way round, with
   the pull-up holding both high when neither drives, and stops for good (a SLEEP loop at H'8C000000) if
   they differ. So arqDC has them joined to each other. Flycast answers the same reads with values it
   took from another emulator, without saying why; this is our reading of the BIOS's code, not a
   measurement. Nothing else on the pins is known yet.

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
- Of the other on-chip modules (`src/sh4/sh4mod.inc`): the watchdog and the real-time clock counting,
  DMA transfers, the serial interfaces' receiving and their interrupts, ICR.IRLM (the IRL pins as four
  separate interrupts), NMI, the user break and the GPIO interrupt. The bus state controller with the
  refresh timer and port A, the clocks, the interrupt controller and the timer unit are in. A timer
  counts from its start, not from its prescaler's phase.
- The video cable is composite (port A, pins 8 and 9) until the core has an option for it.
- Holly, the AICA and the rest of the machine. The BIOS now sets up the SH-4 and Holly's system block
  (H'005F6800 up) and loads the AICA's program into sound RAM (H'00800000 up), checking the G2 FIFO
  (H'005F688C) and writing the ARM's reset register (H'00702C00): those are next.
