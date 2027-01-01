# The tests

## sh4test

The SH-4 interpreter against the SH-4 Software Manual: the examples of section 9 (DIV1's divisions,
MAC.L's table), the exceptions of section 5 (TRAPA, illegal and slot illegal instructions, address
errors, the FPU disabled, a manual reset when SR.BL is set), the delay slots, the register banks, RTE,
SLEEP and interrupts, the CCN's registers, the store queues and the operand cache's RAM, the other on-chip modules from the
SH7750 hardware manual (reset values, the refresh timer and its write keys, the timer unit's counting,
underflows and interrupts, the interrupt controller's priorities, a sleep woken by a timer, the clocks
from FRQCR, port A), and the FPU's rounding, exceptions, conversions, FSCA (a few of the chip's values,
rounding toward zero, its inexact and its trap, PR set), FIPR, FTRV and FSRRA (a few values, and their
cause bits and traps as measured on a console, PR set) and paired moves. It needs nothing outside the
repository.

## sh4sst

The interpreter against the SingleStepTests SH-4 set: for each of the SH-4's encodings, 500 runs of four
instructions from random states.

- Where: <https://github.com/SingleStepTests/sh4> (MIT), checked against commit
  `48975cb1a9569abb5a0cba587013ea54edf79100`. The `.json.bin` files are read as they are; there is no
  need to run its `transcode_json.py`. About 130 MB.
- Run: `sh4sst <folder>` for a line per file that doesn't match everywhere and the totals, `-v` for the
  first run of each kind that differs, `-a` for every failing run, `-q` for the totals alone.

The set was made with Reicast's interpreter, which is not the manual, so sh4sst sorts the runs that
differ (the comment at the top of `sh4sst.c` has the details):

- **float** and **flags**: within the set's own tolerance for floating point, or only FPSCR's flag and
  cause bits differ (the set sets none).
- **exception**: the manual asks for an exception the set doesn't take: a privileged instruction in user
  mode, an FPU instruction with SR.FD set, TRAPA (a NOP in the set), the FPU's own. Those for privilege
  and SR.FD are run again with SR.MD set and SR.FD clear, so the instruction is still checked.
- **set**: one of the set's departures from the manual, each with its reason and section: SLEEP,
  SR.RB in user mode, RTE's slot, FPSCR's reserved bits, DIV1 Rn,Rn, FCNVSD and FCNVDS with FPSCR.PR
  clear, and FIPR and FTRV sums done in single precision. For those last, sh4sst checks that this
  interpreter's result is the exact inner product's.
- **FAIL**: anything else. There are none now.

The last line has a hash of every state the interpreter left: x86-64 and AArch64 (static, under
qemu-aarch64) give the same one, `997908DF2EB9C41A` for the commit above. FSCA's file is all **flags**:
the same values as the set, which never raises FSCA's inexact.

## blockstest

The interpreter's blocks (`src/sh4/blocks.inc`) against the interpreter an instruction at a time: random programs,
each run on two machines from the same state, and after each the registers, the clock, the on-chip modules, the
store queues and the memory compared. The programs use every instruction, write over their own code, take
interrupts and exceptions, and have the MMU on for some; then loops that wait for something, and programs with
the tile accelerator on its thread. Last, random searches of the MMU's TLBs against ones that look at the entries
one by one. `blockstest <first> <count>` runs others than ctest's 20000. It needs nothing outside the repository.

## jittest

The recompilers against the interpreters, as blockstest doesn't run them: the SH-4's instructions that work on
registers alone, each in programs of its own and then mixed, and random programs for the sound ARM. Its build
stops when the recompiler has no code for such an instruction (`ARQ_DC_JIT_CHECK`). `jittest <SH-4 programs>
<sound ARM programs>` runs more than ctest does. It tests the host's own recompiler, so an AArch64 machine is
needed for that one.

## fscatest

FSCA (`src/sh4/sh4fipr.h`) against the sines a console's FSCA gives: `fscatest <file>`, the file being 32768
little-endian singles for the angles 0 to H'7FFF, rounding to nearest. All of them have to match, bit for
bit; ctest runs it when CMake was given `-DARQ_DC_FSCA=<file>`.

- The file: `fsca-table.bin`, found alongside Dreamcast BIOS files and said to be read from a console
  (SHA-1 `fecbdc990235dbbf382cd9abe6018994c8244b85`, 131072 bytes). Flycast has the same values built in.
  It isn't part of this repository.
- The last line has a hash of every result, sine and cosine, both rounding modes, all 65536 angles:
  `D3627B2D2F306315` on x86-64 and AArch64 (static, under qemu-aarch64).

## hollytest

Holly's interrupt controller, the SPG's timing and the system block's registers: the identity registers,
which bits each register keeps, the reset key, the video RAM's two paths; the interrupt levels from the
masks, clearing by writing 1, the external and error bits in SB_ISTNRM's top bits; and KallistiOS's video
modes (`hardware/video.c`): NTSC interlaced (fields of 263 and 262 lines of 858 clocks at 13.5 MHz), VGA
(525 lines at 27 MHz) and PAL interlaced (625 lines, 40 ms a frame), their vblank-in and vblank-out
interrupts, SPG_STATUS, and hblank every line. Then the tile accelerator: which parameters take 64 bytes
(KallistiOS's `dc/pvr.h`), each list's end-of-list interrupt, the error for a parameter other than a
vertex inside a strip, the CPU's words gathered into 32 bytes, and the texture paths by SB_LMMODE0; the
ch2 DMA's length, interrupt and registers after it; the Maple DMA's start (only with SB_MDEN set, not
again while it runs, and at each vblank-in with SB_MDTSEL set) and its end; a render's end; and the
GD-DMA from the system architecture manual (SB_GDAPRO's key and range, a start, the data moved in parts,
the last burst's padding and the end's interrupt, the illegal-address and overrun errors, SB_GDLEN 0,
SB_GDEN cleared, and a transfer towards the drive); and the light gun's latch, SPG_TRIGGER_POS taken at
the line the gun aims at and not before. It needs nothing outside the repository.

## coretest

The tile accelerator and the renderer, from Sega's System Architecture manual, with scenes sent the way
KallistiOS's pvr driver sends them (its polygon headers, vertices, sprites' and modifier volumes' layout,
and a region array like `pvr_init`'s) into a 640 by 480 frame buffer in 8888: each tile's first object
pointer block where Fig. 3-64's worked example puts it; the background; a triangle's edges (a sample on
a top or left edge in, on the others out); depth, culling and the strips' flat colour; Gouraud shading
at a point; twiddled and scanned 565 textures (their colours' low bits filled and zeroed), modulate, a
4-bit palette and VQ; translucent polygons sorted from the back, and the same pre-sorted; a
punch-through texture's alpha test; an inclusion volume in the intensity volume mode; the fog table;
565 with the halving scaler and the clip; an object list running into a second block; TA_ISP_LIMIT's
error; and two passes into the same tiles. It needs nothing outside the repository.

## aicatest

The AICA's timers and interrupts, from Sega's AICA manual: the timers counting a step every 2 ^ TxCTL
samples and raising their interrupts going from H'FF to 0, the one-sample interrupt, SCIRE and MCIRE,
the main CPU's line from MCIEB, the levels from SCILV0-2 (sources 7-10 sharing bit 7) read in L and
ended by M, the data interrupt as the only bit a write to SCIPD sets, and RP; the ARM's clock against
the machine's; and the ARM running KallistiOS's timer (`sound/arm/crt0.s` and `aica.c`, hand-assembled):
held in reset by ARMRST, then let go, it counts 4410 FIQs of timer A in a second, and stops when held
again. The real-time clock, from the system architecture manual (4.2.3.1): protected until EN is set,
written lower half first, protected again by the upper half, counting seconds. Then the sound, against
the AICA manual: 16-bit PCM looped (LSA to LEA, the loop flag LP, the position CA, the envelope's phase
SGC) and its release taking the table's time; an octave down giving the samples between; ADPCM decoded
by the manual's formula and Table 2 (the first codes' values and the quantized width after them, and
the end at LEA); a decay's time from its table; the DSP's memory format (the floating pack and unpack
of a few values), a two-step program sending MIXS to EFREG and out through EFSDL, and CD-DA through
EXTS to both sides. It needs nothing outside the repository.

## flashtest

The flash against AMD's Am29LV001B datasheet (publication 21557): reads as an array, the unlock cycles
and autoselect (the maker and device codes), a byte programmed (only clearing bits, the status during
the program: DQ7 inverted, DQ6 toggling), unlock bypass, a sector erase (the sector erase timer on DQ3,
another sector added in its window and one after it ignored, every byte ones after), erase suspend
(the other sectors reading) and resume, an erase broken off in its timer, a broken unlock sequence, a
chip erase, and reset. It needs nothing outside the repository.

## mapletest

The Maple DMA and a standard controller, with a DMA list built as KallistiOS's `maple_queue.c` builds
one and the replies read as its drivers read them: the device information (`maple_devinfo_t`), the
condition (`cont_cond_t`, the buttons a 0 when pressed), H'FFFFFFFF for a port with nothing and for a
unit the controller hasn't, the replies for an unsupported function and an unknown command, nothing
sent past the last transfer, and the bus's time. Then the other devices, against Sega's "Maple Bus 1.0"
specifications for each: every device's identity (its functions, function data, area, direction,
currents and sockets); the VMU's storage (the media information, a new VMU's system block and FAT, a
block read, a write in its four phases and the file errors for a phase out of order, a block out of
range and a write broken off), its screen (a write, the contrast, a reset) and its clock (read, set,
refused when wrong); the vibration pack's and the fishing controller's sources, settings and auto-stop
times, the settings they refuse, and the levels the shaking takes; each pad's, stick's and wheel's read
data (the racing wheel's directions, the fishing stick's margin); the mouse's movement and wheel; the
keyboard's keys in the order they went down, its rollover and its lamps; and the gun's light-gun mode,
transfers skipped while it has the line. It needs nothing outside the repository.

## The manuals

The SH-4's are Renesas's, free from renesas.com:

- SH-4 Software Manual, REJ09B0318-0600 (Rev. 6.00, September 2006): the instructions, the exceptions,
  the FPU.
- SH7750, SH7750S, SH7750R Group User's Manual: Hardware, R01UH0456EJ0702 (Rev. 7.02): the on-chip
  modules, the store queues, the bus.

The SH7091 in the Dreamcast, NAOMI and Atomiswave is an SH7750 with FSCA and FSRRA added.

The AICA's is Sega's "AICA (FQ8005) Sound-block User's Manual" Ver. 1.00 (July 1997), an English
transcription of which is on Sega Retro (segaretro.org, `AICA_E.pdf`): the register map, the timers,
the interrupts, ARMRST, L and M (`docs/OPEN.md` 17 for where KallistiOS's drivers say otherwise).

## screentest

Whether the frame buffer the output reads was written since a render, which the GPU renderer asks before
it shows its own picture of it: nothing written, a render to a texture that starts in the 4 KB page the
screen ends in, writes into the screen, progressive and interlaced. It needs nothing outside the
repository.

## gdromtest

The GD-ROM drive against Sega's SPI specification, with a made-up GD-ROM: the ATA registers (the
signature, nIEN, SET FEATURES, IDENTIFY, an aborted command), the packet flow (DRQ for the packet, busy,
the data a block at a time with its interrupt, the final status), REQ_STAT, REQ_MODE and SET_MODE,
REQ_ERROR's sense, GET_TOC of both areas and REQ_SES, CD_READ by PIO and by DMA with the data selects
and the wrong-type and bad-address errors, the parts of a CD-ROM XA's Form 1 and Form 2 sectors each
read type takes, CD_PLAY with GET_SCD's subchannel Q and play's end, CD_SEEK,
and the timing `docs/OPEN.md` 21 chooses. It needs nothing outside the repository.

## gdimagetest

The disc image reader: it writes a GD-ROM as a `.gdi` (a track of whole sectors, an audio track whose
file name has a space, a high-density track of 2048-byte sectors), an `.m3u`, and a CD in two sessions
as a version 2 `.cdi` (an audio track with 16 bytes of subchannel a sector, a Mode 2 track of 2336-byte
sectors with its pregap, a Form 1 track of 2048-byte ones) in the folder it is given (ctest gives
`gdimagetest-disc` in the build folder). It checks the tables of contents and the sectors, with the
headers made for those that keep only the user data.

## biostest

arqDC's own boot ROM (`src/bios`), used without a `dc_boot.bin`: its font and the VMU's symbols are unpacked and drawn, a word one
game reads out of it is in its place, and with no disc it starts, sets the addresses of the services games
call and shows its menu, where a language is chosen that the flash then has, and which a game's call goes
back to. With a disc made up by the test, the drive gets a request's command in the first service call after
it, a stream by DMA comes part by part, and one more part than it has is refused. That disc can't start, so
after a reset the logo shows while it is tried, and then the menu. It needs nothing outside the repository.

## drawntest

A render to the screen that is only on the GPU: video RAM gets it at the console's first read or write
there, with the registers it was drawn with, and once; and again after a state from before that, but not
after one from since. A state made to be loaded later has the picture. It needs nothing outside the
repository.

## elantest

What the NAOMI 2's Elan hands the tile accelerator for a model's textured triangle, with the Shadow and
Volume bits the model's, the shape's, both or neither: the parameters' size, the object list's entry and
where each corner is.

## gputest

The GPU renderer's textures as it keeps them between renders, without a GPU: a scene of thousands is
found again by the next render, what isn't used is let go, and a broken scene's textures and special
programs stop at a limit. Built with the GPU renderer.
