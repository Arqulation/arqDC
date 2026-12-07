/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// hollytest: Holly's interrupt controller, the SPG's timing and the registers' bits, against what
// KallistiOS's drivers expect of them (src/holly/holly.h says where those come from).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "holly/holly.h"

static uint64_t now;
static unsigned irl, resets;
#define HOLLY_NOW(H) now
#define HOLLY_IRL(H, level) (irl = (level))
#define HOLLY_SCHEDULE(H) ((void) 0)
#define HOLLY_SYSTEM_RESET(H) (++resets)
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

int main(void) {
	struct Holly* H = calloc(1, sizeof(*H));
	if (!H) {
		return 1;
	}
	testRegisters(H);
	testInterrupts(H);
	testSpg(H);
	printf("hollytest: %d checks, %d failed\n", checks, failures);
	free(H);
	return failures != 0;
}
