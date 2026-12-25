/* Copyright (c) 2026 Magnominus
 * Copyright (c) 2026 Stefanos Kornilios Mitsis Poiitidis
 *
 * SPDX-License-Identifier: MIT
 *
 * This file follows Stefanos Kornilios Mitsis Poiitidis's bit-exact models of the SH-4's FIPR, FTRV,
 * FSCA and FSRRA, from sh4_fpu_approx.h (https://gist.github.com/skmp/4bd7b38149fc455978b5104201573236),
 * which is under the MIT license, and is under it too:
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

// The SH7091's FIPR block: four truncated multipliers, an aligner for each product, a four-input adder and
// one rounding to single precision (the model cites Hitachi's US patent 6,038,582 for it; FSCA's method is
// Hitachi's US 6,327,605). FIPR uses it once and FTRV four times; FSCA and FSRRA are short microprograms
// on it, evaluating a cubic around a node of a small table and feeding products back as operands. The
// values here are the bits the chip gives: the model this follows was checked against a Dreamcast by its
// author (every FSCA angle; every positive normal FSRRA operand rounding to nearest; tens of millions of
// FIPR and FTRV operands, both rounding modes), and tests/fscatest.c checks FSCA against a table of sines
// read from a console. sh4.inc puts the cause bits into FPSCR, takes the traps and handles FPSCR.PR.
//
// The cause bits returned here are FPSCR's cause field: I = 1, U = 2, O = 4, Z = 8, V = 16, E = 32.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#define SH4_FIPR_QNAN 0x7FBFFFFFu

// Shifts right by n, rounding toward minus infinity, without the implementation-defined right shift of a
// negative number.
static inline int64_t sh4FiprAsr(int64_t x, int n) {
	return x < 0 ? ~(~x >> n) : x >> n;
}

// The highest set bit of x (x > 0).
static inline int sh4FiprTop(uint64_t x) {
#if defined(__GNUC__)
	return 63 - __builtin_clzll(x);
#else
	int top = 0;
	while (x >>= 1) {
		++top;
	}
	return top;
#endif
}

// The multiplier: a truncated radix-4 Booth array, rec (28 bits, signed) recoded and mul (25 bits, signed)
// the multiplicand. The rows of the lowest nine digits are cut below column 16; a negative row is its
// one's complement, so its +1 is lost; the first three rows give a carry into column 16 when at least two
// of their column-15 bits are set; and the parity of rows 6-8's column-16 bits is lost. The rows from
// digit 9 up are exact, so they are one ordinary product. The product register adds 2^19 to this.
//
// Worked out as the exact product less what the array loses: the nine low digits' rows add up to their
// value times mul, less a 1 at each negative digit's place, so only each row's bits below column 17
// matter, and those come from 32-bit arithmetic.
static inline int64_t sh4FiprMul(int64_t rec, int64_t mul) {
	// Each digit's row before its shift, by bits 2k+1, 2k and 2k-1: 0, m, m, 2m, ~2m, ~m, ~m, 0
	uint32_t m = (uint32_t) mul, rows[8] = { 0, m, m, 2 * m, ~(2 * m), ~m, ~m, 0 };
	uint32_t bits = ((uint32_t) rec & 0x3FFFF) << 1, lost = 0, carry15 = 0, parity16 = 0;
#define SH4_FIPR_ROW(k)                                                                  \
	{                                                                                    \
		uint32_t b = (bits >> (2 * (k))) & 7, row = rows[b] << (2 * (k));                \
		lost += (row & 0xFFFF) + ((uint32_t) (b - 4 < 3) << (2 * (k)));  /* 4-6: negative */ \
		if ((k) < 3) carry15 += (row >> 15) & 1;                                         \
		if ((k) >= 6) parity16 ^= (row >> 16) & 1;                                       \
	}
	SH4_FIPR_ROW(0) SH4_FIPR_ROW(1) SH4_FIPR_ROW(2) SH4_FIPR_ROW(3) SH4_FIPR_ROW(4)
	SH4_FIPR_ROW(5) SH4_FIPR_ROW(6) SH4_FIPR_ROW(7) SH4_FIPR_ROW(8)
#undef SH4_FIPR_ROW
	return rec * mul - (int64_t) lost + (carry15 >= 2 ? 65536 : 0) - (parity16 ? 65536 : 0);
}

// A product register (the product plus 2^19) shifted right u places, as the aligner before the adder
// does: a negative one gets its +1 back.
static inline int64_t sh4FiprAlign(int64_t p, int u) {
	return p >= 0 ? p >> u : -((~p) >> u);
}

// A product register fed back as an operand: the product plus 2^19, shifted right 23 places.
static inline int64_t sh4FiprLatch(int64_t rec, int64_t mul) {
	return sh4FiprAsr(sh4FiprMul(rec, mul) + (1 << 19), 23);
}

// ---- FIPR and FTRV

// The sum of the aligned product registers (exponent emax: the largest product's biased exponents
// added) rounded once to single precision, with the cause bits it raises.
static inline uint32_t sh4FiprRound(int64_t sum, int emax, bool towardZero, bool dn, unsigned* cause) {
	if (sum == 0) {
		*cause = 1 | 2;
		return 0;
	}
	int64_t negative = -(int64_t) (sum < 0);  // all ones for a negative sum
	uint32_t sign = (uint32_t) negative & 0x80000000u;
	uint64_t magnitude = (uint64_t) ((sum ^ negative) - negative), q;
	int top = sh4FiprTop(magnitude);
	int e = top + emax - 280 + 127;  // the biased exponent, before rounding
	int shift = top - 23;
	if (e < 1 && !dn) {
		shift += 1 - e;  // rounded at the denormalized number's place
	}
	if (shift >= 62) {
		q = 0;
	} else if (shift > 0) {
		uint64_t rest = magnitude & ((1ull << shift) - 1), half = 1ull << (shift - 1);
		q = magnitude >> shift;
		if (!towardZero && (rest > half || (rest == half && (q & 1)))) {
			++q;
		}
	} else {
		q = magnitude << -shift;
	}
	if (e < 1 && !dn) {
		*cause = 1 | 2;
		return sign | (uint32_t) q;  // a carry into bit 23 is the smallest normal number
	}
	if (q >> 24) {
		q >>= 1;
		++e;
	}
	if (e < 1) {
		*cause = 1 | 2;
		return sign;
	}
	if (e >= 255) {
		*cause = 1 | 4;
		return sign | (towardZero ? 0x7F7FFFFF : 0x7F800000);
	}
	*cause = 1;
	return sign | (uint32_t) e << 23 | ((uint32_t) q & 0x7FFFFF);
}


// The common case: every operand a normal number or a zero (with dn, a denormalized number is one), so
// no product is special and each product register is at least 2^26. The products and the bounds on
// their sum are worked out without branching on the operands; when the bounds round alike that is the
// result, as in sh4FiprDot(), and otherwise the array's products are summed as there. Returns false,
// with nothing done, for the full model.
static inline bool sh4FiprDotQuick(const uint32_t* a, int as, const uint32_t* b, int bs, bool towardZero, bool dn,
		uint32_t* result, unsigned* cause) {
	int exps[4], emax = 0;
	int64_t q[4];
	uint32_t low[4], high[4], negative[4], valids[4], recs[4], muls[4];
	for (int i = 0; i < 4; ++i) {
		uint32_t x = a[i * as], y = b[i * bs];
		uint32_t ex = (x >> 23) & 0xFF, ey = (y >> 23) & 0xFF;
		if (ex == 255 || ey == 255 || (!dn && ((ex == 0 && (x & 0x7FFFFF)) || (ey == 0 && (y & 0x7FFFFF))))) {
			return false;
		}
		uint32_t valid = (ex != 0) & (ey != 0) & (ex + ey > 75);
		recs[i] = (y & 0x7FFFFF) | 0x800000;
		muls[i] = (x & 0x7FFFFF) | 0x800000;
		valids[i] = valid;
		int64_t e = (int64_t) recs[i] * muls[i] + (1 << 19);
		uint32_t r = (uint32_t) e & 0xFFFFF;
		q[i] = valid ? e >> 20 : 0;
		low[i] = valid & (r < 655360);
		high[i] = valid & (r >= 983040);
		exps[i] = valid ? (int) (ex + ey) : 0;
		negative[i] = (x ^ y) >> 31;
		emax = exps[i] > emax ? exps[i] : emax;
	}
	int64_t lo = 0, hi = 0;
	for (int i = 0; i < 4; ++i) {
		int d = emax - exps[i];
		d = d > 40 ? 40 : d;  // a product left out has exps 0 and q 0
		int64_t l = (q[i] - low[i]) >> d, h = (q[i] + high[i]) >> d;
		lo += negative[i] ? -h : l;
		hi += negative[i] ? -l : h;
	}
	// (bounds that meet are the sum: each product's do, the array's product register lying between)
	if (lo <= 0 && hi >= 0 && lo != hi) {
		goto exact;
	}
	// The end nearer zero first; selected with masks, the sum's sign being as likely either way
	int64_t negativeSum = -(int64_t) (hi < 0), near = (lo & ~negativeSum) | (hi & negativeSum),
		far = (hi & ~negativeSum) | (lo & negativeSum);
	unsigned causeA, causeB;
	uint32_t ra = sh4FiprRound(near, emax, towardZero, dn, &causeA);
	if (lo != hi) {
		uint64_t ma = (uint64_t) ((near ^ negativeSum) - negativeSum), mb = (uint64_t) ((far ^ negativeSum) - negativeSum);
		uint32_t rb = sh4FiprRound(far, emax, towardZero, dn, &causeB);
		if (ra != rb || causeA != causeB || sh4FiprTop(ma) != sh4FiprTop(mb)) {
			goto exact;
		}
	}
	*result = ra;
	*cause = causeA;
	return true;
exact:;
	// the array's product registers, aligned by truncation and added (none left out is 0)
	int64_t sum = 0;
	for (int i = 0; i < 4; ++i) {
		int d = emax - exps[i];
		d = d > 40 ? 40 : d;
		int64_t p = valids[i] ? (sh4FiprMul(recs[i], muls[i]) + (1 << 19)) >> 20 : 0;
		p >>= d;
		sum += negative[i] ? -p : p;
	}
	*result = sh4FiprRound(sum, emax, towardZero, dn, cause);
	return true;
}

// One inner product: a[0], a[as], a[2 as], a[3 as] are the multiplicands (FIPR's FVm, FTRV's vector) and
// b[0], b[bs], ... the operands the multiplier recodes (FIPR's FVn, FTRV's row of XMTRX). Each product's
// 24-bit fractions go through the array and keep 28 bits; the products are aligned to the largest one by
// truncation (no guard bits), added exactly, and the sum rounded once, to nearest (ties to even, with
// everything below the rounding point counted) or toward zero. Returns the result and, in *cause, the
// cause bits it raises.
//
// A product with a zero operand, or whose biased exponents add up to 75 or less, is left out. With dn
// (FPSCR.DN) a denormalized operand is a zero and a result below the normal range a signed zero; without
// it a denormalized operand goes in as it is (exponent 1, no hidden bit) and such a result is a
// denormalized number, rounded once at its own place. Any NaN, an infinity times zero, or infinities of
// both signs give the quiet NaN (invalid for a signaling NaN, infinity times zero and the infinities);
// one infinity keeps its sign, and two or more of the same sign take product 0's sign, whatever product 0
// is (measured, for FIPR and FTRV). An exact zero sum is +0, inexact and underflowing; an overflow is
// infinity, or the largest number rounding toward zero.
static inline uint32_t sh4FiprDot(const uint32_t* a, int as, const uint32_t* b, int bs, bool towardZero, bool dn,
		unsigned* cause) {
	uint32_t quick;
	if (sh4FiprDotQuick(a, as, b, bs, towardZero, dn, &quick, cause)) {
		return quick;
	}
	bool nan = false, invalid = false;
	int positiveInf = 0, negativeInf = 0, count = 0;
	uint32_t sign0 = (a[0] ^ b[0]) >> 31;
	bool negatives[4];
	int exps[4];
	int64_t products[4], recs[4], muls[4];
	for (int i = 0; i < 4; ++i) {
		uint32_t x = a[i * as], y = b[i * bs], fx = x & 0x7FFFFF, fy = y & 0x7FFFFF;
		int ex = (x >> 23) & 0xFF, ey = (y >> 23) & 0xFF;
		bool negative = (x ^ y) >> 31;
		bool zeroX = ex == 0 && (dn || fx == 0), zeroY = ey == 0 && (dn || fy == 0);
		bool infX = ex == 255 && fx == 0, infY = ey == 255 && fy == 0;
		bool nanX = ex == 255 && fx != 0, nanY = ey == 255 && fy != 0;
		if (nanX || nanY) {
			nan = true;
			invalid |= (nanX && (fx & 0x400000)) || (nanY && (fy & 0x400000));  // a signaling one
			continue;
		}
		if ((infX && zeroY) || (infY && zeroX)) {
			nan = invalid = true;
			continue;
		}
		if (infX || infY) {
			if (negative) {
				++negativeInf;
			} else {
				++positiveInf;
			}
			continue;
		}
		if (zeroX || zeroY) {
			continue;
		}
		if (ex == 0) {
			ex = 1;
		} else {
			fx |= 0x800000;
		}
		if (ey == 0) {
			ey = 1;
		} else {
			fy |= 0x800000;
		}
		if (ex + ey <= 75) {
			continue;
		}
		negatives[count] = negative;
		exps[count] = ex + ey;
		recs[count] = fy;
		muls[count] = fx;
		++count;
	}
	if (positiveInf && negativeInf) {
		nan = invalid = true;
	}
	if (nan) {
		*cause = invalid ? 16 : 0;
		return SH4_FIPR_QNAN;
	}
	*cause = 0;
	if (positiveInf + negativeInf >= 2) {
		return sign0 << 31 | 0x7F800000;
	}
	if (positiveInf || negativeInf) {
		return positiveInf ? 0x7F800000 : 0xFF800000;
	}
	int emax = 0;
	for (int i = 0; i < count; ++i) {
		if (exps[i] > emax) {
			emax = exps[i];
		}
	}
	// First without the array's losses: the exact product plus 2^19, whose product register can only be
	// one less (the lost bits, at most 655360 below column 20 with the parity's) or one more (the
	// carry, 65536). With every product register at least 1 (so none is left out), the sums the
	// registers can give run from lo to hi, and rounding is monotonic: when both ends round to the same
	// bits with the same exponent, every sum between does, and that is the chip's result.
	{
		bool sure = count > 0;
		int64_t lo = 0, hi = 0;
		for (int i = 0; i < count && sure; ++i) {
			int64_t e = recs[i] * muls[i] + (1 << 19), q = e >> 20, r = e & 0xFFFFF;
			int d = emax - exps[i];
			int64_t low = d >= 40 ? 0 : (q - (r < 655360)) >> d, high = d >= 40 ? 0 : (q + (r >= 983040)) >> d;
			sure = q >= 2;
			lo += negatives[i] ? -high : low;
			hi += negatives[i] ? -low : high;
		}
		if (sure && (lo > 0 || hi < 0)) {
			uint64_t a = (uint64_t) (lo > 0 ? lo : -hi), b = (uint64_t) (lo > 0 ? hi : -lo);
			unsigned causeA, causeB;
			uint32_t ra = sh4FiprRound(lo > 0 ? lo : hi, emax, towardZero, dn, &causeA);
			if (lo == hi) {
				*cause = causeA;
				return ra;
			}
			uint32_t rb = sh4FiprRound(lo > 0 ? hi : lo, emax, towardZero, dn, &causeB);
			if (ra == rb && causeA == causeB && sh4FiprTop(a) == sh4FiprTop(b)) {
				*cause = causeA;
				return ra;
			}
		}
	}
	// Otherwise the array's products, the ones of 0 left out
	{
		int kept = 0;
		for (int i = 0; i < count; ++i) {
			int64_t p = (sh4FiprMul(recs[i], muls[i]) + (1 << 19)) >> 20;  // the 28-bit product register
			if (p != 0) {
				negatives[kept] = negatives[i];
				exps[kept] = exps[i];
				products[kept] = p;
				++kept;
			}
		}
		count = kept;
	}
	emax = 0;
	for (int i = 0; i < count; ++i) {
		if (exps[i] > emax) {
			emax = exps[i];
		}
	}
	int64_t sum = 0;
	for (int i = 0; i < count; ++i) {
		int d = emax - exps[i];
		int64_t p = d >= 40 ? 0 : products[i] >> d;
		sum += negatives[i] ? -p : p;
	}
	return sh4FiprRound(sum, emax, towardZero, dn, cause);
}

// sh4FiprDotQuick()'s exact sum alone, for a row of FTRV whose bounds could round apart: every operand
// normal or zero (with dn, a denormalized one is a zero) and the sum not known to be zero.
static inline uint32_t sh4FiprDotExact(const uint32_t* a, const uint32_t* b, int bs, bool towardZero, bool dn,
		unsigned* cause) {
	int exps[4], emax = 0;
	for (int i = 0; i < 4; ++i) {
		uint32_t ex = (a[i] >> 23) & 0xFF, ey = (b[i * bs] >> 23) & 0xFF;
		exps[i] = ex != 0 && ey != 0 && ex + ey > 75 ? (int) (ex + ey) : 0;
		emax = exps[i] > emax ? exps[i] : emax;
	}
	int64_t sum = 0;
	for (int i = 0; i < 4; ++i) {
		if (exps[i]) {
			uint32_t x = a[i], y = b[i * bs];
			int64_t p = (sh4FiprMul((y & 0x7FFFFF) | 0x800000, (x & 0x7FFFFF) | 0x800000) + (1 << 19)) >> 20;
			int d = emax - exps[i];
			p >>= d > 40 ? 40 : d;
			sum += (x ^ y) >> 31 ? -p : p;
		}
	}
	return sh4FiprRound(sum, emax, towardZero, dn, cause);
}

// FTRV's four inner products: r[i] = sh4FiprDot(v, 1, &xf[i], 4, ...), the causes together in the result.
// On AArch64 the common case is worked out for the four rows at once, a row in each 32-bit lane: with
// every operand normal or zero, a product's register less its low 20 bits is under 2^29, so the bounds
// of sh4FiprDotQuick() add up in 32 bits, and the rounding of both ends goes in the lanes too. A row
// whose ends could round apart, whose sum could be zero, or whose result leaves the normal range goes
// to sh4FiprDot() alone; so does every row when an operand is an infinity, a NaN or (without dn) a
// denormalized number.
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>

static inline unsigned sh4FiprFtrv(const uint32_t* v, const uint32_t* xf, bool towardZero, bool dn, uint32_t* r) {
	uint32x4_t emax = vdupq_n_u32(0), bad = vdupq_n_u32(0), sticky = vdupq_n_u32(0);
	uint32x4_t exps[4], qs[4], lows[4], highs[4], negatives[4];
	const uint32x4_t expMask = vdupq_n_u32(0xFF), fracMask = vdupq_n_u32(0x7FFFFF);
	for (int j = 0; j < 4; ++j) {
		uint32_t x = v[j], ex = (x >> 23) & 0xFF;
		uint32x4_t y = vld1q_u32(&xf[4 * j]);
		uint32x4_t ey = vandq_u32(vshrq_n_u32(y, 23), expMask), fy = vandq_u32(y, fracMask);
		bad = vorrq_u32(bad, vceqq_u32(ey, expMask));
		if (!dn) {
			// a denormalized operand: exponent 0 and a fraction
			bad = vorrq_u32(bad, vandq_u32(vceqzq_u32(ey), vtstq_u32(fy, fy)));
		}
		sticky = vorrq_u32(sticky, vdupq_n_u32(ex == 255 || (!dn && ex == 0 && (x & 0x7FFFFF)) ? ~0u : 0));
		uint32x4_t e = vaddq_u32(ey, vdupq_n_u32(ex));
		uint32x4_t valid = vandq_u32(vtstq_u32(ey, ey), vcgtq_u32(e, vdupq_n_u32(75)));
		if (ex == 0) {
			valid = vdupq_n_u32(0);
		}
		uint32x4_t rec = vorrq_u32(fy, vdupq_n_u32(0x800000));
		uint32_t mul = (x & 0x7FFFFF) | 0x800000;
		uint64x2_t p0 = vmlal_n_u32(vdupq_n_u64(1 << 19), vget_low_u32(rec), mul);
		uint64x2_t p1 = vmlal_high_n_u32(vdupq_n_u64(1 << 19), rec, mul);
		uint32x4_t q = vcombine_u32(vshrn_n_u64(p0, 20), vshrn_n_u64(p1, 20));
		uint32x4_t rest = vandq_u32(vcombine_u32(vmovn_u64(p0), vmovn_u64(p1)), vdupq_n_u32(0xFFFFF));
		qs[j] = vandq_u32(q, valid);
		lows[j] = vandq_u32(vcltq_u32(rest, vdupq_n_u32(655360)), valid);    // all ones: one less
		highs[j] = vandq_u32(vcgeq_u32(rest, vdupq_n_u32(983040)), valid);   // all ones: one more
		exps[j] = vandq_u32(e, valid);
		negatives[j] = vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_u32(veorq_u32(y, vdupq_n_u32(x))), 31));
		emax = vmaxq_u32(emax, exps[j]);
	}
	unsigned all = 0, done = 0;
	bool checked = vmaxvq_u32(vorrq_u32(bad, sticky)) == 0;  // no operand special: rows left are exact sums
	if (checked) {
		int32x4_t lo = vdupq_n_s32(0), hi = vdupq_n_s32(0);
		for (int j = 0; j < 4; ++j) {
			uint32x4_t d = vminq_u32(vsubq_u32(emax, exps[j]), vdupq_n_u32(40));
			int32x4_t shift = vnegq_s32(vreinterpretq_s32_u32(d));
			// q - low and q + high, lows and highs being 0 or all ones
			int32x4_t l = vreinterpretq_s32_u32(vshlq_u32(vaddq_u32(qs[j], lows[j]), shift));
			int32x4_t h = vreinterpretq_s32_u32(vshlq_u32(vsubq_u32(qs[j], highs[j]), shift));
			lo = vaddq_s32(lo, vbslq_s32(negatives[j], vnegq_s32(h), l));
			hi = vaddq_s32(hi, vbslq_s32(negatives[j], vnegq_s32(l), h));
		}
		// a row whose bounds take in zero goes alone; otherwise both ends have the sum's sign
		uint32x4_t straddle = vandq_u32(vcleq_s32(lo, vdupq_n_s32(0)), vcgeq_s32(hi, vdupq_n_s32(0)));
		uint32x4_t negativeSum = vcltq_s32(hi, vdupq_n_s32(0));
		uint32x4_t ma = vreinterpretq_u32_s32(vabsq_s32(lo)), mb = vreinterpretq_u32_s32(vabsq_s32(hi));
		uint32x4_t topA = vsubq_u32(vdupq_n_u32(31), vclzq_u32(ma)), topB = vsubq_u32(vdupq_n_u32(31), vclzq_u32(mb));
		int32x4_t shiftA = vreinterpretq_s32_u32(vsubq_u32(topA, vdupq_n_u32(23)));
		int32x4_t shiftB = vreinterpretq_s32_u32(vsubq_u32(topB, vdupq_n_u32(23)));
		uint32x4_t ra, rb;
		{
			// rounded at bit shift (shift > 0) or moved up (shift <= 0); to nearest, ties to even
			int32x4_t s = shiftA;
			uint32x4_t up = vcgtq_s32(s, vdupq_n_s32(0));
			uint32x4_t bias = vdupq_n_u32(0);
			if (!towardZero) {
				uint32x4_t half1 = vsubq_u32(vshlq_u32(vdupq_n_u32(1), vsubq_s32(s, vdupq_n_s32(1))), vdupq_n_u32(1));
				uint32x4_t odd = vandq_u32(vshlq_u32(ma, vnegq_s32(s)), vdupq_n_u32(1));
				bias = vandq_u32(vaddq_u32(half1, odd), up);
			}
			ra = vshlq_u32(vaddq_u32(ma, bias), vnegq_s32(s));
			s = shiftB;
			up = vcgtq_s32(s, vdupq_n_s32(0));
			bias = vdupq_n_u32(0);
			if (!towardZero) {
				uint32x4_t half1 = vsubq_u32(vshlq_u32(vdupq_n_u32(1), vsubq_s32(s, vdupq_n_s32(1))), vdupq_n_u32(1));
				uint32x4_t odd = vandq_u32(vshlq_u32(mb, vnegq_s32(s)), vdupq_n_u32(1));
				bias = vandq_u32(vaddq_u32(half1, odd), up);
			}
			rb = vshlq_u32(vaddq_u32(mb, bias), vnegq_s32(s));
		}
		// a carry out of the rounding: one place up
		uint32x4_t carry = vshrq_n_u32(ra, 24);
		ra = vshlq_u32(ra, vnegq_s32(vreinterpretq_s32_u32(carry)));
		// the biased exponent + 153: at least 1 before the carry (below, sh4FiprRound() rounds a
		// denormalized number at its own place) and at most 254 after it
		uint32x4_t before = vaddq_u32(topA, emax), ebias = vaddq_u32(before, carry);
		uint32x4_t okE = vandq_u32(vcgeq_u32(before, vdupq_n_u32(154)), vcleq_u32(ebias, vdupq_n_u32(153 + 254)));
		uint32x4_t carryB = vshrq_n_u32(rb, 24);
		rb = vshlq_u32(rb, vnegq_s32(vreinterpretq_s32_u32(carryB)));
		uint32x4_t same = vandq_u32(vandq_u32(vceqq_u32(ra, rb), vceqq_u32(topA, topB)), vceqq_u32(carry, carryB));
		// a sum known to be zero (every product left out, or bounds meeting at zero) is +0, inexact and
		// underflowing
		uint32x4_t zero = vandq_u32(vceqzq_s32(lo), vceqzq_s32(hi));
		uint32x4_t ok = vandq_u32(vandq_u32(same, okE), vmvnq_u32(straddle));
		uint32x4_t bits = vorrq_u32(vorrq_u32(vandq_u32(negativeSum, vdupq_n_u32(0x80000000u)),
				vshlq_n_u32(vsubq_u32(ebias, vdupq_n_u32(153)), 23)), vandq_u32(ra, fracMask));
		vst1q_u32(r, vbicq_u32(bits, zero));
		// the rows done as a bit each, and whether any is zero
		static const uint32_t laneBits[4] = { 1, 2, 4, 8 };
		uint32x4_t lanes = vld1q_u32(laneBits);
		done = vaddvq_u32(vandq_u32(vorrq_u32(ok, zero), lanes));
		unsigned zeros = vaddvq_u32(vandq_u32(zero, lanes));
		// a rounded sum in the normal range is inexact, as sh4FiprRound() has it
		all = (done & ~zeros ? 1 : 0) | (zeros ? 1 | 2 : 0);
	}
	for (int i = 0; i < 4; ++i) {
		if (!(done >> i & 1)) {
			unsigned cause;
			r[i] = checked ? sh4FiprDotExact(v, &xf[i], 4, towardZero, dn, &cause)
				: sh4FiprDot(v, 1, &xf[i], 4, towardZero, dn, &cause);
			all |= cause;
		}
	}
	return all;
}
#else
static inline unsigned sh4FiprFtrv(const uint32_t* v, const uint32_t* xf, bool towardZero, bool dn, uint32_t* r) {
	unsigned all = 0;
	for (int i = 0; i < 4; ++i) {
		unsigned cause;
		r[i] = sh4FiprDot(v, 1, &xf[i], 4, towardZero, dn, &cause);
		all |= cause;
	}
	return all;
}
#endif

// ---- FSCA
//
// The angle is FPUL's low 16 bits, a turn being 65536. The turn is cut into 64 nodes 1024 apart, and t,
// from -512 to 511, is the angle's offset from the nearest node. The sum is an integer on a 2^-26 grid.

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
	int64_t square = sh4FiprLatch(dx, dx);  // 8 t^2
	int64_t linear = sh4FiprAlign(sh4FiprMul(other->l, dx) + round, 23 + other->e);
	int64_t cube = sh4FiprLatch(square, dx);
	int64_t cubic = sh4FiprAlign(sh4FiprMul((int64_t) other->q * 32, cube) + round, 26);
	int64_t kt = sh4FiprLatch(SH4_FSCA_KC, dx);
	int64_t kt2 = sh4FiprLatch(dx, kt);
	int64_t even = sh4FiprAlign(sh4FiprMul(own->l, kt2) + round, 27 + own->e);
	int64_t v = (int64_t) own->c0 + (odd ? cubic - linear : linear - cubic) - even;
	return quadrant & 2 ? -v : v;
}

// A sum on that grid as a single, rounded to nearest (ties to even) or toward zero. Zero is +0.
static inline uint32_t sh4FscaRound(uint32_t magnitude, uint32_t sign, bool towardZero) {
	if (!magnitude) {
		return 0;
	}
	int top = sh4FiprTop(magnitude);
	uint32_t mantissa;
	if (top <= 23) {
		mantissa = magnitude << (23 - top);
	} else {
		int shift = top - 23;
		uint32_t rest = magnitude & ((1u << shift) - 1), half = 1u << (shift - 1);
		mantissa = magnitude >> shift;
		if (!towardZero && (rest > half || (rest == half && (mantissa & 1)))) {
			if (++mantissa >> 24) {
				mantissa >>= 1;
				++top;
			}
		}
	}
	return sign | (uint32_t) (127 - 26 + top) << 23 | (mantissa & 0x7FFFFF);
}

// FSCA's result: the sine of angle as a single. Zero is +0 at both zero crossings. The cosine is the sine
// of angle + H'4000.
static inline uint32_t sh4FscaSin(uint32_t angle, bool towardZero) {
	int64_t v = sh4FscaValue(angle);
	return sh4FscaRound((uint32_t) (v < 0 ? -v : v), v < 0 ? 0x80000000u : 0, towardZero);
}

// The same from a table of the first quarter's sums, filled the first time: the falling quarter is the first
// one backwards but for a few steps of the sum's grid, kept in the entries' lower 5 bits, and the second
// half is the first's negative.
static uint32_t sh4FscaQuarter[0x4001];

static inline uint32_t sh4FscaLook(uint32_t angle, bool towardZero) {
	if (!sh4FscaQuarter[0x4000]) {
		for (uint32_t i = 0; i <= 0x4000; ++i) {
			int32_t up = (int32_t) sh4FscaValue(i), down = (int32_t) sh4FscaValue(0x8000 - i);
			sh4FscaQuarter[i] = (uint32_t) up << 5 | (uint32_t) (down - up + 16);
		}
	}
	uint32_t at = angle & 0x7FFF, entry = sh4FscaQuarter[at <= 0x4000 ? at : 0x8000 - at];
	uint32_t sum = (entry >> 5) + (at > 0x4000 ? (entry & 31) - 16 : 0);
	return sh4FscaRound(sum, (angle & 0x8000) << 16, towardZero);
}

// ---- FSRRA
//
// For a positive normal x = 1.m * 2^parity * 4^k, 1/sqrt(x) is 1/sqrt(1.m * 2^parity) * 2^-k: a table of
// 17 nodes for each parity, and t, the 23-bit fraction m's signed offset from the nearest node (nodes
// 2^19 apart). The sum is on a 2^-26 grid, from 2^25 to 2^26.

// One word: c0, the value at the node; rec1, the slope as a 23-bit field shifted left e1 places; c2 and c3,
// the square's and the cube's coefficients (14 and 9 bits).
struct Sh4FsrraWord {
	uint32_t c0, rec1;
	int e1;
	uint32_t c2, c3;
};

static const struct Sh4FsrraWord sh4FsrraRom[34] = {
	// 1.m: nodes 0-16
	{ 67108864, 0x400000, 2, 12296, 320 },
	{ 65105160, 0x74DFA6, 1, 10566, 260 },
	{ 63270842, 0x6B454D, 1, 9159, 212 },
	{ 61583317, 0x62EA16, 1, 8000, 176 },
	{ 60023991, 0x5B96DF, 1, 7037, 148 },
	{ 58577421, 0x552032, 1, 6228, 124 },
	{ 57230630, 0x4F6360, 1, 5545, 106 },
	{ 55972662, 0x4A4474, 1, 4962, 90 },
	{ 54794160, 0x45ACA4, 1, 4460, 78 },
	{ 53687088, 0x418937, 1, 4029, 68 },
	{ 52644524, 0x7B9555, 0, 3651, 58 },
	{ 51660427, 0x74C814, 0, 3323, 52 },
	{ 50729532, 0x6E94E4, 0, 3035, 46 },
	{ 49847212, 0x68E955, 0, 2779, 40 },
	{ 49009384, 0x63B5B8, 0, 2553, 36 },
	{ 48212432, 0x5EEC9F, 0, 2352, 32 },
	{ 47453132, 0x5A8279, 0, 2174, 28 },
	// 1.m * 2: nodes 0-16
	{ 47453132, 0x5A8279, 1, 8695, 226 },
	{ 46036301, 0x52A463, 1, 7471, 183 },
	{ 44739243, 0x4BDA13, 1, 6476, 151 },
	{ 43545981, 0x45F16B, 1, 5658, 124 },
	{ 42443371, 0x40C371, 1, 4976, 104 },
	{ 41420491, 0x7862D1, 0, 4404, 87 },
	{ 40468166, 0x704598, 0, 3921, 74 },
	{ 39578650, 0x6907AB, 0, 3508, 63 },
	{ 38745321, 0x6288D1, 0, 3154, 55 },
	{ 37962507, 0x5CAE91, 0, 2847, 47 },
	{ 37225301, 0x5762F9, 0, 2581, 41 },
	{ 36529438, 0x5293B8, 0, 2350, 36 },
	{ 35871196, 0x4E3168, 0, 2146, 32 },
	{ 35247303, 0x4A2F01, 0, 1965, 28 },
	{ 34654868, 0x468169, 0, 1805, 25 },
	{ 34091336, 0x431F22, 0, 1664, 22 },
	{ 33554432, 0x400000, 0, 1537, 20 },
};

// 1/sqrt(1.m * 2^parity) on the 2^-26 grid.
static inline int64_t sh4FsrraValue(uint32_t fraction, int parity) {
	const int64_t round = 1 << 19;
	int64_t m = fraction & 0x7FFFFF, node = (m + (1 << 18)) >> 19, t = m - node * (1 << 19);
	const struct Sh4FsrraWord* w = &sh4FsrraRom[(parity ? 17 : 0) + (int) node];
	int64_t dx = t * 16;
	int64_t square = (sh4FiprMul(dx, dx) + round) >> 23;  // never negative
	int64_t linear = sh4FiprAlign(sh4FiprMul(w->rec1, dx) + round, 26 - w->e1);
	int64_t quadratic = sh4FiprAlign(sh4FiprMul((int64_t) w->c2 * 512, square) + round, 29);
	int64_t c3t2 = (sh4FiprMul((int64_t) w->c3 * 256, square) + round) >> 23;  // never negative
	int64_t cubic = sh4FiprAlign(sh4FiprMul(dx, c3t2) + round, 27);
	return (int64_t) w->c0 - linear + quadratic - cubic;
}

// FSRRA's result for a positive normal x, rounded to nearest (ties to even, on the sum's two bits below
// the result) or toward zero. Its exponent depends only on x's.
static inline uint32_t sh4FsrraNormal(uint32_t x, bool towardZero) {
	int e = (int) ((x >> 23) & 0xFF) - 127, parity = e & 1, k = (e - parity) / 2;
	uint64_t w = (uint64_t) sh4FsrraValue(x & 0x7FFFFF, parity);
	int top = w >> 26 ? 26 : 25, shift = top - 23;  // 2^26 only for x a power of 4
	uint64_t q = w >> shift;
	if (!towardZero) {
		uint64_t rest = w & ((1ull << shift) - 1), half = 1ull << (shift - 1);
		if (rest > half || (rest == half && (q & 1))) {
			if (++q >> 24) {
				q >>= 1;
				++top;
			}
		}
	}
	return (uint32_t) (top - 26 - k + 127) << 23 | ((uint32_t) q & 0x7FFFFF);
}

// FSRRA on any operand: the result, and in *cause the cause bits (measured on a console). A positive
// normal number is always inexact, even 1.0; +-0, and a denormalized number with dn, give +-infinity and
// divide by zero; +infinity gives +0 and nothing; a negative number, -infinity and a signaling NaN are
// invalid, and any NaN gives the quiet NaN (no sign or payload kept); a positive denormalized number
// without dn is the FPU error (E, which always traps), a negative one invalid.
static inline uint32_t sh4Fsrra(uint32_t x, bool towardZero, bool dn, unsigned* cause) {
	uint32_t sign = x >> 31, exp = (x >> 23) & 0xFF, fraction = x & 0x7FFFFF;
	if (exp == 0xFF && fraction) {
		*cause = fraction & 0x400000 ? 16 : 0;
		return SH4_FIPR_QNAN;
	}
	if (exp == 0xFF) {
		*cause = sign ? 16 : 0;
		return sign ? SH4_FIPR_QNAN : 0;
	}
	if (exp == 0 && (fraction == 0 || dn)) {
		*cause = 8;
		return sign << 31 | 0x7F800000;
	}
	if (exp == 0) {
		*cause = sign ? 16 : 32;
		return SH4_FIPR_QNAN;
	}
	if (sign) {
		*cause = 16;
		return SH4_FIPR_QNAN;
	}
	*cause = 1;
	return sh4FsrraNormal(x, towardZero);
}
