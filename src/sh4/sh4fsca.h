/* Copyright (c) 2026 Magnominus
 * Copyright (c) 2026 Stefanos Kornilios Mitsis Poiitidis
 *
 * SPDX-License-Identifier: MIT
 *
 * This file follows Stefanos Kornilios Mitsis Poiitidis's bit-exact model of the SH-4's FSCA, from
 * sh4_fpu_approx.h (https://gist.github.com/skmp/4bd7b38149fc455978b5104201573236), which is under the MIT
 * license, and is under it too:
 *
 * The MIT License (MIT)
 *
 * Copyright © 2026 Stefanos Kornilios Mitsis Poiitidis
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
 * associated documentation files (the “Software”), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge, publish, distribute,
 * sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT
 * LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
 * NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE. */

// FSCA's values, as the SH7091 computes them. The method is Hitachi's (US patent 6,327,605): the angle's
// top bits pick a node, a small table holds the sine there, and a cubic in the offset from the node is
// evaluated on the multipliers FIPR uses, feeding products back, with one rounding to single precision
// at the end. The bit-level details (the table's words, the truncated multiplier, the constant KC) are
// the model's, which its author checked against a Dreamcast for every angle, both values and both
// rounding modes. tests/fscatest.c checks this file against a table of sines read from a console.
//
// The angle is FPUL's low 16 bits, a turn being 65536. The turn is cut into 64 nodes 1024 apart, and t,
// from -512 to 511, is the angle's offset from the nearest node. The sum is an integer on a 2^-26 grid.

#pragma once

#include <stdbool.h>
#include <stdint.h>

// One word of the table, for the node at m pi/32 (m = 0..16, a quarter turn): c0, the sine there on the
// 2^-26 grid (the chip's own value, within a few units of the sine rounded); l, sin * pi/2 as a 23-bit
// field shifted left e places; q, sin * 2646 (4 pi^3 / 3 at 2^6). The cosine at a node is the sine of
// word 16 - m, so the table holds sines only.
struct Sh4FscaWord {
	uint32_t c0, l;
	int e;
	uint32_t q;
};

static const struct Sh4FscaWord sh4FscaRom[17] = {
	{ 0, 0x000000, 0, 0x000 },
	{ 6577819, 0x4ED47F, 3, 0x103 },
	{ 13092290, 0x4E7352, 2, 0x204 },
	{ 19480674, 0x74BAFB, 2, 0x300 },
	{ 25681450, 0x4CF16D, 1, 0x3F5 },
	{ 31634899, 0x5EC7AA, 1, 0x4DF },
	{ 37283686, 0x6FB43B, 1, 0x5BE },
	{ 42573411, 0x7F8D66, 1, 0x68F },
	{ 47453131, 0x47160C, 0, 0x74F },
	{ 51875851, 0x4DB624, 0, 0x7FD },
	{ 55798982, 0x5396A4, 0, 0x898 },
	{ 59184735, 0x58A910, 0, 0x91D },
	{ 62000504, 0x5CE0E5, 0, 0x98C },
	{ 64219180, 0x6033BF, 0, 0x9E4 },
	{ 65819382, 0x62996B, 0, 0xA23 },
	{ 66785715, 0x640C00, 0, 0xA49 },
	{ 67108863, 0x6487ED, 0, 0xA56 },
};

// The constant of the even (t squared) term, close to 4 pi at 2^19 but tuned for the multiplier.
#define SH4_FSCA_KC 0x648340

// Shifts right by n, rounding toward minus infinity, without the implementation-defined right shift of a
// negative number.
static inline int64_t sh4FscaAsr(int64_t x, int n) {
	return x < 0 ? ~(~x >> n) : x >> n;
}

// The multiplier: FIPR's truncated radix-4 Booth array, rec (28 bits, signed) recoded and mul (25 bits,
// signed) the multiplicand. The rows of the lowest nine digits are cut below column 16; a negative row is
// its one's complement, so its +1 is lost; the first three rows give a carry into column 16 when at least
// two of their column-15 bits are set; and the parity of rows 6-8's column-16 bits is lost. The rows from
// digit 9 up are exact, so they are one ordinary product. The rounding constant 2^19 is added by the
// caller, into the product register.
static inline int64_t sh4FscaMul(int64_t rec, int64_t mul) {
	uint32_t low = (uint32_t) rec & 0x3FFFF;  // bits 17-0: digits 0-8
	int64_t lowValue = (int64_t) low - (low & 0x20000 ? 0x40000 : 0);
	int64_t sum = (rec - lowValue) * mul;
	uint32_t bits = low << 1;  // with bit -1, which is 0
	int carry15 = 0, parity16 = 0;
	for (int k = 0; k < 9; ++k, bits >>= 2) {
		int digit = (int) (bits & 1) + (int) ((bits >> 1) & 1) - 2 * (int) ((bits >> 2) & 1);
		int64_t magnitude = (int64_t) (digit < 0 ? -digit : digit) * mul;
		int64_t row = (digit < 0 ? ~magnitude : magnitude) * ((int64_t) 1 << (2 * k));
		sum += sh4FscaAsr(row, 16) * 65536;
		if (k < 3) {
			carry15 += (int) (sh4FscaAsr(row, 15) & 1);
		}
		if (k >= 6) {
			parity16 ^= (int) (sh4FscaAsr(row, 16) & 1);
		}
	}
	if (carry15 >= 2) {
		sum += 65536;
	}
	if (parity16) {
		sum -= 65536;
	}
	return sum;
}

// A product register (the product plus 2^19) shifted right u places, as the aligner before the adder
// does: a negative one gets its +1 back.
static inline int64_t sh4FscaAlign(int64_t p, int u) {
	return p >= 0 ? p >> u : -((~p) >> u);
}

// A product register fed back as an operand: the product plus 2^19, shifted right 23 places.
static inline int64_t sh4FscaLatch(int64_t rec, int64_t mul) {
	return sh4FscaAsr(sh4FscaMul(rec, mul) + (1 << 19), 23);
}

// The sine of angle on the 2^-26 grid, from -(2^26 - 1) to 2^26 - 1.
static inline int64_t sh4FscaValue(uint32_t angle) {
	const int64_t round = 1 << 19;
	uint32_t a = angle & 0xFFFF, node = ((a + 512) >> 10) & 63, quadrant = node >> 4;
	int t = (int) ((a + 512) & 1023) - 512;
	// In the second and fourth quarters the node's own word and its complement swap, and the odd terms
	// change sign; in the second half turn the result is negated.
	bool odd = quadrant & 1;
	int m = odd ? 16 - (int) (node & 15) : (int) (node & 15);
	const struct Sh4FscaWord* own = &sh4FscaRom[m];
	const struct Sh4FscaWord* other = &sh4FscaRom[16 - m];
	int64_t dx = (int64_t) t * 8192;
	int64_t square = sh4FscaLatch(dx, dx);  // 8 t^2
	int64_t linear = sh4FscaAlign(sh4FscaMul(other->l, dx) + round, 23 + other->e);
	int64_t cube = sh4FscaLatch(square, dx);
	int64_t cubic = sh4FscaAlign(sh4FscaMul((int64_t) other->q * 32, cube) + round, 26);
	int64_t kt = sh4FscaLatch(SH4_FSCA_KC, dx);
	int64_t kt2 = sh4FscaLatch(dx, kt);
	int64_t even = sh4FscaAlign(sh4FscaMul(own->l, kt2) + round, 27 + own->e);
	int64_t v = (int64_t) own->c0 + (odd ? cubic - linear : linear - cubic) - even;
	return quadrant & 2 ? -v : v;
}

// FSCA's result: the sine of angle as a single, rounded to nearest (ties to even) or toward zero. Zero is
// +0, at both zero crossings.
static inline uint32_t sh4FscaSin(uint32_t angle, bool towardZero) {
	int64_t v = sh4FscaValue(angle);
	if (v == 0) {
		return 0;
	}
	uint32_t sign = v < 0 ? 0x80000000u : 0;
	uint64_t magnitude = (uint64_t) (v < 0 ? -v : v), mantissa;
	int top = 63 - __builtin_clzll(magnitude);  // the leading one's bit
	if (top <= 23) {
		mantissa = magnitude << (23 - top);
	} else {
		int shift = top - 23;
		uint64_t rest = magnitude & ((1ull << shift) - 1), half = 1ull << (shift - 1);
		mantissa = magnitude >> shift;
		if (!towardZero && (rest > half || (rest == half && (mantissa & 1)))) {
			if (++mantissa >> 24) {
				mantissa >>= 1;
				++top;
			}
		}
	}
	return sign | (uint32_t) (127 - 26 + top) << 23 | ((uint32_t) mantissa & 0x7FFFFF);
}
