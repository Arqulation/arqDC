/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// biostest: arqDC's own boot ROM (src/bios), as the machine uses it without a dc_boot.bin: its font is
// unpacked where the ROM's service says, and with no disc it starts, sets the services' addresses in low
// RAM and shows its menu. Then with a disc (its sectors made up here), a stream by DMA, its parts asked for as
// games ask for them.

#include <stdio.h>
#include <string.h>

#include "dc.h"

static int failures, checks;

#define CHECK(what, ok) \
	do { \
		++checks; \
		if (!(ok)) { \
			printf("FAIL %s\n", what); \
			++failures; \
		} \
	} while (0)

// How many pixels a character of the font has
static int pixels(const uint8_t* font, int offset, int bytes) {
	int n = 0;
	for (int i = 0; i < bytes; ++i) {
		n += __builtin_popcount(font[offset + i]);
	}
	return n;
}

// A GD-ROM whose high-density data track's sectors each hold their address's low byte
static const struct GDROMToc disc = {
	.format = GDROM_FORMAT_GDROM,
	.first = 1,
	.last = 3,
	.sessions = 2,
	.sessionFirst = { 1, 3 },
	.leadOut = { 1500, 549300 },
	.track = { [1] = { 150, 4, 1 }, [2] = { 750, 0, 1 }, [3] = { 45150, 4, 2 } },
};

static bool readSector(void* user, uint32_t fad, uint8_t* sector) {
	(void) user;
	if (!sector) {
		return true;  // (only told that it will be wanted)
	}
	memset(sector, (int) (fad & 0xFF), 2352);
	memset(sector, 0, 16);
	memset(sector + 1, 0xFF, 10);
	sector[15] = 1;  // Mode 1
	return true;
}

static uint32_t* word(struct DC* dc, uint32_t a) {
	return (uint32_t*) (void*) (dc->ram + (a & dc->ramMask));
}

// The drive's service (vector BC), called as a game does: what it returns
enum { FROM = 0x8C010000, ARGS = 0x8C020000, STATUS = 0x8C020100, LEFT = 0x8C020200, TO = 0x8C100000 };
static uint32_t gdrom(struct DC* dc, uint32_t a, uint32_t b, uint32_t function) {
	struct SH4Regs* r = &dc->cpu.regs;
	r->r[4] = a;
	r->r[5] = b;
	r->r[6] = 0;
	r->r[7] = function;
	r->r[15] = 0x8CF00000;
	r->pr = FROM;
	r->pc = *word(dc, 0x8C0000BC);
	for (int i = 0; i < 1000000 && r->pc != FROM; ++i) {
		dcStep(dc);
	}
	if (r->pc != FROM) {
		CHECK("the drive's service returns", false);
	}
	return r->r[0];
}

static uint32_t ask(struct DC* dc, uint32_t command, uint32_t a, uint32_t b) {
	word(dc, ARGS)[0] = a;
	word(dc, ARGS)[1] = b;
	word(dc, ARGS)[2] = word(dc, ARGS)[3] = 0;
	return gdrom(dc, command, ARGS, 0);
}

enum { FAILED = -1, WORKING = 1, COMPLETE = 2, STREAMING = 3, CALLS = 1000000 };
static int until(struct DC* dc, uint32_t id, int state) {
	int s = WORKING;
	for (int i = 0; i < CALLS && s != state && s != FAILED && s != COMPLETE; ++i) {
		gdrom(dc, 0, 0, 2);
		s = (int) gdrom(dc, id, STATUS, 1);
	}
	return s;
}

static void testStream(struct DC* dc) {
	enum { SECTORS = 3, FAD = 45200 };
	dcInsertDisc(dc, &disc, readSector, NULL);
	gdrom(dc, 0, 0, 3);
	CHECK("the drive is set up", until(dc, ask(dc, 24, 0, 0), COMPLETE) == COMPLETE);
	uint32_t id = ask(dc, 28, FAD, SECTORS);
	gdrom(dc, 0, 0, 2);
	CHECK("the drive gets a request's command in the first call", dc->gdrom.status & 0x88 || dc->gdrom.phase);
	CHECK("a stream starts", until(dc, id, STREAMING) == STREAMING);
	for (uint32_t i = 0; i < SECTORS; ++i) {
		word(dc, ARGS)[0] = TO + i * 2048;
		word(dc, ARGS)[1] = 2048;
		CHECK("a part is taken", gdrom(dc, id, ARGS, 6) == 0);
		uint32_t coming = 1;
		for (int k = 0; k < CALLS && coming; ++k) {
			coming = gdrom(dc, id, LEFT, 7);
		}
		CHECK("a part comes", !coming);
		CHECK("what is left of the stream", *word(dc, LEFT) == (SECTORS - 1 - i) * 2048);
		CHECK("a part's data", (*word(dc, TO + i * 2048) & 0xFF) == ((FAD + i) & 0xFF) && (*word(dc, TO + i * 2048 + 2044) & 0xFF) == ((FAD + i) & 0xFF));
	}
	// (two games do this before they call the service again)
	word(dc, ARGS)[0] = TO + SECTORS * 2048;
	word(dc, ARGS)[1] = 2048;
	CHECK("no part past the stream's end", gdrom(dc, id, ARGS, 6) == (uint32_t) -1);
	CHECK("the stream completes", until(dc, id, COMPLETE) == COMPLETE);
}

static void frames(struct DC* dc, int n) {
	while (n--) {
		dcRunFrame(dc);
	}
}

static void press(struct DC* dc, uint16_t button) {
	dcSetButtons(dc, 0, button);
	frames(dc, 6);
	dcSetButtons(dc, 0, 0);
	frames(dc, 20);
}

// The menu's bar on a line, as its colour at the line's left edge
static bool chosen(struct DC* dc, int line) {
	return dcPeek(dc, 0xA5600000 + 2 * (640 * (108 + 28 * line) + 44)) == 0x1968;
}

static void testMenu(struct DC* dc) {
	enum { SETTINGS = 0x1C000 };
	CHECK("the menu shows without a disc", chosen(dc, 0) && !chosen(dc, 1));
	press(dc, MAPLE_DOWN);
	press(dc, MAPLE_DOWN);
	CHECK("the last line is chosen", chosen(dc, 2) && !chosen(dc, 0));
	press(dc, MAPLE_A);
	press(dc, MAPLE_RIGHT);
	press(dc, MAPLE_B);
	const uint8_t* b = dc->flash + SETTINGS + 2 * 64;
	CHECK("the settings are a new block, German", b[0] == 5 && b[7] == 2 && b[8] == 0 && dc->flash[SETTINGS + 0x3FC0] == 0x3F);
	dcStampSettings(dc);
	CHECK("its CRC is right", b[2] == (uint8_t) dc->aica.rtc);
	// a game goes back to the menu with its disc in
	dcInsertDisc(dc, &disc, readSector, NULL);
	struct SH4Regs* r = &dc->cpu.regs;
	r->r[4] = 1;
	r->r[15] = 0x8CF00000;
	r->pr = FROM;
	r->pc = *word(dc, 0x8C0000E0);
	frames(dc, 40);
	CHECK("a game's call shows the menu", chosen(dc, 0) && !chosen(dc, 2));
	press(dc, MAPLE_DOWN);
	CHECK("the menu goes on with a disc in", chosen(dc, 1));
	dcEjectDisc(dc);
	frames(dc, 10);
}

// How long the line below the logo is
static int logoLine(struct DC* dc) {
	int n = 0;
	while (n < 360 && dcPeek(dc, 0xA5600000 + 2 * (640 * 311 + 140 + n)) == 0x3E1C) {
		++n;
	}
	return n;
}

// A disc that can't start: the logo while it is tried, then the menu
static void testLogo(struct DC* dc) {
	dcInsertDisc(dc, &disc, readSector, NULL);
	dcReset(dc);
	frames(dc, 20);
	int early = logoLine(dc);
	CHECK("the logo shows while the disc is read", early > 0 && early < 360);
	frames(dc, 10);
	CHECK("its line grows", logoLine(dc) > early);
	frames(dc, 300);
	CHECK("the menu follows a disc that doesn't start", chosen(dc, 0) && !logoLine(dc));
	dcEjectDisc(dc);
	frames(dc, 10);
}

int main(void) {
	enum { NARROW = 36, WIDE = 72, WIDE_START = 288 * NARROW, SYMBOLS = WIDE_START + 7056 * WIDE };
	struct DC* dc = dcCreate();
	if (!dc) {
		printf("biostest: no memory\n");
		return 1;
	}
	dcOwnBios(dc);
	dcNewFlash(dc);
	CHECK("the word a game reads out of the ROM", dc->bios[0x44C] & 1);
	const uint8_t* font = dc->bios + 0x100020;
	for (int c = 33; c < 127; ++c) {
		CHECK("a letter is drawn", pixels(font, (c - 32) * NARROW, NARROW) > 3);
	}
	CHECK("the no-break space is blank", !pixels(font, 96 * NARROW, NARROW));
	CHECK("a full-width space is blank", !pixels(font, WIDE_START, WIDE));
	CHECK("the first kanji is drawn", pixels(font, WIDE_START + 658 * WIDE, WIDE) > 40);
	CHECK("the last kanji is drawn", pixels(font, SYMBOLS - WIDE, WIDE) > 40);
	for (int i = 0; i < 22; ++i) {
		CHECK("a symbol is drawn", pixels(font, SYMBOLS + i * WIDE, WIDE) > 20);
	}
	const int vmu = SYMBOLS + 22 * WIDE;  // 32x32 each; the first isn't one
	CHECK("a VMU symbol that isn't one is blank", !pixels(font, vmu, 128));
	for (int i = 1; i < 129; ++i) {
		int n = pixels(font, vmu + i * 128, 128);
		CHECK("a VMU symbol is drawn", n > 80 && n < 900);
	}
	// the letter T is upside down: its bar is in the last rows
	CHECK("the VMU symbols are turned around", pixels(font, vmu + 0x73 * 128 + 96, 32) > pixels(font, vmu + 0x73 * 128, 32));
	CHECK("nothing follows the font", !pixels(font, vmu + 129 * 128, 1024));
	dcSetDevice(dc, 0, MAPLE_CONTROLLER);
	dcReset(dc);
	frames(dc, 40);
	static const uint32_t vectors[] = { 0xB0, 0xB4, 0xB8, 0xBC, 0xC0, 0xE0 };
	for (int i = 0; i < 6; ++i) {
		uint32_t to = dcPeek(dc, 0x8C000000 + vectors[i]) | (uint32_t) dcPeek(dc, 0x8C000002 + vectors[i]) << 16;
		CHECK("a service's address is in low RAM", to > 0x8C000100 && to < 0x8C004000);
	}
	testMenu(dc);
	testStream(dc);
	testLogo(dc);
	dcDestroy(dc);
	printf("biostest: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
