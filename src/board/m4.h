/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The NAOMI M4 board's cipher, for the board (board.inc) and for reading its cartridges' headers
// (romset.c): over the ROM's 16-bit words, two rounds of a block cipher (4-bit S-boxes, their nibbles
// mixed), the first's output chained into the next word, the chain begun again each 16 words; the two
// subkeys (key's halves) are from the board's PIC. As MAME's naomim4.cpp (BSD-3-Clause; Olivier
// Galibert, Andreas Naive) has it, its S-boxes MAME's.

#pragma once

#include <stdbool.h>
#include <stdint.h>

static uint16_t m4Round(uint16_t in) {
	static const uint8_t boxes[4][16] = {
		{9, 8, 2, 11, 1, 14, 5, 15, 12, 6, 0, 3, 7, 13, 10, 4},
		{2, 10, 0, 15, 14, 1, 11, 3, 7, 12, 13, 8, 4, 9, 5, 6},
		{4, 11, 3, 8, 7, 2, 15, 13, 1, 5, 14, 9, 6, 12, 0, 10},
		{1, 13, 8, 2, 0, 5, 6, 14, 4, 11, 15, 10, 12, 3, 7, 9},
	};
	static uint16_t table[1 << 16];
	static bool made = false;
	if (!made) {
		for (unsigned w = 0; w < (1u << 16); ++w) {
			unsigned mix = (w >> 12) & 15, out[4] = {0, 0, 0, 0};
			for (unsigned n = 0; n < 4; ++n) {
				mix ^= boxes[n][(w >> (n * 4)) & 15];
				for (unsigned i = 0; i < 4; ++i) {
					out[(n - i) & 3] |= mix & (1u << i);
				}
			}
			table[w] = (uint16_t) (out[0] | out[1] << 4 | out[2] << 8 | out[3] << 12);
		}
		made = true;
	}
	return table[in];
}

// One word: the ROM's (as read, little-endian), the chain carried in *iv
static inline uint16_t m4Decrypt(uint32_t key, uint16_t in, uint16_t* iv) {
	uint16_t k1 = (uint16_t) (key >> 16), k2 = (uint16_t) key;
	uint16_t v = *iv;
	*iv = m4Round((uint16_t) (in ^ *iv ^ k1)) ^ k1;
	return v ^ m4Round((uint16_t) (*iv ^ k2)) ^ k2;
}

// The first n bytes (even) of an M4 cartridge's ROM, decrypted from its start
static inline void m4Header(const uint8_t* rom, uint32_t key, uint8_t* out, unsigned n) {
	uint16_t iv = 0;
	for (unsigned i = 0; i < n; i += 2) {
		if (!(i & 31)) {
			iv = 0;
		}
		uint16_t v = m4Decrypt(key, (uint16_t) (rom[i] | rom[i + 1] << 8), &iv);
		out[i] = (uint8_t) v;
		out[i + 1] = (uint8_t) (v >> 8);
	}
}
