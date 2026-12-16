/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "board/gdrom.h"

#include "disc/gdimage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- DES, from FIPS 46-3's tables (each a list of the input's bits, 1 its most significant)

static const uint8_t desIp[64] = {
	58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4, 62, 54, 46, 38, 30, 22, 14, 6, 64, 56, 48, 40, 32, 24, 16, 8,
	57, 49, 41, 33, 25, 17, 9, 1, 59, 51, 43, 35, 27, 19, 11, 3, 61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7,
};
static const uint8_t desFp[64] = {
	40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31, 38, 6, 46, 14, 54, 22, 62, 30, 37, 5, 45, 13, 53, 21, 61, 29,
	36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27, 34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9, 49, 17, 57, 25,
};
static const uint8_t desE[48] = {
	32, 1, 2, 3, 4, 5, 4, 5, 6, 7, 8, 9, 8, 9, 10, 11, 12, 13, 12, 13, 14, 15, 16, 17,
	16, 17, 18, 19, 20, 21, 20, 21, 22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32, 1,
};
static const uint8_t desP[32] = {
	16, 7, 20, 21, 29, 12, 28, 17, 1, 15, 23, 26, 5, 18, 31, 10, 2, 8, 24, 14, 32, 27, 3, 9, 19, 13, 30, 6, 22, 11, 4, 25,
};
static const uint8_t desPc1[56] = {
	57, 49, 41, 33, 25, 17, 9, 1, 58, 50, 42, 34, 26, 18, 10, 2, 59, 51, 43, 35, 27, 19, 11, 3, 60, 52, 44, 36,
	63, 55, 47, 39, 31, 23, 15, 7, 62, 54, 46, 38, 30, 22, 14, 6, 61, 53, 45, 37, 29, 21, 13, 5, 28, 20, 12, 4,
};
static const uint8_t desPc2[48] = {
	14, 17, 11, 24, 1, 5, 3, 28, 15, 6, 21, 10, 23, 19, 12, 4, 26, 8, 16, 7, 27, 20, 13, 2,
	41, 52, 31, 37, 47, 55, 30, 40, 51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32,
};
static const uint8_t desShifts[16] = { 1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1 };
static const uint8_t desS[8][64] = {
	{ 14, 4, 13, 1, 2, 15, 11, 8, 3, 10, 6, 12, 5, 9, 0, 7, 0, 15, 7, 4, 14, 2, 13, 1, 10, 6, 12, 11, 9, 5, 3, 8,
	  4, 1, 14, 8, 13, 6, 2, 11, 15, 12, 9, 7, 3, 10, 5, 0, 15, 12, 8, 2, 4, 9, 1, 7, 5, 11, 3, 14, 10, 0, 6, 13 },
	{ 15, 1, 8, 14, 6, 11, 3, 4, 9, 7, 2, 13, 12, 0, 5, 10, 3, 13, 4, 7, 15, 2, 8, 14, 12, 0, 1, 10, 6, 9, 11, 5,
	  0, 14, 7, 11, 10, 4, 13, 1, 5, 8, 12, 6, 9, 3, 2, 15, 13, 8, 10, 1, 3, 15, 4, 2, 11, 6, 7, 12, 0, 5, 14, 9 },
	{ 10, 0, 9, 14, 6, 3, 15, 5, 1, 13, 12, 7, 11, 4, 2, 8, 13, 7, 0, 9, 3, 4, 6, 10, 2, 8, 5, 14, 12, 11, 15, 1,
	  13, 6, 4, 9, 8, 15, 3, 0, 11, 1, 2, 12, 5, 10, 14, 7, 1, 10, 13, 0, 6, 9, 8, 7, 4, 15, 14, 3, 11, 5, 2, 12 },
	{ 7, 13, 14, 3, 0, 6, 9, 10, 1, 2, 8, 5, 11, 12, 4, 15, 13, 8, 11, 5, 6, 15, 0, 3, 4, 7, 2, 12, 1, 10, 14, 9,
	  10, 6, 9, 0, 12, 11, 7, 13, 15, 1, 3, 14, 5, 2, 8, 4, 3, 15, 0, 6, 10, 1, 13, 8, 9, 4, 5, 11, 12, 7, 2, 14 },
	{ 2, 12, 4, 1, 7, 10, 11, 6, 8, 5, 3, 15, 13, 0, 14, 9, 14, 11, 2, 12, 4, 7, 13, 1, 5, 0, 15, 10, 3, 9, 8, 6,
	  4, 2, 1, 11, 10, 13, 7, 8, 15, 9, 12, 5, 6, 3, 0, 14, 11, 8, 12, 7, 1, 14, 2, 13, 6, 15, 0, 9, 10, 4, 5, 3 },
	{ 12, 1, 10, 15, 9, 2, 6, 8, 0, 13, 3, 4, 14, 7, 5, 11, 10, 15, 4, 2, 7, 12, 9, 5, 6, 1, 13, 14, 0, 11, 3, 8,
	  9, 14, 15, 5, 2, 8, 12, 3, 7, 0, 4, 10, 1, 13, 11, 6, 4, 3, 2, 12, 9, 5, 15, 10, 11, 14, 1, 7, 6, 0, 8, 13 },
	{ 4, 11, 2, 14, 15, 0, 8, 13, 3, 12, 9, 7, 5, 10, 6, 1, 13, 0, 11, 7, 4, 9, 1, 10, 14, 3, 5, 12, 2, 15, 8, 6,
	  1, 4, 11, 13, 12, 3, 7, 14, 10, 15, 6, 8, 0, 5, 9, 2, 6, 11, 13, 8, 1, 4, 10, 7, 9, 5, 0, 15, 14, 2, 3, 12 },
	{ 13, 2, 8, 4, 6, 15, 11, 1, 10, 9, 3, 14, 5, 0, 12, 7, 1, 15, 13, 8, 10, 3, 7, 4, 12, 5, 6, 11, 0, 14, 9, 2,
	  7, 11, 4, 1, 9, 12, 14, 2, 0, 6, 10, 13, 15, 3, 5, 8, 2, 1, 14, 7, 4, 10, 8, 13, 15, 12, 9, 0, 3, 5, 6, 11 },
};

// The input's bits as the table lists them: out bits, in an in-bit input
static uint64_t desPermute(uint64_t in, const uint8_t* table, unsigned out, unsigned bits) {
	uint64_t v = 0;
	for (unsigned i = 0; i < out; ++i) {
		v = v << 1 | ((in >> (bits - table[i])) & 1);
	}
	return v;
}

// The permutations by bytes: what each byte of the input gives (IP and FP of 64 bits, E of 32 to 48), and
// each S-box's output through P
static uint64_t desIpBytes[8][256], desFpBytes[8][256], desEBytes[4][256];
static uint32_t desSp[8][64];
static bool desReady;

static void desTables(void) {
	if (desReady) {
		return;
	}
	for (unsigned k = 0; k < 8; ++k) {
		for (unsigned b = 0; b < 256; ++b) {
			uint64_t in = (uint64_t) b << (56 - 8 * k);
			desIpBytes[k][b] = desPermute(in, desIp, 64, 64);
			desFpBytes[k][b] = desPermute(in, desFp, 64, 64);
			if (k < 4) {
				desEBytes[k][b] = desPermute((uint64_t) b << (24 - 8 * k), desE, 48, 32);
			}
		}
	}
	for (unsigned s = 0; s < 8; ++s) {
		for (unsigned x = 0; x < 64; ++x) {
			// the row from the outer two bits, the column from the inner four
			unsigned row = (x >> 4 & 2) | (x & 1), column = x >> 1 & 15;
			uint32_t out = (uint32_t) desS[s][16 * row + column] << (28 - 4 * s);
			desSp[s][x] = (uint32_t) desPermute(out, desP, 32, 32);
		}
	}
	desReady = true;
}

static uint64_t desBytes(uint64_t v, uint64_t table[8][256]) {
	uint64_t out = 0;
	for (unsigned k = 0; k < 8; ++k) {
		out |= table[k][(v >> (56 - 8 * k)) & 0xFF];
	}
	return out;
}

void gdromDesKey(struct GdromDes* des, uint64_t key) {
	desTables();
	uint64_t cd = desPermute(key, desPc1, 56, 64);
	uint32_t c = (uint32_t) (cd >> 28), d = (uint32_t) (cd & 0x0FFFFFFF);
	for (unsigned round = 0; round < 16; ++round) {
		for (unsigned s = 0; s < desShifts[round]; ++s) {
			c = ((c << 1) | (c >> 27)) & 0x0FFFFFFF;
			d = ((d << 1) | (d >> 27)) & 0x0FFFFFFF;
		}
		des->keys[round] = desPermute((uint64_t) c << 28 | d, desPc2, 48, 56);
	}
}

uint64_t gdromDes(const struct GdromDes* des, uint64_t block, bool decrypt) {
	uint64_t v = desBytes(block, desIpBytes);
	uint32_t l = (uint32_t) (v >> 32), r = (uint32_t) v;
	for (unsigned round = 0; round < 16; ++round) {
		uint64_t x = desEBytes[0][r >> 24] | desEBytes[1][r >> 16 & 0xFF] | desEBytes[2][r >> 8 & 0xFF] | desEBytes[3][r & 0xFF];
		x ^= des->keys[decrypt ? 15 - round : round];
		uint32_t f = 0;
		for (unsigned s = 0; s < 8; ++s) {
			f |= desSp[s][(x >> (42 - 6 * s)) & 63];
		}
		uint32_t t = l ^ f;
		l = r;
		r = t;
	}
	return desBytes((uint64_t) r << 32 | l, desFpBytes);
}

// ---- The disc

enum { GD_NAME = 24 };

static uint32_t le32(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

// A data sector's 2048 bytes, by its logical block (its frame address less 150)
static bool gdSector(struct GdImage* disc, uint32_t block, uint8_t* data) {
	uint8_t raw[2352];
	if (!gdImageRead(disc, block + 150, raw)) {
		return false;
	}
	memcpy(data, raw + 16, 2048);
	return true;
}

// A file of a directory's sector, by its name without the ISO 9660 version (";1"): its first block and
// size, false when it isn't there
static bool gdFind(const uint8_t* dir, const char* name, uint32_t* start, uint32_t* size) {
	size_t n = strlen(name);
	for (unsigned at = 0; at + 33 < 2048 && dir[at];) {
		unsigned length = dir[at + 32];
		const uint8_t* id = dir + at + 33;
		bool file = !(dir[at + 25] & 2);
		if (file && at + 33 + length <= 2048 && length >= n && !memcmp(id, name, n) && (length == n || id[n] == ';')) {
			*start = le32(dir + at + 2);
			*size = le32(dir + at + 10);
			return true;
		}
		at += dir[at];
	}
	return false;
}

bool gdromLoad(const char* path, const uint8_t* pic, size_t picSize, uint8_t** rom, size_t* size, char* error, size_t errorSize) {
	*rom = NULL;
	*size = 0;
	// The PIC: the file's name (two halves of 7 characters) and the key, and whether it's a network
	// board's (whose disc has its program as ROM.BIN in a ROM folder)
	char name[GD_NAME + 1] = "";
	uint64_t key = 0;
	bool net = false;
	if (picSize >= 0x4000) {
		for (unsigned i = 0; i < 7; ++i) {
			name[i] = (char) pic[0x7C0 + 2 * i];
			name[7 + i] = (char) pic[0x7E0 + 2 * i];
			key |= (uint64_t) pic[0x780 + 2 * i] << (56 - 8 * i);
		}
		key |= pic[0x7A0];
		net = pic[0x6EE] != 0;
	} else if (picSize >= 0x38) {
		memcpy(name, pic + 33, 7);
		memcpy(name + 7, pic + 25, 7);
		for (unsigned i = 0; i < 7; ++i) {
			key |= (uint64_t) pic[0x31 + i] << (56 - 8 * i);
		}
		key |= pic[0x29];
	} else {
		snprintf(error, errorSize, "The set's PIC dump is too short to hold the GD-ROM's key.");
		return false;
	}
	name[14] = 0;
	struct GdImage* disc = gdImageOpen(path, error, errorSize);
	if (!disc) {
		return false;
	}
	// the volume descriptor (in the high-density area, or from the start for a network board's disc),
	// its path table, and the directory the file is in
	uint8_t sector[2048], dir[2048];
	uint32_t start = 0, length = 0;
	bool found = false;
	if (gdSector(disc, (net ? 0 : 45000) + 16, sector) && gdSector(disc, le32(sector + 0x8C), sector)) {
		if (!net) {
			if (gdSector(disc, le32(sector + 2), dir)) {
				found = gdFind(dir, name, &start, &length);
				if (found && length == 0x100 && gdSector(disc, start, sector)) {
					// a file naming the program's
					memcpy(name, sector + 0xC0, GD_NAME - 1);
					name[GD_NAME - 1] = 0;
					found = gdFind(dir, name, &start, &length);
				}
			}
		} else {
			for (unsigned at = 0; at + 10 < 2048 && sector[at];) {
				if (sector[at] == 3 && !memcmp(sector + at + 8, "ROM", 3)) {
					found = gdSector(disc, le32(sector + at + 2), dir) && gdFind(dir, "ROM.BIN", &start, &length);
					break;
				}
				at += sector[at] + 8u + (sector[at] & 1u);
			}
		}
	}
	if (!found || !length) {
		gdImageClose(disc);
		snprintf(error, errorSize, "The GD-ROM image has no file %s, which its PIC names.", net ? "ROM.BIN" : name);
		return false;
	}
	size_t rounded = ((size_t) length + 2047) & ~(size_t) 2047, whole = 4096;
	while (whole < rounded) {
		whole <<= 1;
	}
	uint8_t* data = calloc(1, whole);
	if (!data) {
		gdImageClose(disc);
		snprintf(error, errorSize, "No memory for the GD-ROM's %zu MB program.", whole >> 20);
		return false;
	}
	for (size_t at = 0; at < rounded; at += 2048) {
		if (!gdSector(disc, start + (uint32_t) (at / 2048), data + at)) {
			free(data);
			gdImageClose(disc);
			snprintf(error, errorSize, "The GD-ROM image ends inside the program's file.");
			return false;
		}
	}
	gdImageClose(disc);
	// Each 8 bytes decrypted, taken as a number with the last byte the most significant, with the key's
	// bytes in the other order
	uint64_t swapped = 0;
	for (unsigned i = 0; i < 8; ++i) {
		swapped |= ((key >> (8 * i)) & 0xFF) << (56 - 8 * i);
	}
	struct GdromDes des;
	gdromDesKey(&des, swapped);
	for (size_t at = 0; at < rounded; at += 8) {
		uint64_t v = 0;
		for (unsigned i = 0; i < 8; ++i) {
			v |= (uint64_t) data[at + i] << (8 * i);
		}
		v = gdromDes(&des, v, true);
		for (unsigned i = 0; i < 8; ++i) {
			data[at + i] = (uint8_t) (v >> (8 * i));
		}
	}
	*rom = data;
	*size = whole;
	return true;
}
