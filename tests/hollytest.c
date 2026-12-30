/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// hollytest: Holly's interrupt controller, the SPG's timing and the registers' bits, against what
// KallistiOS's drivers expect of them (src/holly/holly.h says where those come from); the GD-DMA's
// registers against the system architecture manual.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "holly/holly.h"

static uint64_t now;
static unsigned irl, resets, ch2;
#define HOLLY_NOW(H) now
#define HOLLY_IRL(H, level) (irl = (level))
#define HOLLY_SCHEDULE(H) ((void) 0)
#define HOLLY_SYSTEM_RESET(H) (++resets)
#define HOLLY_CH2_DMA(H) (++ch2)
#define HOLLY_PVR_DMA(H) true
#define HOLLY_SORT_DMA(H) 0u
static unsigned mapleDmas;
#define HOLLY_MAPLE_DMA(H) (++mapleDmas, 5000u)
static struct HollyCore core;
#define HOLLY_RENDER(H) hollyRender(H, &core)
static unsigned gdDmas;
#define HOLLY_GD_DMA(H) (++gdDmas)
static unsigned g2Dmas, g2Channel;
#define HOLLY_G2_DMA(H, c) (++g2Dmas, g2Channel = (c), 1000u)
#include "holly/holly.inc"

static int checks, failures;

static void check(int line, const char* what, uint64_t got, uint64_t want) {
	++checks;
	if (got != want) {
		++failures;
		printf("line %d: %s: %llX, should be %llX\n", line, what, (unsigned long long) got, (unsigned long long) want);
	}
}
#define CHECK(what, got, want) check(__LINE__, what, got, want)

static uint32_t sbRead(struct Holly* H, uint32_t r) {
	uint32_t v = 0xDEADBEEF;
	CHECK("a register we know", hollySbRead(H, r, &v), 1);
	return v;
}

static uint32_t pvrRead(struct Holly* H, uint32_t r) {
	uint32_t v = 0xDEADBEEF;
	hollyPvrRead(H, r, &v);
	return v;
}

// Run Holly's events up to the clock t.
static void runTo(struct Holly* H, uint64_t t) {
	while (H->nextEvent <= t) {
		now = H->nextEvent;
		hollyEvents(H);
	}
	now = t;
}

// When the next field begins, in the SPG's clocks (the CPU's times 27, exact); now is then the CPU's
// clock it begins on.
static uint64_t nextField(struct Holly* H) {
	uint64_t fields = H->fields;
	while (H->fields == fields) {
		now = H->nextEvent;
		hollyEvents(H);
	}
	return H->lineStart;
}

static void testRegisters(struct Holly* H) {
	now = 0;
	hollyReset(H);
	CHECK("SB_SBREV", sbRead(H, SB_SBREV), 0x0B);
	CHECK("SB_G2ID", sbRead(H, SB_G2ID), 0x12);
	CHECK("PVR ID", pvrRead(H, PVR_ID), 0x17FD11DB);
	CHECK("PVR revision", pvrRead(H, PVR_REVISION), 0x11);
	CHECK("SB_FFST: the FIFOs empty", sbRead(H, SB_FFST), 0);
	CHECK("no interrupt", irl, 0);
	hollySbWrite(H, SB_SBREV, 0);
	CHECK("SB_SBREV is read only", sbRead(H, SB_SBREV), 0x0B);
	hollySbWrite(H, SB_C2DSTAT, 0xFFFFFFFF);
	CHECK("SB_C2DSTAT keeps bits 5-25, bit 28 set", sbRead(H, SB_C2DSTAT), 0x13FFFFE0);
	hollySbWrite(H, SB_MSYS, 0xFFFFFFFF);
	CHECK("SB_MSYS's bits", sbRead(H, SB_MSYS), 0xFFFF130F);
	hollySbWrite(H, SB_ADSTAG + SB_G2_CHANNEL * 2 + SB_G2_LEN, 0xFFFFFFFF);
	CHECK("a G2 channel's length", sbRead(H, SB_ADSTAG + SB_G2_CHANNEL * 2 + SB_G2_LEN), 0x81FFFFE0);
	uint32_t v;
	CHECK("an address with no register", hollySbRead(H, 0x0F0, &v), 0);
	hollySbWrite(H, SB_G2APRO, 0x4659007F);
	CHECK("SB_G2APRO reads as 0", sbRead(H, SB_G2APRO), 0);
	hollySbWrite(H, SB_SFRES, 0x1234);
	CHECK("SB_SFRES without its key", resets, 0);
	hollySbWrite(H, SB_SFRES, 0x7611);
	CHECK("SB_SFRES with its key", resets, 1);
	// the video RAM's two paths
	CHECK("32-bit path, bank 0, word 0", hollyVram32(0), 0);
	CHECK("32-bit path, bank 0, word 1", hollyVram32(4), 8);
	CHECK("32-bit path, bank 1, word 0", hollyVram32(0x400000), 4);
	CHECK("32-bit path, bank 1, word 1, byte 3", hollyVram32(0x400007), 15);
	CHECK("32-bit path, bank 0's last word", hollyVram32(0x3FFFFC), 0x7FFFF8);
}

static void testInterrupts(struct Holly* H) {
	now = 0;
	hollyReset(H);
	hollyRaise(H, HOLLY_INT_VBLANK_IN);
	CHECK("masked: no level", irl, 0);
	CHECK("but SB_ISTNRM has it", sbRead(H, SB_ISTNRM), 1u << 3);
	hollySbWrite(H, SB_IML2NRM, 1u << 3);
	CHECK("unmasked at level 2", irl, 2);
	hollySbWrite(H, SB_IML6NRM, 1u << 3);
	CHECK("the highest level wins", irl, 6);
	hollySbWrite(H, SB_ISTNRM, 1u << 4);
	CHECK("writing another bit leaves it", irl, 6);
	hollySbWrite(H, SB_ISTNRM, 1u << 3);
	CHECK("a 1 clears it", irl, 0);
	CHECK("SB_ISTNRM empty", sbRead(H, SB_ISTNRM), 0);
	hollyExternal(H, HOLLY_INT_GDROM, true);
	CHECK("SB_ISTNRM bit 30: SB_ISTEXT has something", sbRead(H, SB_ISTNRM), 1u << 30);
	hollySbWrite(H, SB_IML4EXT, 1);
	CHECK("the GD-ROM at level 4", irl, 4);
	hollySbWrite(H, SB_ISTEXT, 1);
	CHECK("SB_ISTEXT isn't cleared by writing it", sbRead(H, SB_ISTEXT), 1);
	hollyExternal(H, HOLLY_INT_GDROM, false);
	CHECK("cleared at the device", irl, 0);
	hollyRaise(H, 0x200 | 13);
	CHECK("SB_ISTNRM bit 31: SB_ISTERR has something", sbRead(H, SB_ISTNRM), 1u << 31);
	hollySbWrite(H, SB_IML6ERR, 1u << 13);
	CHECK("an error at level 6", irl, 6);
	hollySbWrite(H, SB_ISTERR, 1u << 13);
	CHECK("SB_ISTERR cleared by a 1", irl, 0);
}

// KallistiOS's video modes (hardware/video.c): SPG_LOAD = scanlines << 16 | clocks; SPG_CONTROL 0x100,
// | 0x10 interlaced, | 0x80 PAL or 0x40 NTSC; FB_R_CTRL bit 23 for VGA; SPG_VBLANK_INT = 21 << 16 | 260
// (VGA: 260 << 1).
static void setMode(struct Holly* H, uint32_t scanlines, uint32_t clocks, uint32_t control, bool vga) {
	hollyPvrWrite(H, PVR_FB_R_CTRL, vga ? 1u << 23 : 0);
	hollyPvrWrite(H, PVR_SPG_CONTROL, control);
	hollyPvrWrite(H, PVR_SPG_LOAD, scanlines << 16 | clocks);
	hollyPvrWrite(H, PVR_SPG_VBLANK_INT, 21u << 16 | (vga ? 520 : 260));
	hollyPvrWrite(H, PVR_SPG_VBLANK, 516u | 36u << 16);
}

static void testSpg(struct Holly* H) {
	now = 0;
	hollyReset(H);
	// NTSC interlaced: 858 clocks of 13.5 MHz a line, fields of 263 and 262 lines (59.94 Hz)
	setMode(H, 524, 857, 0x150, false);
	uint64_t start = nextField(H);
	if (H->field != 0) {
		start = nextField(H);
	}
	CHECK("NTSC: the field is 0", H->field, 0);
	uint64_t one = nextField(H);
	CHECK("NTSC: then field 1", H->field, 1);
	uint64_t two = nextField(H);
	CHECK("NTSC: field 0, 263 lines", one - start, 263ull * 858 * 400);
	CHECK("NTSC: a frame, 525 lines", two - start, 525ull * 858 * 400);
	// the vblank-in interrupt on the field's line 260
	hollySbWrite(H, SB_ISTNRM, 0xFFFFFFFF);
	uint64_t line = (858ull * 400) / 27, at = now;
	runTo(H, at + 259 * line);
	CHECK("NTSC: no vblank-in by line 259", sbRead(H, SB_ISTNRM) & 8, 0);
	runTo(H, at + 261 * line);
	CHECK("NTSC: vblank-in at line 260", sbRead(H, SB_ISTNRM) & 8, 8);
	CHECK("NTSC: SPG_STATUS's line", pvrRead(H, PVR_SPG_STATUS) & 0x3FF, 260);
	CHECK("NTSC: blanking (frame line 520 is past 516)", (pvrRead(H, PVR_SPG_STATUS) >> 13) & 1, 1);

	// VGA: 858 clocks of 27 MHz, 525 lines, not interlaced (59.94 Hz)
	setMode(H, 524, 857, 0x100, true);
	start = nextField(H);
	one = nextField(H);
	CHECK("VGA: 525 lines", one - start, 525ull * 858 * 200);
	CHECK("VGA: no field number", H->field, 0);
	hollySbWrite(H, SB_ISTNRM, 0xFFFFFFFF);
	line = (858ull * 200) / 27;
	runTo(H, now + 521 * line);
	CHECK("VGA: vblank-in at line 520", sbRead(H, SB_ISTNRM) & 8, 8);
	CHECK("VGA: vblank-out at line 21", sbRead(H, SB_ISTNRM) & 16, 16);

	// PAL interlaced: 864 clocks of 13.5 MHz, 625 lines in two fields (50 Hz)
	setMode(H, 624, 863, 0x190, false);
	start = nextField(H);
	nextField(H);
	two = nextField(H);
	CHECK("PAL: two fields, 625 lines", two - start, 625ull * 864 * 400);
	CHECK("PAL: two fields are 40 ms", (two - start) / 27, 8000000);

	// hblank-in every line (SPG_HBLANK_INT bits 12-13 = 2)
	hollyPvrWrite(H, PVR_SPG_HBLANK_INT, 2u << 12);
	hollySbWrite(H, SB_ISTNRM, 0xFFFFFFFF);
	runTo(H, now + 2 * (864ull * 400) / 27);
	CHECK("hblank-in every line", sbRead(H, SB_ISTNRM) & 32, 32);
}

// The light gun's latch: armed for a line and a place in it, SPG_TRIGGER_POS takes them when that
// line comes, once
static void testGunLatch(struct Holly* H) {
	now = 0;
	hollyReset(H);
	setMode(H, 524, 857, 0x100, true);  // VGA
	nextField(H);
	uint64_t line = (858ull * 200) / 27, at = now;
	H->gunLatch = 0x80000000u | 100u << 16 | 300;
	runTo(H, at + 90 * line);
	CHECK("gun: not yet at line 90", pvrRead(H, PVR_SPG_TRIGGER_POS), 0);
	runTo(H, at + 110 * line);
	CHECK("gun: latched at line 100", pvrRead(H, PVR_SPG_TRIGGER_POS), 100u << 16 | 300);
	CHECK("gun: once", H->gunLatch, 0);
}

// A 32-byte block into the tile accelerator's FIFO, its first word pcw.
static void taBlock(struct Holly* H, uint32_t pcw) {
	uint32_t block[8] = { pcw };
	hollyTaInput(H, 0x10000000, block);
}

static uint32_t listEnds(struct Holly* H) {
	uint32_t v = sbRead(H, SB_ISTNRM) & (1u << 7 | 1u << 8 | 1u << 9 | 1u << 10 | 1u << 21);
	hollySbWrite(H, SB_ISTNRM, v);
	return v;
}

// The tile accelerator following its lists: which parameters take 64 bytes (KallistiOS's pvr.h), and
// each list's end-of-list interrupt.
static void testTa(struct Holly* H) {
	now = 0;
	hollyReset(H);
	hollyPvrWrite(H, PVR_TA_NEXT_OPB_INIT, 0x123400);
	hollyPvrWrite(H, PVR_TA_ISP_BASE, 0x5600);
	hollyPvrWrite(H, PVR_TA_LIST_INIT, 0x80000000);
	CHECK("TA_LIST_INIT: TA_NEXT_OPB from TA_NEXT_OPB_INIT", pvrRead(H, PVR_TA_NEXT_OPB), 0x123400);
	CHECK("TA_LIST_INIT: TA_ITP_CURRENT from TA_ISP_BASE", pvrRead(H, PVR_TA_ITP_CURRENT), 0x5600);
	// opaque: a packed-colour polygon, three 32-byte vertices
	taBlock(H, 0x80000000);
	taBlock(H, 0xE0000000);
	taBlock(H, 0xE0000000);
	taBlock(H, 0xF0000000);
	CHECK("opaque: no end yet", listEnds(H), 0);
	taBlock(H, 0);
	CHECK("opaque: its end", listEnds(H), 1u << 7);
	// translucent, textured with floating colour: 64-byte vertices, whose second half isn't a parameter
	taBlock(H, 0x82000000 | 0x10 | 0x08);
	taBlock(H, 0xF0000000);
	taBlock(H, 0);
	CHECK("64-byte vertex: its second half passed over", listEnds(H), 0);
	taBlock(H, 0);
	CHECK("translucent: its end", listEnds(H), 1u << 9);
	// punch-through, textured intensity with an offset colour: a 64-byte header, 32-byte vertices
	taBlock(H, 0x84000000 | 0x20 | 0x08 | 0x04);
	taBlock(H, 0);
	CHECK("64-byte header: its second half passed over", listEnds(H), 0);
	taBlock(H, 0xF0000000);
	taBlock(H, 0);
	CHECK("punch-through: its end", listEnds(H), 1u << 21);
	// two volumes, intensity: a 64-byte header; not textured, so 32-byte vertices
	taBlock(H, 0x80000000 | 0x40 | 0x20);
	taBlock(H, 0);
	taBlock(H, 0xF0000000);
	taBlock(H, 0);
	CHECK("two volumes: 64-byte header, 32-byte vertices", listEnds(H), 1u << 7);
	// opaque modifier volumes: a 32-byte header, 64-byte triangles
	taBlock(H, 0x81000000);
	taBlock(H, 0xE0000000);
	taBlock(H, 0);
	CHECK("modifier volume: 64-byte triangles", listEnds(H), 0);
	taBlock(H, 0);
	CHECK("opaque modifier volumes: their end", listEnds(H), 1u << 8);
	// a sprite in the translucent list: 64-byte corners
	taBlock(H, 0xA2000000);
	taBlock(H, 0xF0000000);
	taBlock(H, 0);
	CHECK("sprite: 64-byte corners", listEnds(H), 0);
	taBlock(H, 0);
	CHECK("sprite's list: its end", listEnds(H), 1u << 9);
	// a polygon in a list carries on that list, whatever its own list field says
	taBlock(H, 0x83000000);
	taBlock(H, 0x80000000);
	taBlock(H, 0);
	CHECK("the list's first polygon picks it", listEnds(H), 1u << 10);
	// type 3 isn't a parameter, and the manual names no error for it
	hollySbWrite(H, SB_ISTERR, 0xFFFFFFFF);
	taBlock(H, 0x60000000);
	CHECK("type 3: nothing", sbRead(H, SB_ISTERR) & 16, 0);
	// a parameter other than a vertex in a strip that hasn't ended: the illegal parameter error
	taBlock(H, 0x80000000);
	taBlock(H, 0xE0000000);
	taBlock(H, 0x80000000);
	CHECK("an open strip: SB_ISTERR bit 4", sbRead(H, SB_ISTERR) & 16, 16);
	hollySbWrite(H, SB_ISTERR, 0xFFFFFFFF);
	taBlock(H, 0);
	listEnds(H);
	// the CPU's word writes are gathered into 32 bytes
	for (unsigned i = 0; i < 8; ++i) {
		hollyTaWrite(H, 0x10000000 + 4 * i, 4, i == 0 ? 0x80000000 : 0);
	}
	for (unsigned i = 0; i < 7; ++i) {
		hollyTaWrite(H, 0x10000000 + 4 * i, 4, 0);
	}
	CHECK("seven words of the end: nothing", listEnds(H), 0);
	hollyTaWrite(H, 0x1000001C, 4, 0);
	CHECK("the eighth: the end", listEnds(H), 1u << 7);
	// the direct paths to texture memory: SB_LMMODE0 picks the 64-bit path or the 32-bit one
	uint32_t block[8] = { 0x11111111, 0x22222222 };
	hollyTaInput(H, 0x11000100, block);
	CHECK("64-bit path: as it is", H->vram[0x104], 0x22);
	hollySbWrite(H, SB_LMMODE0, 1);
	hollyTaInput(H, 0x11400100, block);
	CHECK("32-bit path: bank 1, interleaved", H->vram[hollyVram32(0x400104)], 0x22);
	CHECK("32-bit path: word 1 is 8 bytes on", hollyVram32(0x400104), 0x20C);
	hollyTaWrite(H, 0x11400200, 4, 0x33333333);
	CHECK("a word by the 32-bit path", H->vram[hollyVram32(0x400200)], 0x33);
}

// The ch2 DMA's timing and registers, and a render's end.
static void testDma(struct Holly* H) {
	now = 0;
	hollyReset(H);
	hollySbWrite(H, SB_C2DSTAT, 0x11000020);
	hollySbWrite(H, SB_C2DLEN, 0x400);
	hollySbWrite(H, SB_C2DST, 1);
	CHECK("ch2: running", sbRead(H, SB_C2DST), 1);
	runTo(H, 0x400 / 4 + 15);
	CHECK("ch2: not yet done", sbRead(H, SB_ISTNRM) & (1u << 19), 0);
	CHECK("ch2: not yet moved", ch2, 0);
	runTo(H, 0x400 / 4 + 16);
	CHECK("ch2: moved once", ch2, 1);
	CHECK("ch2: its interrupt", sbRead(H, SB_ISTNRM) & (1u << 19), 1u << 19);
	CHECK("ch2: SB_C2DST back to 0", sbRead(H, SB_C2DST), 0);
	CHECK("ch2: SB_C2DLEN 0", sbRead(H, SB_C2DLEN), 0);
	CHECK("ch2: a texture path counts up", sbRead(H, SB_C2DSTAT), 0x11000420);
	hollySbWrite(H, SB_C2DSTAT, 0x10000000);
	hollySbWrite(H, SB_C2DLEN, 0x20);
	hollySbWrite(H, SB_C2DST, 1);
	runTo(H, now + 0x20 / 4 + 16);
	CHECK("ch2: the FIFO stays", sbRead(H, SB_C2DSTAT), 0x10000000);
	// the Maple DMA: only with SB_MDEN set; SB_MDST reads 1 until its end (the stub's 5000 clocks)
	hollySbWrite(H, SB_MDST, 1);
	CHECK("Maple: not enabled, not started", mapleDmas, 0);
	hollySbWrite(H, SB_MDEN, 1);
	hollySbWrite(H, SB_MDST, 1);
	CHECK("Maple: started", mapleDmas, 1);
	CHECK("Maple: SB_MDST 1 while it runs", sbRead(H, SB_MDST), 1);
	hollySbWrite(H, SB_MDST, 1);
	CHECK("Maple: not started again while it runs", mapleDmas, 1);
	uint64_t mapleAt = now;
	runTo(H, mapleAt + 4999);
	CHECK("Maple: not yet done", sbRead(H, SB_ISTNRM) & (1u << 12), 0);
	runTo(H, mapleAt + 5000);
	CHECK("Maple: its end's interrupt", sbRead(H, SB_ISTNRM) & (1u << 12), 1u << 12);
	CHECK("Maple: SB_MDST back to 0", sbRead(H, SB_MDST), 0);
	// SB_MDTSEL 1: a start at each vblank-in (here line 100), two fields from a field's start
	hollyPvrWrite(H, PVR_SPG_VBLANK_INT, 100);
	nextField(H);
	hollySbWrite(H, SB_MDTSEL, 1);
	nextField(H);
	CHECK("Maple: started by the first field's vblank-in", mapleDmas, 2);
	nextField(H);
	CHECK("Maple: and the second's", mapleDmas, 3);
	hollySbWrite(H, SB_MDTSEL, 0);
	hollySbWrite(H, SB_ISTNRM, 0xFFFFFFFF);
	hollyPvrWrite(H, PVR_STARTRENDER, 0xFFFFFFFF);
	runTo(H, now + HOLLY_RENDER_CLOCKS - 1);
	CHECK("render: not yet done", sbRead(H, SB_ISTNRM) & 7, 0);
	runTo(H, now + 1);
	CHECK("render: the video's, the ISP's and the TSP's ends", sbRead(H, SB_ISTNRM) & 7, 7);
}

// The GD-DMA: SB_GDAPRO's key and range, a start, the machine moving the data in parts, the last
// burst's padding and the end's interrupt, the errors, and a transfer the other way.
static void testGdDma(struct Holly* H) {
	now = 0;
	hollyReset(H);
	gdDmas = 0;
	CHECK("GDAPRO: no range at power-on (write only: as kept)", HOLLY_SB(H, SB_GDAPRO), 0x7F00);
	hollySbWrite(H, SB_GDAPRO, 0x0000407F);
	CHECK("GDAPRO: not without its key", HOLLY_SB(H, SB_GDAPRO), 0x7F00);
	hollySbWrite(H, SB_GDAPRO, 0x8843407F);
	CHECK("GDAPRO: with its key", HOLLY_SB(H, SB_GDAPRO), 0x407F);
	CHECK("GDAPRO: reads 0", sbRead(H, SB_GDAPRO), 0);

	hollySbWrite(H, SB_GDSTAR, 0x0C008000);
	hollySbWrite(H, SB_GDLEN, 100);
	hollySbWrite(H, SB_GDDIR, 1);
	hollySbWrite(H, SB_GDST, 1);
	CHECK("not started without GDEN", sbRead(H, SB_GDST) | gdDmas, 0);
	hollySbWrite(H, SB_GDEN, 1);
	hollySbWrite(H, SB_GDST, 1);
	CHECK("started", sbRead(H, SB_GDST), 1);
	CHECK("the machine told", gdDmas, 1);
	uint32_t a, padFrom = 0, padding = 99;
	CHECK("wants all of it", hollyGdWants(H, &a), 100);
	CHECK("at the start", a, 0x0C008000);
	CHECK("a part moved", hollyGdMoved(H, 60, &padFrom, &padding), 1);
	CHECK("no padding yet", padding, 0);
	CHECK("GDLEND counts up", sbRead(H, SB_GDLEND), 60);
	CHECK("GDSTARD moves on", sbRead(H, SB_GDSTARD), 0x0C00803C);
	CHECK("the rest wanted", hollyGdWants(H, &a), 40);
	CHECK("not ended", sbRead(H, SB_ISTNRM) & (1u << 14), 0);
	hollyGdMoved(H, 40, &padFrom, &padding);
	CHECK("the last burst padded from its end", padFrom, 0x0C008064);
	CHECK("to 32 bytes", padding, 28);
	CHECK("GDSTARD after the burst", sbRead(H, SB_GDSTARD), 0x0C008080);
	CHECK("ended", sbRead(H, SB_GDST), 0);
	CHECK("the end's interrupt", sbRead(H, SB_ISTNRM) & (1u << 14), 1u << 14);
	CHECK("GDEN stays", sbRead(H, SB_GDEN), 1);
	CHECK("nothing more wanted", hollyGdWants(H, &a), 0);

	// a start below the range: the illegal-address error, GDEN cleared
	hollySbWrite(H, SB_ISTNRM, 0xFFFFFFFF);
	hollySbWrite(H, SB_GDAPRO, 0x8843507F);
	hollySbWrite(H, SB_GDSTAR, 0x0C000000);
	hollySbWrite(H, SB_GDST, 1);
	CHECK("illegal: not started", sbRead(H, SB_GDST), 0);
	CHECK("illegal: SB_ISTERR bit 12", sbRead(H, SB_ISTERR) & (3u << 12), 1u << 12);
	CHECK("illegal: GDEN cleared", sbRead(H, SB_GDEN), 0);
	hollySbWrite(H, SB_ISTERR, 0xFFFFFFFF);

	// running out of the range: the overrun error
	hollySbWrite(H, SB_GDAPRO, 0x88434040);
	hollySbWrite(H, SB_GDEN, 1);
	hollySbWrite(H, SB_GDSTAR, 0x0C0FFFE0);
	hollySbWrite(H, SB_GDLEN, 64);
	hollySbWrite(H, SB_GDST, 1);
	CHECK("overrun: started", sbRead(H, SB_GDST), 1);
	CHECK("overrun: stops", hollyGdMoved(H, 32, &padFrom, &padding), 0);
	CHECK("overrun: SB_ISTERR bit 13", sbRead(H, SB_ISTERR) & (3u << 12), 1u << 13);
	CHECK("overrun: GDST and GDEN cleared", sbRead(H, SB_GDST) | sbRead(H, SB_GDEN), 0);
	hollySbWrite(H, SB_ISTERR, 0xFFFFFFFF);

	// SB_GDLEN 0 is 32 MB; GDEN cleared stops it
	hollySbWrite(H, SB_GDAPRO, 0x8843407F);
	hollySbWrite(H, SB_GDEN, 1);
	hollySbWrite(H, SB_GDSTAR, 0x0C010000);
	hollySbWrite(H, SB_GDLEN, 0);
	hollySbWrite(H, SB_GDST, 1);
	CHECK("GDLEN 0: 32 MB", hollyGdWants(H, &a), 0x02000000);
	hollySbWrite(H, SB_GDEN, 0);
	CHECK("GDEN cleared: stopped", sbRead(H, SB_GDST), 0);

	// to the drive (GDDIR 0): the drive takes no data from it, so it ends at once
	gdDmas = 0;
	hollySbWrite(H, SB_GDEN, 1);
	hollySbWrite(H, SB_GDDIR, 0);
	hollySbWrite(H, SB_GDLEN, 32);
	hollySbWrite(H, SB_GDST, 1);
	CHECK("to the drive: ended", sbRead(H, SB_GDST), 0);
	CHECK("to the drive: its interrupt", sbRead(H, SB_ISTNRM) & (1u << 14), 1u << 14);
	CHECK("to the drive: nothing for the machine", gdDmas, 0);
}

// The G2 DMA: a start only with SB_ADEN; the machine told; its end after the machine's time, the
// counters moved on, SB_ADEN cleared by SB_ADLEN's bit 31, the interrupt
static void testG2Dma(struct Holly* H) {
	now = 0;
	hollyReset(H);
	g2Dmas = 0;
	uint32_t c1 = SB_ADSTAG + SB_G2_CHANNEL;
	hollySbWrite(H, c1 + SB_G2_STAG, 0x00800000);
	hollySbWrite(H, c1 + SB_G2_STAR, 0x0C010000);
	hollySbWrite(H, c1 + SB_G2_LEN, 0x80000400);
	hollySbWrite(H, c1 + SB_G2_ST, 1);
	CHECK("G2: not started without SB_ADEN", g2Dmas, 0);
	hollySbWrite(H, c1 + SB_G2_EN, 1);
	hollySbWrite(H, c1 + SB_G2_ST, 1);
	CHECK("G2: started", sbRead(H, c1 + SB_G2_ST), 1);
	CHECK("G2: the machine told, channel 1", g2Dmas * 16 + g2Channel, 0x11);
	runTo(H, 999);
	CHECK("G2: not ended before its time", sbRead(H, c1 + SB_G2_ST), 1);
	runTo(H, 1000);
	CHECK("G2: ended", sbRead(H, c1 + SB_G2_ST), 0);
	CHECK("G2: its interrupt", sbRead(H, SB_ISTNRM) >> HOLLY_INT_EXT1_DMA & 1, 1);
	CHECK("G2: SB_ADEN cleared (bit 31)", sbRead(H, c1 + SB_G2_EN), 0);
	CHECK("G2: the G2 counter moved on", sbRead(H, SB_ADSTAGD + 0x10), 0x00800400);
	CHECK("G2: the system's", sbRead(H, SB_ADSTAGD + 0x14), 0x0C010400);
}

// A region array of 640 by 480 in eight passes, column by column: every tile is drawn, and a scene has them all
static void testRegions(struct Holly* H) {
	enum { REGION = 0x100000, FRAME = 0x200000, ACROSS = 20, DOWN = 15, PASSES = 8 };
	now = 0;
	hollyReset(H);
	uint32_t a = REGION;
	for (unsigned i = 0; i < ACROSS * DOWN * PASSES; ++i) {
		unsigned pass = i % PASSES, x = i / PASSES / DOWN, y = i / PASSES % DOWN;
		uint32_t entry[6] = { x << 2 | y << 8 | (pass ? 0x40000000 : 0) | (pass < PASSES - 1 ? 0x10000000 : 0),
		                      0x80000000, 0x80000000, 0x80000000, 0x80000000, 0x80000000 };
		entry[0] |= i == ACROSS * DOWN * PASSES - 1 ? 0x80000000 : 0;
		for (unsigned w = 0; w < 6; ++w, a += 4) {
			memcpy(H->vram + hollyVram32(a), &entry[w], 4);
		}
	}
	hollyPvrWrite(H, PVR_FPU_PARAM_CFG, 0x0027DF77);
	hollyPvrWrite(H, PVR_REGION_BASE, REGION);
	hollyPvrWrite(H, PVR_FB_W_CTRL, 1);
	hollyPvrWrite(H, PVR_FB_W_LINESTRIDE, 640 * 2 / 8);
	hollyPvrWrite(H, PVR_FB_W_SOF1, FRAME);
	hollyPvrWrite(H, PVR_FB_X_CLIP, 639 << 16);
	hollyPvrWrite(H, PVR_FB_Y_CLIP, 479 << 16);
	hollyPvrWrite(H, PVR_SCALER_CTL, 0x400);
	for (uint32_t i = 0; i < 640 * 480 * 2; ++i) {
		H->vram[hollyVram32(FRAME + i)] = 0xFF;
	}
	hollyRender(H, &core);
	unsigned undrawn = 0;
	for (uint32_t i = 0; i < 640 * 480 * 2; i += 2) {
		undrawn += H->vram[hollyVram32(FRAME + i)] == 0xFF;
	}
	CHECK("eight passes: every pixel drawn", undrawn, 0);
	struct HollyScene scene = { 0 };
	hollyScene(H, &core, &scene);
	CHECK("eight passes: the scene's width", scene.width, 640);
	CHECK("eight passes: its height", scene.height, 480);
	free(scene.polys);
	free(scene.vertices);
	free(scene.seen);
	free(scene.order);
	free(scene.spare);
}

int main(void) {
	struct Holly* H = calloc(1, sizeof(*H));
	if (!H) {
		return 1;
	}
	H->vramMask = HOLLY_VRAM_SIZE - 1;  // a Dreamcast's
	testRegisters(H);
	testInterrupts(H);
	testSpg(H);
	testGunLatch(H);
	testTa(H);
	testDma(H);
	testGdDma(H);
	testG2Dma(H);
	testRegions(H);
	printf("hollytest: %d checks, %d failed\n", checks, failures);
	free(H);
	return failures != 0;
}
