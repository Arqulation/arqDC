/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The arithmetic under the SH-4's FPU instructions, apart from the CPU's state: what kind of number an
// operand is (section 9's data_type_of), and results rounded to nearest or toward zero as FPSCR.RM asks.
//
// The host always runs in its default mode (round to nearest, no flushing of denormals), so the same
// SH-4 code gives the same bits on every host. A result rounded toward zero is found from the
// nearest one and the exact error of the operation, which the error-free transformations below give
// with ordinary double arithmetic: TwoSum (Knuth) for sums and TwoProduct (Dekker, with Veltkamp's
// split) for products. They need every operation rounded once, so this is built without fused
// multiply-adds (-ffp-contract=off) or anything like -ffast-math.

#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// An operand's kind, as data_type_of() returns it. With FPSCR.DN set, a denormalized number is a zero.
enum { SH4_FP_NORM, SH4_FP_PZERO, SH4_FP_NZERO, SH4_FP_DENORM, SH4_FP_PINF, SH4_FP_NINF, SH4_FP_QNAN, SH4_FP_SNAN };

// The quiet NaNs the SH-4 produces (6.2.2). Its signaling NaNs are the ones whose fraction has its top
// bit set, the opposite of IEEE 754-2008's convention.
#define SH4_QNAN_S 0x7FBFFFFFu
#define SH4_QNAN_D 0x7FF7FFFFFFFFFFFFull

static inline float sh4F(uint32_t u) {
	float f;
	memcpy(&f, &u, 4);
	return f;
}

static inline uint32_t sh4FBits(float f) {
	uint32_t u;
	memcpy(&u, &f, 4);
	return u;
}

static inline double sh4D(uint64_t u) {
	double d;
	memcpy(&d, &u, 8);
	return d;
}

static inline uint64_t sh4DBits(double d) {
	uint64_t u;
	memcpy(&u, &d, 8);
	return u;
}

static inline int sh4TypeS(uint32_t v, bool dn) {
	uint32_t abs = v & 0x7FFFFFFF;
	if (abs < 0x00800000) {
		if (dn || abs == 0) {
			return v >> 31 ? SH4_FP_NZERO : SH4_FP_PZERO;
		}
		return SH4_FP_DENORM;
	}
	if (abs < 0x7F800000) {
		return SH4_FP_NORM;
	}
	if (abs == 0x7F800000) {
		return v >> 31 ? SH4_FP_NINF : SH4_FP_PINF;
	}
	return abs < 0x7FC00000 ? SH4_FP_QNAN : SH4_FP_SNAN;
}

static inline int sh4TypeD(uint64_t v, bool dn) {
	uint64_t abs = v & 0x7FFFFFFFFFFFFFFFull;
	if (abs < 0x0010000000000000ull) {
		if (dn || abs == 0) {
			return v >> 63 ? SH4_FP_NZERO : SH4_FP_PZERO;
		}
		return SH4_FP_DENORM;
	}
	if (abs < 0x7FF0000000000000ull) {
		return SH4_FP_NORM;
	}
	if (abs == 0x7FF0000000000000ull) {
		return v >> 63 ? SH4_FP_NINF : SH4_FP_PINF;
	}
	return abs < 0x7FF8000000000000ull ? SH4_FP_QNAN : SH4_FP_SNAN;
}

static inline bool sh4IsZero(int type) {
	return type == SH4_FP_PZERO || type == SH4_FP_NZERO;
}

static inline bool sh4IsInf(int type) {
	return type == SH4_FP_PINF || type == SH4_FP_NINF;
}

// An operand as a value: a denormalized one that FPSCR.DN makes a zero keeps its sign.
static inline float sh4ValueS(uint32_t v, int type) {
	return sh4IsZero(type) ? sh4F(v & 0x80000000u) : sh4F(v);
}

static inline double sh4ValueD(uint64_t v, int type) {
	return sh4IsZero(type) ? sh4D(v & 0x8000000000000000ull) : sh4D(v);
}

// a + b = s + *e exactly.
static inline double sh4TwoSum(double a, double b, double* e) {
	double s = a + b;
	double bb = s - a;
	*e = (a - (s - bb)) + (b - bb);
	return s;
}

static inline void sh4Split(double a, double* hi, double* lo) {
	double c = 134217729.0 * a;  // 2^27 + 1
	double h = c - (c - a);
	*hi = h;
	*lo = a - h;
}

// a * b = p + *e exactly (while nothing overflows or underflows).
static inline double sh4TwoProduct(double a, double b, double* e) {
	double p = a * b;
	double ah, al, bh, bl;
	sh4Split(a, &ah, &al);
	sh4Split(b, &bh, &bl);
	*e = ((ah * bh - p) + ah * bl + al * bh) + al * bl;
	if (!isfinite(*e)) {
		*e = 0;
	}
	return p;
}

// The single precision value of hi + lo, where hi is a double and lo is no more than half an ulp of
// it: to nearest (ties to even), or toward zero with rz. *inexact says whether it isn't exact. A value
// past the largest single comes out infinite (to nearest), for the caller's overflow check.
static inline float sh4RoundS(double hi, double lo, bool rz, bool* inexact) {
	float f = (float) hi;
	if (isinf(f)) {
		*inexact = true;
		return f;
	}
	if (rz) {
		if (fabs((double) f) > fabs(hi) || ((double) f == hi && lo != 0 && (lo < 0) != (hi < 0))) {
			f = nextafterf(f, 0.0f);
		}
	} else if (lo != 0 && (double) f != hi) {
		// hi may be exactly halfway between two singles, where the rest decides
		float g = (double) f > hi ? nextafterf(f, -INFINITY) : nextafterf(f, INFINITY);
		if (((double) f + (double) g) * 0.5 == hi && (lo > 0) == ((double) g > hi)) {
			f = g;
		}
	}
	*inexact = (double) f != hi || lo != 0;
	return f;
}

// The same for a double result: hi is the operation rounded to nearest by the host, lo the sign (and
// about the size) of what that left out.
static inline double sh4RoundD(double hi, double lo, bool rz, bool* inexact) {
	*inexact = lo != 0 || isinf(hi);
	if (rz && lo != 0 && !isinf(hi) && (lo < 0) != (hi < 0)) {
		hi = nextafter(hi, 0.0);
	}
	return hi;
}

// The exact results of the four operations and the square root, as (hi, lo) for the rounding above.
static inline double sh4ExactDiv(double a, double b, double* lo) {
	double q = a / b;
	double e;
	double p = sh4TwoProduct(q, b, &e);
	double r = (a - p) - e;  // a - q * b exactly: p is close enough to a for the subtraction to be exact
	*lo = r / b;
	return q;
}

static inline double sh4ExactSqrt(double a, double* lo) {
	double s = sqrt(a);
	double e;
	double p = sh4TwoProduct(s, s, &e);
	double r = (a - p) - e;
	*lo = s != 0 ? r / (2 * s) : 0;
	return s;
}
