# Open questions

Where the manuals leave something open or say two things, what arqDC does now, and what would settle
it. `docs/STRUCTURE.md` in Arqulators asks for every such case to go to the maintainer. Items 1-10 are the SH-4's
(section numbers are the SH-4 Software Manual's, REJ09B0318-0600); 11 on are the rest of the machine,
where no manual is public at all.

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
   Stefanos Kornilios Mitsis Poiitidis's bit-exact model of it (MIT; the maintainer's decision, 7 December 2026,
   after our own fit had reproduced the first node's constants from the dump but not the multiplier's
   truncation), and matches the console's table of 32768 sines (`fsca-table.bin`) bit for bit
   (`tests/fscatest.c`). From the same model, measured on a console: the cosine is the sine a quarter
   turn on; the sine of a half turn is +0 (Flycast gives -0); FSCA always raises inexact and traps if it
   is enabled; FPUL's upper 16 bits are ignored. The rounding toward zero and the cosines are the model's
   (checked on a console by its author); the table only covers rounding to nearest and the sines.
7. **FSRRA's values: settled.** The chip's is an approximation whose error the manual doesn't give;
   Flycast gives 1/sqrt(x) rounded to nearest (single precision on the host). `src/sh4/sh4fipr.h` follows
   the same model's FSRRA (the maintainer's decision, 7 December 2026, the same as FSCA's): 17 nodes for each
   parity of the exponent, a 34-word table, and a cubic in the offset from the nearest node on the same
   multipliers, rounded by FPSCR.RM. Its author checked it on a console against every positive normal
   operand rounding to nearest, and [1, 4) rounding toward zero. Measured with it: a positive normal
   number is always inexact, even 1.0 or 4.0; -0 gives -infinity and divide by zero; +infinity gives +0
   and nothing else; a NaN gives the quiet NaN (invalid only for a signaling one); a positive
   denormalized number with DN clear is the FPU error, a negative one invalid; and with inexact enabled
   every FSRRA traps, whatever it raised.
8. **FIPR and FTRV: settled** (9.31, 9.47). The manual describes the steps (products cut to 28 bits,
   aligned, added, rounded) and says the result differs from FMUL and FADD, but not exactly how.
   `src/sh4/sh4fipr.h` follows the same model's FIPR and FTRV (the maintainer's decision, 7 December 2026), which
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

## The machine, where no manual is public

Sega's hardware manuals for Holly and the GD-ROM drive aren't public; the AICA's is, in an early
version (tests/README.md). What is here comes from KallistiOS's drivers, the community's notes and that
manual, with Flycast and MAME as places to look; what they don't settle is listed, with what arqDC does.

11. **The SPG's lines in interlaced modes.** KallistiOS's video modes (`hardware/video.c`) give an
   interlaced mode and VGA the same SPG_LOAD (525 lines) and SPG_VBLANK (516 to 36), but the vblank-in
   line as 260 interlaced and 520 (260 << 1) in VGA. arqDC reads that as: interlaced, the 525 lines are
   shared between the two fields (263 and 262), the vblank and hblank interrupts count lines in the
   field, and SPG_VBLANK counts lines of the whole frame (twice the field's line, plus the field). MAME
   also counts the vblank interrupts' lines in the field. Flycast instead runs 525 lines of half
   length in each field, so its vblank-in comes at the middle of the field. Which field has 263 lines is
   a guess (the first). A capture of the sync signals, or a console test of SPG_STATUS against the
   vblank interrupts, would settle it.
12. **Holly's identity registers and power-on values.** SB_SBREV (H'0B), SB_G2ID (H'12) and the
   PowerVR2's ID (H'17FD11DB) and REVISION (H'11) are Holly 2.42's in the System Architecture manual
   (§1.4, §8.4.2, Table 9-1); MAME gives the same. SB_G1SYSM reads the board's mode pins (§8.4.1.3;
   the manual's table of modes, §4.1.4, isn't in the copy): 1 is the value Flycast gives, a single
   hardware value kept until a console's is read (MAME's NAOMI reads 0). Which bits each system block
   register keeps follows the fields in the manual's §8.4.1; a register only read or only written is
   kept whole. Against the register list arqDC used before, the manual changed five: SB_ISTNRM clears
   only bits 21-0 (29-22 reserved), SB_ISTERR bits 31 and 28-0 (bit 31 an access to an inhibited
   area; 30 and 29 reserved), SB_G2DSTO and SB_G2TRTO keep 12 bits, SB_G2MDMTO and SB_G2MDMW 8, and
   SB_PDSTAP and SB_PDSTAR bits 27-5 (SB_PDSTAP's figure leaves bit 28 out; the PowerVR's side never
   needs it). Nothing arqDC runs sets or reads those bits. H'005F68A4, 68AC and 78A0-78B8 aren't in
   the manual (the BIOS writes 0 to them), nor is H'005F74E4 (the BIOS writes the GD-ROM's unlock
   there; MAME calls it SB_SECUR_EADR). The SPG starts with 263-line timing until the BIOS sets its own. SB_SFRES's
   reset (H'7611 in its lower 16 bits) is taken as resetting the CPU, Holly, the AICA and the drive but
   not the RAM. The video RAM's two paths: the 64-bit path alternates between the two 4 MB banks a word
   at a time, the 32-bit path has one bank then the other (the community's notes; MAME keeps the two
   apart).
13. **The GD-ROM drive.** Sega's "GD-ROM Protocol SPI (Sega Packet Interface) Specifications" (Ver.
   1.30/1.31, January 1999) gives its registers, its ATA and packet commands, their flows and the sense
   codes; arqDC follows it, and chooses where it is silent:
   - *nIEN* keeps the interrupt off the line as the SPI says (Flycast's note says the Dreamcast's drive
     lacks it; the BIOS boots a disc either way). *TEST_UNIT* with no disc reports "not ready, no medium"
     (H'2, H'3A), as the SPI's "cannot be set to the ready state" reads (Flycast reports good status,
     MAME the medium missing), and so do the commands that need a disc (GET_TOC, the reads, play, seek,
     scan, the subcode, H'70 and H'71).
   - *IDENTIFY* (H'A1) gives "SE", "CD-ROM DRIVE" and the version "6.43", as Flycast's capture; MAME has
     "6.42" and the ATA standard's first word (H'8600) where Flycast has H'2020. REQ_MODE's block starts
     as Flycast's: standby 180 seconds, read flags H'19, 8 retries, "SE", "Rev 6.43", "990408".
   - *The security check*, commands H'70 and H'71, isn't in the SPI. At each disc check the BIOS sends
     TEST_UNIT, H'70 with byte 1 H'1F, TEST_UNIT, H'71 with byte 1 H'1F, then REQ_ERROR and GET_TOC.
     arqDC ends H'70 with good status and answers H'71 as a command it doesn't know (sense H'5, H'20);
     the BIOS then reads the disc's TOC and boots it. What a drive answers to H'71 isn't known here.
   - *CD_READ's data select* (byte 1, bits 4-7: header, subheader, data, and "other", the whole 2352
     bytes) takes the parts asked for, in the sector's order; the expected type (bits 1-3) picks the
     sectors: Mode 1's data is its 2048 bytes, Mode 2's (type 3, or 6 for a disc that isn't XA) the 2336
     after the header, Form 1's and Form 2's the 2048 or 2324 after the subheader, and "any" a Mode 2
     sector's Form 1 or Form 2 data. An audio sector is always its 2352 bytes and only "any" or CD-DA
     reads it. A sector of another type ends the read with "illegal mode for this track" (H'5, H'64).
     A Mode 1 read takes a Mode 2 Form 1 sector's 2048 bytes too: the SPI's table says only that a
     sector that isn't of "2048 byte (Yellow Book)" is an error, and the BIOS reads a CD-ROM XA's
     IP.BIN as Form 1 for its first 7 sectors and as Mode 1 for the other 9, which would end the boot
     of every such CD otherwise.
     CD_READ2's pre-read address isn't used.
   - *GET_SCD*'s raw subchannel (format 0) has P set in the pause before a track and Q's 96 bits (BCD
     times, its CRC) in each byte's bit 6; R-W are 0. There is no catalogue number and no ISRC. Play's
     end is reported once (H'13), then no status (H'15).
   - CD_SCAN keeps the head where it is; CD_OPEN does nothing, the lid being opened by hand. With the
     lid open (the frontend changing discs) the drive's status is OPEN, it has no disc, and a read or
     seek under way ends with "not ready, no medium"; play stops.
   - *The GD-DMA* (the system architecture manual's 2.6.3): SB_GDAPRO's range is checked at the start
     (the illegal-address error) and each time the transfer crosses a megabyte (the overrun error), not
     at every burst; the last burst is filled with zeros to 32 bytes. It moves at once what the drive
     has read, so it is paced by the drive's reads. Towards the drive (SB_GDDIR 0) it takes nothing: it
     ends at once with its interrupt.
14. **The CPU's version register** (PVR, H'FF000030): the hardware manual gives the SH7750's as
   H'040205xx with the low byte undefined; arqDC reads H'040205C1, which Flycast's note says a
   Dreamcast's SH7091 returns. PRR (H'FF000044) reads 0.
15. **The AICA's clock** starts at 00:00:00 on 1 January 2000, the same every run, until the frontend
   sets it. Its registers are in the system architecture manual (4.2.3.1): H'00710000 the upper 16 bits
   of the seconds since 1950, H'00710004 the lower, H'00710008 bit 0 (EN) to allow writing; writing the
   lower half clears the count below a second, and writing the upper half protects the count again. The
   BIOS writes the lower half first.
16. **The ch2 DMA's and a render's timing.** The ch2 DMA (the CPU's DMA channel 2 into the tile
   accelerator or the texture paths) is taken as moving 32 bytes every 4 CPU clocks (a quarter of a clock
   a byte, the 100 MHz bus 64 bits wide), plus 16 clocks to start; the bytes all arrive at its end,
   where SB_C2DSTAT has moved on by the length for the texture paths and stayed put for the tile
   accelerator's FIFO, SB_C2DLEN is 0, and the interrupt is raised. MAME also takes a quarter of a clock
   a byte and calls it a guess; the real figure would come from timing it on a console. A render is
   drawn all at once when STARTRENDER is written, and ends 100,000 CPU clocks (half a millisecond)
   later, with the ISP's, the TSP's and the video's end-of-render interrupts together (MAME times the
   ISP's from the scene). Timing it from what it draws would need a console to measure against.

17. **The AICA's ARM, timers and interrupts.** Sega's AICA manual (Ver. 1.00, July 1997) and KallistiOS
   disagree on ARMRST: the manual has 0 hold the ARM7DI in reset and 1 let it go, but KallistiOS's
   `spu_disable()` sets bit 0 to stop it and `spu_enable()` clears it, and the BIOS does the same;
   arqDC follows KallistiOS (as MAME and Flycast do). The manual gives no speed for the ARM or its share
   of the sound memory: arqDC counts every bus access and internal cycle as one clock of 2.8224 MHz, 64
   a sample, one for each channel's slot (MAME's figure too). The ARM is Arqulators' ARM7TDMI until
   `cpu/arm` has its ARMv3 switch (docs/PLAN.md): ARMv4's instructions (Thumb, BX, the halfword
   transfers, the long multiplies) run where the ARM7DI would take them as undefined. The interrupts:
   the manual says L holds "the No. of the interrupt arriving" and M is written "when ARM7DI completes
   interrupt processing"; KallistiOS's handler, at the FIQ vector, reads L's low 3 bits as the level
   (SCILV0-2 give timer A level 2), clears timer A in SCIRE and writes 1 to M. arqDC gives the ARM's FIQ
   the highest level among the pending and enabled sources (a level of 0 interrupts nothing), holds it
   until M's bit 0 is written, then gives the next. The main CPU's interrupt is, in the manual, a pulse
   on MCINTN; arqDC holds Holly's line on while any enabled MCIPD bit is pending. A timer written with a
   new count starts its TxCTL period afresh. The manual's register map puts the clock at H'2E00 and
   H'2E04; the main CPU reads it at H'00710000 (KallistiOS), and the ARM's side of it isn't mapped. With
   no MIDI, MOEMP (the output FIFO empty) always reads 1.

18. **Maple.** The bus runs at 2 Mbps (Comstedt), so arqDC takes a word as 16 microseconds and a frame,
   each way, as its words and one more for its start, end and check byte. The DMA sends the list and
   writes the replies at its start, and SB_MDST goes back to 0 with the end interrupt when the bus would
   be done. A device that doesn't answer costs the timeout in SB_MSYS's bits 16-31, 20 ns a count (the
   system architecture manual; KallistiOS and the BIOS write 50000, 1 ms). With SB_MDTSEL's bit 0 set,
   the DMA starts at each vblank-in (KallistiOS: "initiated at V-Blank"); SB_MSYS's other bits aren't
   known to change that. Writing 0 to SB_MDST doesn't stop a DMA under way, and SB_MDAPRO's range isn't
   checked.

   The devices follow Sega's "Maple Bus 1.0" function type specifications (FT0 controller, FT1 storage,
   FT2 LCD, FT3 timer, FT6 keyboard, FT7 gun, FT8 vibration, FT9 pointing) and its peripheral hardware
   specifications for each (the controller, the Visual Memory, the vibration pack, the arcade stick, the
   twin stick, the racing controller, the fishing controller, the gun, the mouse, the US keyboard), from
   the Kochise dreamcast-docs collection; the DMA's patterns are the system architecture manual's. Where
   they leave something open:
   - The standard controller's, the VMU's and the vibration pack's product names and version lines, and
     the VMU's media information, are DreamPicoPort's (a Maple device for real consoles, MIT): the sheets
     give the fields, not all the text. A version line shorter than the 80 bytes is padded with spaces.
   - The twin stick's version line: the copy of its sheet lost the spaces in it, so their places are a
     guess. The racing controller's sheet doesn't say whether it has a socket: arqDC gives it one.
   - The gun's trigger is FT0's A (its sheet names the trigger without a bit). Its read data is the
     sheet's Table 5-1 (FF FF 00 00 80 80 80 80) rather than Table 4-3, which has FF in bytes 3 and 4.
   - The gun's position: a real gun sees the beam, and Holly latches the place it was seen. arqDC arms the
     latch while a gun has the line (DMA pattern 2) and its trigger is pulled at the picture, at the line
     VO_STARTY + y (y / 2 in a field of 263 lines or fewer) and the place VO_STARTX + x, from where it
     points in a 640 by 480 picture; the units and the beam's lag are a model, which games' calibration
     screens take up. While a gun has the line, the plain transfers (pattern 0) send nothing until
     pattern 4 frees it; SPG_TRIGGER_POS's line counts within the field, as SPG_STATUS's does.
   - The mouse's wheel (z): FT9 gives the axis without a sign; arqDC counts up as it turns toward the
     player.
   - Vibration: the auto-stop times' source bits (ASR) are taken big endian, bit n source n. The sheets
     describe the motor's settings, not how it feels, so arqDC turns a setting into 8 levels for the
     frontend's rumble: the power given (0-7), for one cycle of the frequency for a single pulse or until
     the auto-stop for a continuous one, stepping a level every Inc cycles when it converges or diverges.
   - The VMU's clock: the year is read and written low byte first, and the day of the week 0 is Sunday.
     A new VMU's system block has the date it was formatted, in BCD.
     Its LCD has no contrast to set: Set Condition takes H'00 (back to the first) and H'FF (read) and
     answers the rest with the LCD's error. The alarm is kept but doesn't sound (the VMU's buzzer isn't in).
   - The VMU's screen as a frontend shows it: the LCD's data is kept as FT2's figures have it (row 0 the
     top, each byte's bit 7 the left dot), but the VMU sits upside down in a controller and games draw
     for that: two discs from the set drew text that reads only turned half round. The core's overlay
     turns it so; dcrun's --lcd shows it as stored.

19. **The tile accelerator and the renderer.** Sega's "Dreamcast/Dev.Box System Architecture" manual
   (§3.4-§3.7, the registers in §8.4) describes both; arqDC follows it and chooses where it is silent:
   - *Parameters in memory.* A polygon with two volumes is stored as the ISP/TSP word, TSP 0, texture 0,
     TSP 1, texture 1, then its vertices (the manual's figure shows three header words, but the second
     volume's words have to be somewhere). An object list's address counts words from the megabyte
     TA_ISP_BASE is in, which PARAM_BASE gives the renderer. Strip length 1 makes single triangles,
     stored as triangle arrays, the odd ones with their first two vertices swapped so that all face the
     strip's way; arrays next to each other merge up to 16. Polygons wholly outside the global tile
     clip aren't stored. Floats become 8-bit colours clamped to 0-1, times 255, the fraction dropped;
     intensity takes the face colour's red, green and blue times the intensity and its alpha as it is
     (with two volumes and an offset colour, the face offset colour from the last type 2 parameter).
   - *The object lists' memory.* TA_OL_POINTERS reads give only bit 31 and the tile's next entry's
     address. With OPB_Mode (TA_ALLOC_CTRL bit 20) TA_NEXT_OPB moves down a block and the new block
     starts there. At TA_OL_LIMIT the tile's list ends where it is, SB_ISTERR bit 3 is raised, and the
     tile takes nothing more. An end of list with no list open does nothing. Type 3 and 6 parameter
     words do nothing (the manual names no error for them; an earlier guess raised SB_ISTERR bit 4,
     which is now raised only for a parameter other than a vertex inside a strip, as the manual says).
     The user clip takes effect at once, not a polygon late as the manual's errata (§9) say it does.
   - *Coverage and depth.* Samples at the pixel's centre (HALF_OFFSET); a sample exactly on an edge
     belongs to the polygon whose top or left edge it is; worked in doubles. Depth is kept as floats (the
     manual drops ISP_BACKGND_D's low four bits; whether the depth buffer keeps fewer bits isn't said).
     U, V and the colours are perspective-correct (each times Z, over Z) and rounded to the nearest.
   - *Punch-through* is drawn in the order given with greater-or-equal and the alpha test, which comes
     to the same pixels as the manual's front-to-back sort; its alpha test takes area 0's parameters
     (the manual draws area 1's pixels again afterwards).
   - *Translucent, auto-sorted*: in each chunk, layers from the back, a polygon counting where its Z is
     at least the depth buffer's, as §3.4.2.1 says. Fig. 3-10 suggests a translucent polygon identical to
     a punch-through one isn't drawn again where that was; greater-or-equal draws it again.
   - *Modifier volumes*: a triangle counts where its Z is at least the pixel's; an inclusion volume puts
     the pixels inside it in area 1, an exclusion volume takes them out. The intensity volume mode scales
     the base and offset colours' red, green and blue, not their alpha, by FPU_SHAD_SCALE over 256.
   - *Shading.* Use Alpha clear makes the base colour's alpha 1 and leaves the offset colour's (the
     vertex fog's coefficient) as it is. The mipmap level: the largest of how far U and V move across
     and down a pixel, in texels, times the D adjust; its power of two is the level and the rest
     tri-linear's fraction. The fog table's entry comes from Z times FOG_DENSITY (its exponent's low
     three bits and its mantissa's top four), and the mantissa's next four bits go between the entry's
     coefficient and the next one's (bits 8-15 and 0-7). Products are a times b over 255, rounded, and
     each channel is held at 255. Bump maps' sines come from a series, so every host gets the same.
   - *The frame buffer.* No dither: the low bits are dropped. FB_X_CLIP and FB_Y_CLIP clip the frame
     buffer's coordinates, after the halving across. With SCALER_CTL's interlace bit the second field
     goes to FB_W_SOF2, from the lines (2j + field) times the factor over 2048.
   - *A render that never ends*: a render reads at most as many words of object lists as video RAM
     holds, each region entry counting as 1024, so a region array or an object list with no end (video
     RAM's zeros, say) stops there instead of holding the machine up.
   - *At power-on* the registers the manual gives defaults for have them: HALF_OFFSET 7, SCALER_CTL
     H'400, PT_ALPHA_REF H'FF, ISP_FEED_CFG with a translucent cache of H'100 vertices and punch-through
     chunks of H'200.

20. **Disc images.** No manual says how an image keeps a GD-ROM; Arqulators' `disc/gdimage.c` reads them as
   their writers lay them out:
   - *.gdi*: the number of tracks, then a line each: number, first LBA, type (4 data, 0 audio), sector
     size, file (in quotes when it has spaces), and an offset that writers leave at 0 and arqDC
     ignores. A track at LBA 45000 or later is in the high-density area, the disc's second session.
     2352-byte sectors are whole (audio least significant byte first); 2048-byte ones are Mode 1's data
     and 2336-byte ones Mode 2's, their sync and header made when read. A .zip holding a .gdi is read
     where it is, its tracks its members.
   - *.chd* with GD-ROM metadata (CHGD, "TRACK TYPE SUBTYPE FRAMES PAD PREGAP PGTYPE PGSUB POSTGAP"):
     the tracks lie end to end from LBA 0, each FRAMES long including PAD frames of padding up to the
     next; in the file each takes its frames rounded up to 4, a frame being the sector's 2352 bytes and
     96 of subchannel. Track 3 is put at LBA 45000 when the frames before it don't reach there. A pregap
     whose PGTYPE starts with V is in the file, the track's INDEX 01 after it; any other is silence the
     file hasn't. Audio is most significant byte first and swapped; MODE1 and MODE2 tracks keep the user
     data at the frame's start. CD metadata (CHT2, CHTR) is read the same way, in one session.
   - *.cdi* (DiscJuggler's; in a .zip too) has no manual. arqDC reads it from nocash's notes ("CDROM
     Disk Images CDI (DiscJuggler)", problemkaputt.de), which describe version 3.5, and from a version 2
     image here (a two-session boot disc), which differs from them:
     - The file's last 8 bytes are the version (H'80000004 for 2, H'80000005 for 3, H'80000006 for 3.5)
       and where the description starts: from the file's start in versions 2 and 3, back from its end
       in 3.5 (nocash's footer size).
     - The sectors come first, from FAD 0, every track's pregap included, end to end. A track keeps
       them as its read mode says: 2048 bytes (Mode 1's data, or Form 1's in a Mode 2 track), 2336
       (Mode 2's), 2352, or 2352 with 16 or 96 bytes of subchannel after, which arqDC skips.
     - The description: the number of sessions (the version 2 image counts the empty block that ends
       them too), then each session's number of tracks and 12 bytes, then its tracks'. A track's starts
       with FF FF 00 00 01 00 00 00 FF FF FF FF; then come the name of the file it was made as, the
       disc's capacity, the indices' lengths (the first the pregap's), CD-Text, and then its mode,
       session, number, first sector, sector count, read mode and control.
     - Version 2 has 8 bytes fewer than nocash's 3.5 before the indices, and 87 fewer after the ISRC.
       Its start address is the frame address of the track's first sector in the file, the pregap's:
       read so, the image's ISO 9660 directory is where its volume descriptor says.
     - Version 3 is read as 2, and 3.5 as nocash gives it, with a byte before a session's number of
       tracks when the marks fall so. Neither has been tried. A CDI with CD-Text isn't read.
     - The version 2 image's audio track reads smoother most significant byte first. arqDC takes audio
       as kept, least significant byte first as a .gdi's, until an image whose audio is known settles it.
   - *Other CDs* (.cue, .iso, .ccd, .mds, .ecm, and in .zip or .7z) go through Arqulators' disc library,
     as one session. *.m3u*, or a folder named .m3u holding one of that name, lists discs: the first goes
     in, and the frontend's disk control changes them.
   The Dreamcast sets here are all CHGD CHDs; gdinfo shows a TOC and sectors as arqDC reads them.
21. **The drive's timing.** The SPI gives speeds and an access time, not a model: a packet takes 0.1 ms
   to its reply or to its work starting. The disc turns at a constant 2000 rpm: 4x at a CD's start
   (and through a GD-ROM's single-density area), 6x at the high-density area's start and 12x at its end,
   the speed growing as the radius, whose square grows with the frames (1x is 75 sectors a second). A
   seek takes 30 ms plus the rest of the SPI's 250 ms for a third of the stroke in proportion to the
   frames crossed (183,050 for a third); a sector up to 16 ahead needs none. CD-DA plays a frame each
   1/75 second (its sound doesn't reach the AICA yet).
22. **The flash.** The console's 128 KB flash takes AMD's command set: the Am29LV001B datasheet
   (publication 21557) gives the unlock cycles (H'AA to H'555, H'55 to H'2AA, the address's bits 11-16
   not counting, so the BIOS's H'5555 and H'2AAA work), the commands (autoselect, program, unlock bypass,
   chip and sector erase, erase suspend and resume, reset), the status a read gives while one runs
   (Table 6: Data# polling on DQ7, the toggle bits DQ6 and DQ2, DQ3 for the sector erase timer) and the
   times, which arqDC takes as their typical figures: a byte 9 microseconds, a sector 0.7 s, the chip
   7 s, the sector erase timer 50 microseconds. A program only clears bits (AND).
   - *Which chip* isn't settled: no manual says, and the BIOS doesn't read the codes. Autoselect gives
     AMD's maker code H'01 and the Am29LV001BT's H'ED.
   - *The sectors* aren't the Am29LV001BT's (seven of 16 KB, two of 4 KB, one of 8 KB). They follow the
     flash's partitions as a console's dump keeps them: KATANA_FLASH headers at H'00000, H'10000 and
     H'1C000, the factory data at H'1A000, H'18000 blank, so 64, 32, 8, 8 and 16 KB. An erase clears
     one of those.
   - Not in: what the datasheet allows while an erase is suspended besides reading (programming the
     sectors not being erased, autoselect): those writes are ignored until H'30 resumes it. Nor the
     sector protection: every sector reads unprotected.
   The frontend keeps what the console writes (`<saves>/arqDC/dc_flash.bin`; the system folder's file
   is only read), and dcrun with `--flash <file>`.
   - *The date screen.* The BIOS writes its settings as a new 64-byte block of the partition at
     H'1C000 (ID 5: the date last set as seconds since 1950 in bytes 2-5, little-endian, then the
     language and the sound; a CRC in the last two bytes), clearing the block's bit in the bitmap at
     H'1FFC0. At boot it compares the clock with that date. Measured with dcrun from a console's
     flash: 10 and 20 days after it the BIOS goes to its menu; 2^21 seconds (24.3 days) after, it goes
     to its menu and writes a new block with the clock's date; 30 days and more after, it asks for the
     date. No manual says; the frontend's clock follows the host's, so a real date set once holds.

23. **The AICA's sound.** Sega's AICA manual (Ver. 1.00) gives the registers, the AEG's and FEG's rates
   with their transition times, the LFO's frequencies and depths, the levels and pans, the ADPCM coding
   (the predicted value moved by (1 - 2 L4)(L3 + L2/2 + L1/4 + 1/8) times the quantized width, which
   changes by Table 2's factors within 127 and 24576) and the DSP's block diagram and fields. arqDC
   makes a sample at each of the ARM's 64 clocks (44.1 kHz): each slot sounding, then the DSP, then the
   mix. Its copy of the manual lacks the figures, so these are arqDC's:
   - *The register map* in the copy puts TL in H'20, ISEL beside it and IMXL in H'24. KallistiOS, which
     runs on the hardware, writes TL in H'28's upper byte (with Q in its lower) and DISDL and DIPAN in
     H'24; arqDC takes that, and IMXL and ISEL in H'20's low byte (IMXL bits 4-7, ISEL 0-3). The BIOS's
     sound driver keys its menu's sounds on that way (H'28 = H'0C00, H'24 = H'0F10, H'20 = H'0090).
     H'28's low byte also holds two switches the map leaves out: bit 5 (LPOFF) takes the filter out
     of the slot's path and bit 6 (VOFF) its attenuation (the AEG, TL and the ALFO), as Flycast's
     notes have them. Games stream music through slots with LPOFF set and FLV0 near 0, which the
     filter would bring down to a few hertz, and some play at TL H'FF with VOFF set.
   - *The effective rate* is (KRS + OCT) x 2 + FNS's bit 9 + rate x 2 (the FEG's form of the manual's
     two), held to 0-63; KRS H'F scales nothing, and a rate of 0 stays 0 (never moves).
   - *The attack's curve*: the manual gives its time from -96 dB to 0 dB, not its shape. arqDC's falls
     by (level + one step) x k a sample (an exponential in attenuation, quick at the end), k making the
     table's time. Decay and release go in equal steps of attenuation, the whole range in the table's
     time.
   - *The loop*: the manual's example reads D0 to DA then D5 with LSA "3" and LEA "A", and also says the
     data at LSA and LEA must be the same. arqDC takes LEA's sample as LSA's: the place goes from LEA
     back to LSA (LEA's sample only the one before's partner in the interpolation), and an ADPCM
     decoder goes on from LEA's state as if from LSA's. With the loop off the slot ends at LEA.
   - *ADPCM's octave*: the parenthesised octaves (2-7) are taken as +1 for ADPCM ("1 octave maximum").
   - *PCMS 3* is "use prohibited" in the manual, but the BIOS plays its boot sound with it: two slots
     looping over 16K samples of sound memory that its driver keeps refilling. arqDC plays it as
     ADPCM, the decoder going on across the loop as PCMS 2's does.
   - *The LFO's waves* (the figures are missing): saw, square, triangle and noise, ALFO from 0 to 255 in
     attenuation and PLFO from -128 to 127. ALFOS 7 moves the level up to 24 dB (255 steps), each step
     down half that; PLFOS 7 moves the pitch by up to 1/8 either way (the manual's -231 to +202 cents),
     each step down half that. The noise changes at each of the LFO's 256 steps. LFORE holds it at 0.
   - *The FEG and the filter*: FLV0 to FLV1 at FAR, to FLV2 at FD1R, to FLV3 at FD2R, from key off to
     FLV4 at FRR, a rate's time crossing the whole 13-bit range. The filter's form and its cutoff curve
     are in the missing figures: arqDC's is two low-pass stages, the cutoff FLV/8192 of the way each
     sample, the first stage fed back by Q's gain (0.75 Q - 3 dB) as 1 - 1/gain; at FLV H'1FFF and Q 4
     (the manual's "through") the output is the input.
   - *Levels*: an attenuation step is 3/32 dB (H'3FF is the manual's -96 dB); TL's bits are 4 steps
     each (0.375 dB, the manual's 0.4), the send levels and pans 32 (3 dB). MIXS takes a slot's output
     at 20 bits (16 shifted up 4 at 0 dB); it holds the sample before's sums for the DSP to read.
   - *The DSP's fields*: the copy's figure of where the 55 bits sit in MPRO's 64 is missing. arqDC
     takes them as sound.inc lists them (bits 48-63: TRA, TWT, TWA; 32-47: XSEL, YSEL, IRA, IWT, IWA;
     16-31: TABLE, MWT, MRD, EWT, EWA, ADRL, FRCL, SHFT, YRL, NEGB, ZERO, BSEL; 0-15: NOFL, MASA, ADREB,
     NXADR), the layout the community's emulators use. Checked against the manual's rule that memory
     steps are odd ones only, on three games' programs (62, 102 and 126 steps): their 17, 35 and 26
     memory steps all fall on odd steps. No COEF field: a step's coefficient is COEF[step].
   - *The DSP's pipeline*: the adder's result reaches the shifter (and TEMP, EFREG, FRC_REG, ADRS_REG,
     the memory) the step after (the diagram's "1D"); a memory read reaches MEMS through IWT two steps
     on; INPUTS and TEMP are read before they are written in a step. ADRS_REG (12 bits) is added to
     MADRS unsigned. FRC_REG is a signed 13-bit Y outside interpolation.
   - *The sound memory's floating format* (the diagram's converters): a sign, a 4-bit exponent counting
     the bits after the sign that repeat it (up to 12) and the 11 bits after the first that doesn't (at
     12, the lowest 11), 24 bits back with the low ones lost: the community's description.
   - Not in: the AICA's own DMA (DEXE), MIDI, the DSP's interrupt (IWT's "interrupt for DSP input
     data"), MRWINH, the 18-bit DAC. The output is clamped to 16 bits after MVOL.
24. **The G2 DMA.** KallistiOS's g2dma.c gives the channels' registers: the G2 address, the system
   address, the length (bit 31: end mode, taken as clearing SB_ADEN at the end), the direction (0: to
   the G2 bus), the trigger, enable, start and suspend. arqDC moves a transfer at its start, through
   the machine's bus, and ends it (the interrupt, SB_ADST 0, the counters moved on) after 8 of the CPU's
   clocks a byte: the G2 bus's 16 bits every two of its clocks at about 25 MHz (the AICA's MCCK, 98.4
   MHz / 4). Hardware triggers and suspend aren't in: a start is the CPU's.
25. **The console's region.** No manual of Sega's here says where the console keeps its region.
   KallistiOS's flashrom.c reads it from the start of the flash's system partition (H'1A000): the five
   characters "00000" for Japan, "00110" for the USA and "00211" for Europe, anything else unknown. arqDC
   takes the third as the region (0, 1, 2) and the fifth as the TV standard (0 NTSC, 1 PAL), since a
   flash reading "00111" made the boot ROM start only discs marked U (IP.BIN's area symbols) and set the
   video up for PAL; the fourth (0 for Japan, 1 for the others) is written as the region's code has it,
   its meaning not known. The flash used here keeps a second copy of the partition's first bytes at
   H'1A0A0 (its code reading "00211" there); arqDC writes the code there too when the console's name
   follows it as at H'1A000. Which copy the boot ROM reads isn't known.

## Not done yet

- The MMU's multiple hit (two UTLB entries for one address): the manual makes it a reset (H'140); arqDC
  takes the first entry. Nor are the TLB's settings while AT is set compiled: the recompiler hands over
  to the interpreter until AT is cleared.
- The caches as caches and the pipeline's stalls (an instruction takes its issue clocks). The operand
  cache's RAM (CCR.ORA) is in: a disc's bootstrap keeps its stack there.
- Of the other on-chip modules (`src/sh4/sh4mod.inc`): the watchdog and the real-time clock counting,
  DMA transfers, the serial interfaces' receiving and their interrupts, ICR.IRLM (the IRL pins as four
  separate interrupts), NMI, the user break and the GPIO interrupt. The bus state controller with the
  refresh timer and port A, the clocks, the interrupt controller and the timer unit are in. A timer
  counts from its start, not from its prescaler's phase.
- Holly's other DMA engines (sort, PVR): their registers keep what is written, nothing moves. The ch2,
  Maple, GD and G2 DMAs move.
- Palette textures with the VQ bit, and the renderer on the GPU (milestone 3); the YUV converter
  converts each macroblock at once, taking no time; the software renderer isn't timed and draws a
  frame at a time.
- The AICA's own DMA and MIDI, the modem (the BIOS reads H'00600004 once) and the broadband adapter.
- Discs: a .cdi with CD-Text, and the drive's answer to H'71.
- Maple's other devices: the microphone, the camera and the other countries' keyboards. The VMU's own
  CPU (its games, played away from the console) and its buzzer aren't in: on the bus it is the storage,
  the screen and the clock.
