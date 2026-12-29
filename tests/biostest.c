/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// biostest: arqDC's own boot ROM (src/bios), as the machine uses it without a dc_boot.bin: its font is
// unpacked where the ROM's service says, and with no disc it starts, sets the services' addresses in low
// RAM and stays there.

#include <stdio.h>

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

int main(void) {
	enum { NARROW = 36, WIDE = 72, WIDE_START = 288 * NARROW, SYMBOLS = WIDE_START + 7056 * WIDE };
	struct DC* dc = dcCreate();
	if (!dc) {
		printf("biostest: no memory\n");
		return 1;
	}
	dcOwnBios(dc);
	dcNewFlash(dc);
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
	dcReset(dc);
	for (int i = 0; i < 30; ++i) {
		dcRunFrame(dc);
	}
	static const uint32_t vectors[] = { 0xB0, 0xB4, 0xB8, 0xBC, 0xC0, 0xE0 };
	for (int i = 0; i < 6; ++i) {
		uint32_t to = dcPeek(dc, 0x8C000000 + vectors[i]) | (uint32_t) dcPeek(dc, 0x8C000002 + vectors[i]) << 16;
		CHECK("a service's address is in low RAM", to > 0x8C000100 && to < 0x8C004000);
	}
	dcDestroy(dc);
	printf("biostest: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
