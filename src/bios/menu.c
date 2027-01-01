/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// arqDC's own boot ROM, what it shows: its logo while a disc is read, and its menu when no disc is in that
// starts, or when a game goes back to it. The menu starts the disc, lists, copies and deletes the VMUs' files,
// and sets the language and the sound, which games read from the flash. All of it runs from the ROM and
// keeps nothing in low RAM.
//
// Written from Sega's Maple bus and VMU specifications (the packets, the VMU's file system) and from what
// KallistiOS documents of the flash's settings block. The look is arqDC's own.

#include "bios.h"

#define BUTTONS 0xFE  // the ones a controller has that the menu may read
enum { B = 0x02, A = 0x04, START = 0x08, UP = 0x10, DOWN = 0x20, LEFT = 0x40, RIGHT = 0x80 };
enum { INK = 0xE73C, DIM = 0x8C71, ACCENT = 0x3E1C, BACK = 0x0861, BAR = 0x1968 };
enum { ROWS = 11 };  // the most lines a list shows

// ---- Drawing: 640x480, 16 bits a pixel

static void fill(int x, int y, int w, int h, u32 color) {
	for (int j = y; j < y + h; ++j) {
		volatile u16* p = (volatile u16*) 0xA5600000 + j * 640 + x;
		for (int i = 0; i < w; ++i) {
			p[i] = (u16) color;
		}
	}
}

// The font's narrow characters, 12x24, each pixel zoom wide and high; it returns where the text ends
static int text(int x, int y, const char* s, u32 color, int zoom) {
	for (; *s; ++s, x += 12 * zoom) {
		u8 c = (u8) *s;
		if (c <= ' ' || c > 126 || x + 12 * zoom > 640) {
			continue;
		}
		const u8* glyph = (const u8*) romfont(0) + (c - 32) * 36;
		for (int i = 0; i < 288; ++i) {
			if (glyph[i >> 3] & 0x80 >> (i & 7)) {
				fill(x + i % 12 * zoom, y + i / 12 * zoom, zoom, zoom, color);
			}
		}
	}
	return x;
}

static char* number(char* to, u32 v, int digits) {
	for (int i = digits - 1; i >= 0; --i, v /= 10) {
		to[i] = (char) ('0' + v % 10);
	}
	return to + digits;
}

// v without leading zeros
static char* count(char* to, u32 v) {
	int digits = 1;
	for (u32 t = v; t >= 10; t /= 10) {
		++digits;
	}
	return number(to, v, digits);
}

static char* put(char* to, const char* s) {
	while (*s) {
		*to++ = *s++;
	}
	*to = 0;
	return to;
}

static void page(const char* title, const char* help) {
	fill(0, 0, 640, 480, BACK);
	text(text(48, 32, "arq", INK, 2), 32, "DC", ACCENT, 2);
	text(320, 48, title, DIM, 1);
	fill(48, 88, 544, 2, ACCENT);
	text(48, 424, help, DIM, 1);
}

// The logo while the disc is read: drawn at step 0, its line longer at each one to LOGO_STEPS, gone at -1
void logo(int step) {
	enum { X = 140, Y = 150, WIDTH = 360 };
	if (step < 0) {
		fill(X, Y, WIDTH, 164, 0);
	} else if (!step) {
		text(text(X, Y, "arq", INK, 6), Y, "DC", ACCENT, 6);
	} else {
		fill(X + (step - 1) * (WIDTH / LOGO_STEPS), Y + 160, WIDTH / LOGO_STEPS, 4, ACCENT);
	}
}

// A list's line, as far as the column end
static void lineTo(int end, int row, const char* left, const char* right, int chosen) {
	int y = 104 + 28 * row, w = 0;
	fill(40, y, end - 40, 26, chosen ? BAR : BACK);
	text(56, y + 1, left, INK, 1);
	while (right && right[w]) {
		++w;
	}
	if (w) {
		text(end - 16 - 12 * w, y + 1, right, chosen ? INK : DIM, 1);
	}
}

static void line(int row, const char* left, const char* right, int chosen) {
	lineTo(600, row, left, right, chosen);
}

// ---- The Maple bus: one packet to a device, its answer awaited

#define SEND ((volatile u32*) 0xACE80000)
#define GOT ((volatile u32*) 0xACE80400)
enum { CONTROLLER = 0x01000000, STORAGE = 0x02000000 };

// unit 0 is the port's device and 1 and 2 what is in its sockets. The answer's code (-1: nobody there), the
// rest from GOT[1]
static int maple(int port, int unit, u32 command, const u32* words, u32 n) {
	SEND[0] = 0x80000000 | (u32) port << 16 | n;
	SEND[1] = (u32) GOT & 0x1FFFFFFF;
	SEND[2] = command | (u32) (port << 6 | (unit ? 1 << (unit - 1) : 0x20)) << 8 | (u32) port << 22 | n << 24;
	for (u32 i = 0; i < n; ++i) {
		SEND[3 + i] = words[i];
	}
	GOT[0] = 0xFFFFFFFF;
	R32(0xA05F6C10) = 0;
	R32(0xA05F6C14) = 1;
	R32(0xA05F6C04) = (u32) SEND & 0x1FFFFFFF;
	R32(0xA05F6C18) = 1;
	while (R32(0xA05F6C18) & 1) {
	}
	R32(0xA05F6900) = 1 << 12;
	R32(0xA05F6C14) = 0;
	return (int) (signed char) GOT[0];
}

static u32 held(void) {
	static const u32 what = CONTROLLER;
	u32 down = 0;
	for (int port = 0; port < 4; ++port) {
		if (maple(port, 0, 9, &what, 1) == 8 && GOT[1] == what) {
			down |= ~GOT[2] & BUTTONS;
			int x = (int) (GOT[3] & 0xFF) - 128, y = (int) (GOT[3] >> 8 & 0xFF) - 128;
			down |= (x < -64 ? LEFT : x > 64 ? RIGHT : 0) | (y < -64 ? UP : y > 64 ? DOWN : 0);
		}
	}
	return down;
}

static void frame(void) {
	while (R32(0xA05F810C) & 0x2000) {
	}
	while (!(R32(0xA05F810C) & 0x2000)) {
	}
}

// The buttons pressed since the last call, the directions again while they are held. *was: the ones down
// (bits 0-15) and for how many frames
static u32 pressed(u32* was) {
	frame();
	u32 now = held(), old = *was & 0xFFFF, frames = now == old ? (*was >> 16) + 1 : 0, hit = now & ~old;
	if (frames >= 24) {
		frames -= 5;
		hit = now & (UP | DOWN | LEFT | RIGHT);
	}
	*was = now | frames << 16;
	return hit;
}

// Which of n is chosen after the buttons hit
static int moved(int at, int n, u32 hit) {
	at += hit & UP ? -1 : hit & DOWN ? 1 : 0;
	return at >= n ? 0 : at < 0 ? (n ? n - 1 : 0) : at;
}

// ---- The VMUs' files

struct Card {
	int port, unit;
	u16 fat, directory, directoryBlocks, blocks;
	u16 table[256];
	u8 files[13 * 512];
};
#define CARDS ((struct Card*) 0x8CE81000)  // the one looked at, and the one copied to
#define BLOCK ((u32*) 0x8CE88000)
#define HEADER ((u8*) 0x8CE88200)  // a file's first 128 bytes, then its icon's 512

static u32 blockWord(u32 block, u32 phase) {
	return (block & 0xFF) << 24 | (block >> 8) << 16 | phase << 8;
}

static int blockRead(const struct Card* c, u32 block, void* to) {
	u32 words[2] = { STORAGE, blockWord(block, 0) };
	if (maple(c->port, c->unit, 11, words, 2) != 8) {
		return 0;
	}
	for (int i = 0; i < 128; ++i) {
		((u32*) to)[i] = GOT[3 + i];
	}
	return 1;
}

static int blockWrite(const struct Card* c, u32 block, const void* from) {
	u32 words[34] = { STORAGE };
	for (u32 phase = 0; phase < 4; ++phase) {
		words[1] = blockWord(block, phase);
		memcpy(words + 2, (const u8*) from + 128 * phase, 128);
		if (maple(c->port, c->unit, 12, words, 34) != 7) {
			return 0;
		}
		frame();
	}
	words[1] = blockWord(block, 4);
	return maple(c->port, c->unit, 13, words, 2) == 7;
}

// The card's file system: whether there is one
static int cardRead(struct Card* c, int port, int unit) {
	c->port = port;
	c->unit = unit;
	const u8* root = (const u8*) BLOCK;
	if (!blockRead(c, 255, BLOCK)) {
		return 0;
	}
	for (int i = 0; i < 16; ++i) {
		if (root[i] != 0x55) {
			return 0;  // not formatted
		}
	}
	const u16* r = (const u16*) (root + 0x46);
	c->fat = r[0];
	c->directory = r[2];
	c->directoryBlocks = r[3];
	c->blocks = r[5];
	if (c->fat > 255 || c->directory > 255 || !c->directoryBlocks || c->directoryBlocks > 13 || c->directoryBlocks > c->directory + 1 || c->blocks > 241) {
		return 0;
	}
	if (!blockRead(c, c->fat, c->table)) {
		return 0;
	}
	for (u32 i = 0; i < c->directoryBlocks; ++i) {
		if (!blockRead(c, c->directory - i, c->files + 512 * i)) {
			return 0;
		}
	}
	return 1;
}

static u32 cardFree(const struct Card* c) {
	u32 n = 0;
	for (u32 i = 0; i < c->blocks; ++i) {
		n += c->table[i] == 0xFFFC;
	}
	return n;
}

// The nth file's directory entry, or NULL
static u8* cardFile(struct Card* c, int n) {
	for (u32 i = 0; i < 16u * c->directoryBlocks; ++i) {
		if (c->files[32 * i] && !n--) {
			return c->files + 32 * i;
		}
	}
	return 0;
}

static int cardFiles(struct Card* c) {
	int n = 0;
	while (cardFile(c, n)) {
		++n;
	}
	return n;
}

static int entryWrite(const struct Card* c, const u8* entry) {
	u32 i = (u32) (entry - c->files) / 512;
	return blockWrite(c, c->directory - i, c->files + 512 * i);
}

// Its directory entry goes first: cut short, that leaves blocks taken, never a file without its blocks
static int fileDelete(struct Card* c, u8* entry) {
	u32 at = entry[2] | (u32) entry[3] << 8;
	memset(entry, 0, 32);
	if (!entryWrite(c, entry)) {
		return 0;
	}
	for (int n = 0; at < 256 && n < 256; ++n) {
		u32 next = c->table[at];
		c->table[at] = 0xFFFC;
		at = next;
	}
	return blockWrite(c, c->fat, c->table);
}

// NULL when it is copied, else why it isn't
static const char* fileCopy(const struct Card* from, const u8* entry, struct Card* to) {
	u32 size = entry[0x18] | (u32) entry[0x19] << 8, at = entry[2] | (u32) entry[3] << 8, last = 0xFFFF, first = 0xFFFF;
	if (entry[0] != 0x33) {
		return "A VMU game can't be copied here";  // (it has to lie at the card's start)
	}
	if (entry[1] == 0xFF) {
		return "This file is copy protected";
	}
	for (int n = 0; cardFile(to, n); ++n) {
		const u8* e = cardFile(to, n);
		int i = 0;
		while (i < 12 && e[4 + i] == entry[4 + i]) {
			++i;
		}
		if (i == 12) {
			return "The other card has a file of this name";
		}
	}
	if (cardFree(to) < size) {
		return "Not enough free blocks on the other card";
	}
	u8* place = 0;
	for (u32 i = 0; i < 16u * to->directoryBlocks && !place; ++i) {
		place = to->files[32 * i] ? 0 : to->files + 32 * i;
	}
	if (!place) {
		return "The other card's directory is full";
	}
	// the blocks, from the top as the console gives them; then what names them
	int free = to->blocks - 1;
	for (u32 n = 0; n < size; ++n, --free) {
		while (free >= 0 && to->table[free] != 0xFFFC) {
			--free;
		}
		if (at > 255 || free < 0 || !blockRead(from, at, BLOCK)) {
			return "The file can't be read";
		}
		if (!blockWrite(to, (u32) free, BLOCK)) {
			return "The other card can't be written";
		}
		to->table[free] = 0xFFFA;
		if (last == 0xFFFF) {
			first = (u32) free;
		} else {
			to->table[last] = (u16) free;
		}
		last = (u32) free;
		at = from->table[at];
	}
	if (!blockWrite(to, to->fat, to->table)) {
		return "The other card can't be written";
	}
	memcpy(place, entry, 32);
	place[2] = (u8) first;
	place[3] = (u8) (first >> 8);
	return entryWrite(to, place) ? 0 : "The other card can't be written";
}

// n bytes of a file from the byte at on
static int fileRead(const struct Card* c, const u8* entry, u32 at, u8* to, u32 n) {
	u32 block = entry[2] | (u32) entry[3] << 8;
	for (; at >= 512 && block < 256; at -= 512) {
		block = c->table[block];
	}
	for (; n; block = c->table[block], at = 0) {
		u32 part = 512 - at < n ? 512 - at : n;
		if (block > 255 || !blockRead(c, block, BLOCK)) {
			return 0;
		}
		memcpy(to, (const u8*) BLOCK + at, part);
		to += part;
		n -= part;
	}
	return 1;
}

// A file's icon, 32x32 in 16 colours, twice as large beside the list; and what the file says it is, or ""
static void fileShow(const struct Card* c, const u8* entry, char* says) {
	enum { X = 528, Y = 106 };
	const u8* h = HEADER;
	u8* bits = HEADER + 128;
	u32 start = (entry[0x1A] | (u32) entry[0x1B] << 8) * 512, colors = 0x60;
	u16 palette[16];
	fill(X, Y, 64, 64, BACK);
	says[0] = 0;
	if (!fileRead(c, entry, start, HEADER, 128)) {
		return;
	}
	int i = 0;
	while (i < 12 && entry[4 + i] == (u8) "ICONDATA_VMS"[i]) {
		++i;
	}
	if (i == 12) {
		colors = *(const u32*) (h + 0x14);  // the card's own icon, in place of a file's header
		if (!colors || colors > 0x10000) {
			return;
		}
	} else if (!h[0x40] || h[0x40] > 3 || h[0x41]) {
		return;  // no header
	} else {
		// the text for the console's file list, when it is all in the narrow letters
		for (i = 0; i < 32 && h[0x10 + i] >= ' ' && h[0x10 + i] < 127; ++i) {
			says[i] = (char) h[0x10 + i];
		}
		says[i < 32 && h[0x10 + i] ? 0 : i] = 0;
	}
	if (!fileRead(c, entry, start + colors, (u8*) palette, 32) || !fileRead(c, entry, start + colors + 32, bits, 512)) {
		return;
	}
	for (i = 0; i < 16; ++i) {
		// 4 bits each of opacity, red, green and blue, over the page's colour
		u32 v = palette[i], a = v >> 12, b = 15 - a;
		u32 red = ((v >> 8 & 15) * 31 * a / 15 + (BACK >> 11) * b) / 15;
		u32 green = ((v >> 4 & 15) * 63 * a / 15 + (BACK >> 5 & 63) * b) / 15;
		u32 blue = ((v & 15) * 31 * a / 15 + (BACK & 31) * b) / 15;
		palette[i] = (u16) (red << 11 | green << 5 | blue);
	}
	for (i = 0; i < 1024; ++i) {
		fill(X + i % 32 * 2, Y + i / 32 * 2, 2, 2, palette[bits[i >> 1] >> (i & 1 ? 0 : 4) & 15]);
	}
}

static void cardName(char* to, int port, int unit) {
	to = put(to, "VMU A1");
	to[-2] = (char) ('A' + port);
	to[-1] = (char) ('0' + unit);
}

// The cards with a file system, but for one (-1: none left out): each one's port and unit, port * 2 + unit - 1
static int cardsFind(int* found, int except) {
	int n = 0;
	for (int i = 0; i < 8; ++i) {
		if (i != except && cardRead(CARDS + 1, i / 2, i % 2 + 1)) {
			found[n++] = i;
		}
	}
	return n;
}

static void noteIn(const char* s, u32 color) {
	fill(48, 392, 544, 26, BACK);
	text(48, 393, s, color, 1);
}

static void note(const char* s) {
	noteIn(s, ACCENT);
}

// A card chosen from those there are, or -1
static int cardChoose(const char* title, int except, u32* was) {
	int found[8], n = cardsFind(found, except), at = 0;
	page(title, n ? "A: choose   B: back" : "B: back");
	if (!n) {
		text(56, 105, except < 0 ? "No VMU is in a controller" : "No other VMU is in a controller", INK, 1);
	}
	for (;;) {
		for (int i = 0; i < n; ++i) {
			char name[8], right[24];
			cardName(name, found[i] / 2, found[i] % 2 + 1);
			cardRead(CARDS + 1, found[i] / 2, found[i] % 2 + 1);
			put(count(right, cardFree(CARDS + 1)), " blocks free");
			line(i, name, right, i == at);
		}
		u32 hit;
		while (!(hit = pressed(was))) {
		}
		if (hit & B) {
			return -1;
		}
		if (n && hit & (A | START)) {
			return found[at];
		}
		at = moved(at, n, hit);
	}
}

static void files(int card, u32* was) {
	struct Card* c = CARDS;
	const char* said = 0;
	int at = 0, sure = 0;
	char title[8];
	cardName(title, card / 2, card % 2 + 1);
	for (;;) {
		if (!cardRead(c, card / 2, card % 2 + 1)) {
			return;  // taken out
		}
		int n = cardFiles(c);
		at = at < n ? at : n ? n - 1 : 0;
		page(title, "A: copy   Start: delete   B: back");
		if (!n) {
			text(56, 105, "No files", INK, 1);
		}
		for (;;) {
			int top = at < ROWS - 1 ? 0 : at - (ROWS - 2);
			for (int i = 0; i < ROWS - 1; ++i) {
				char name[13] = "", right[16] = "";
				const u8* e = cardFile(c, top + i);
				if (e) {
					memcpy(name, e + 4, 12);
					name[12] = 0;
					put(count(right, e[0x18] | (u32) e[0x19] << 8), " blocks");
				}
				if (n) {
					lineTo(512, i, name, right, e && top + i == at);
				}
			}
			char says[33] = "";
			if (n) {
				fileShow(c, cardFile(c, at), says);
			}
			if (said) {
				note(said);
				said = 0;
			} else {
				noteIn(says, DIM);
			}
			u32 hit;
			while (!(hit = pressed(was))) {
			}
			note("");
			if (sure && hit & START) {
				said = fileDelete(c, cardFile(c, at)) ? "Deleted" : "The card can't be written";
				sure = 0;
				break;
			}
			if (hit & B) {
				if (!sure) {
					return;
				}
			} else if (n && hit & START) {
				sure = 1;
				said = "Delete it? Start: yes   B: no";
				continue;
			} else if (n && hit & A) {
				int other = cardChoose("Copy to", card, was);
				if (other >= 0) {
					note("Copying...");
					cardRead(CARDS + 1, other / 2, other % 2 + 1);
					said = fileCopy(c, cardFile(c, at), CARDS + 1);
					said = said ? said : "Copied";
				}
				break;
			}
			sure = 0;
			at = moved(at, n, hit);
		}
	}
}

// ---- The settings: the flash's block 5 of the partition at H'1C000 (docs/OPEN.md 22)

enum { SETTINGS = 0x1C000, BLOCKS = 0x4000 / 64, BITMAP = SETTINGS + (BLOCKS - 1) * 64 };

static u32 blockCrc(const u8* b) {
	u32 n = 0xFFFF;
	for (int i = 0; i < 62; ++i) {
		n ^= (u32) b[i] << 8;
		for (int j = 0; j < 8; ++j) {
			n = n & 0x8000 ? n << 1 ^ 0x1021 : n << 1;
		}
	}
	return ~n & 0xFFFF;
}

// The settings as last written into block (or new ones), and which of the partition's blocks is free
static u32 settingsRead(u8* block) {
	u8 b[64];
	u32 i = 1;
	memset(block, 0xFF, 64);
	block[0] = 5;
	block[1] = 0;
	block[7] = 1;
	block[8] = block[9] = 0;
	for (; i < BLOCKS - 1; ++i) {
		u8 used;
		flashrom(BITMAP + (i - 1) / 8, (u32) &used, 1, 1);
		if (used & 0x80 >> (i - 1) % 8) {
			break;
		}
		flashrom(SETTINGS + 64 * i, (u32) b, 64, 1);
		if (b[0] == 5 && !b[1] && (b[62] | (u32) b[63] << 8) == blockCrc(b)) {
			memcpy(block, b, 64);
		}
	}
	return i;
}

static u32 clock(void) {
	return (R32(0xA0710000) & 0xFFFF) << 16 | (R32(0xA0710004) & 0xFFFF);
}

static void settingsWrite(u8* block) {
	u8 old[64], *kept = (u8*) BLOCK;
	u32 free = settingsRead(old), n = 0;
	if (free == BLOCKS - 1) {
		// full: the partition erased, and the last of each kind of block written again
		flashrom(SETTINGS, (u32) kept, 64, 1);
		for (u32 i = 1; i < BLOCKS - 1; ++i) {
			u8 b[64];
			flashrom(SETTINGS + 64 * i, (u32) b, 64, 1);
			if ((b[62] | (u32) b[63] << 8) != blockCrc(b) || (b[0] == 5 && !b[1])) {
				continue;
			}
			u32 k = 0;
			while (k < n && (kept[64 * (k + 1)] != b[0] || kept[64 * (k + 1) + 1] != b[1])) {
				++k;
			}
			n += k == n;
			memcpy(kept + 64 * (k + 1), b, 64);
		}
		flashrom(SETTINGS, 0, 0, 3);
		flashrom(SETTINGS, (u32) kept, 64 * (n + 1), 2);
		for (u32 i = 0; i < n; i += 8) {
			u8 taken = n - i >= 8 ? 0 : (u8) (0xFF >> (n - i));
			flashrom(BITMAP + i / 8, (u32) &taken, 1, 2);
		}
		free = n + 1;
	}
	u32 now = clock(), bit = free - 1;
	memcpy(block + 2, &now, 4);
	u32 crc = blockCrc(block);
	block[62] = (u8) crc;
	block[63] = (u8) (crc >> 8);
	flashrom(SETTINGS + 64 * free, (u32) block, 64, 2);
	u8 taken = (u8) ~(0x80 >> bit % 8);
	flashrom(BITMAP + bit / 8, (u32) &taken, 1, 2);
}

// "2026-12-31 14:05", from the seconds since 1950 that the console's clock counts
static void clockText(char* to) {
	static const u8 days[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	u32 t = clock(), d = t / 86400, minute = t % 86400 / 60, year = 1950, month = 0;
	for (;; ++year) {
		u32 n = year % 4 ? 365 : 366;
		if (d < n) {
			break;
		}
		d -= n;
	}
	for (;; ++month) {
		u32 n = days[month] + (month == 1 && year % 4 == 0);
		if (d < n) {
			break;
		}
		d -= n;
	}
	to = number(to, year, 4);
	*to++ = '-';
	to = number(to, month + 1, 2);
	*to++ = '-';
	to = number(to, d + 1, 2);
	*to++ = ' ';
	to = number(to, minute / 60, 2);
	*to++ = ':';
	*number(to, minute % 60, 2) = 0;
}

static void settings(u32* was) {
	static const char* const languages[] = { "Japanese", "English", "German", "French", "Spanish", "Italian" };
	u8 block[64];
	settingsRead(block);
	int at = 0, changed = 0;
	page("Settings", "Left, right: change   B: back");
	text(56, 105 + 28 * 3, "For the games that look at them", DIM, 1);
	for (;;) {
		u32 language = block[7] < 6 ? block[7] : 1, mono = block[8] == 1;
		line(0, "Language", languages[language], at == 0);
		line(1, "Sound", mono ? "Mono" : "Stereo", at == 1);
		u32 hit;
		while (!(hit = pressed(was))) {
		}
		if (hit & B) {
			break;
		}
		if (hit & (LEFT | RIGHT | A)) {
			if (at) {
				block[8] = !mono;
			} else {
				block[7] = (u8) ((language + (hit & LEFT ? 5 : 1)) % 6);
			}
			changed = 1;
		}
		at = moved(at, 2, hit);
	}
	if (changed) {
		settingsWrite(block);
	}
}

// ---- The menu. It returns when the disc is to be started: asked for, or put in while it shows

void menu(int back) {
	static const char* const items[] = { "Start the disc", "VMU files", "Settings" };
	static const char* const discs[] = { "The drive is open", "No disc", "Disc in the drive" };
	u32 was = 0xFFFF;
	int at = 0, waits = !back;  // waits: a disc that comes in starts by itself
	for (;;) {
		int shown = -1;
		u32 minute = 0;
		page("", "A: choose");
		for (int i = 0; i < 3; ++i) {
			line(i, items[i], 0, i == at);
		}
		for (;;) {
			u32 drive = R8(GD_SECTOR) & 15;
			int disc = drive == 6 ? 0 : drive == 7 ? 1 : 2;
			if (disc != shown) {
				if (disc == 2 && shown >= 0 && waits) {
					return;
				}
				waits |= disc != 2;
				shown = disc;
				fill(48, 392, 330, 26, BACK);
				text(48, 393, discs[disc], DIM, 1);
			}
			if (clock() / 60 != minute) {
				char now[20];
				minute = clock() / 60;
				clockText(now);
				fill(400, 392, 192, 26, BACK);
				text(400, 393, now, DIM, 1);
			}
			u32 hit = pressed(&was);
			if (hit & (A | START)) {
				break;
			}
			int to = moved(at, 3, hit);
			if (to != at) {
				line(at, items[at], 0, 0);
				line(to, items[to], 0, 1);
				at = to;
			}
		}
		if (at == 0 && (R8(GD_SECTOR) & 15) != 6 && (R8(GD_SECTOR) & 15) != 7) {
			return;
		} else if (at == 1) {
			int card;
			while ((card = cardChoose("VMU files", -1, &was)) >= 0) {
				files(card, &was);
			}
		} else if (at == 2) {
			settings(&was);
		}
	}
}
