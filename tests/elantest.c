/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// elantest: what the NAOMI 2's Elan hands the tile accelerator for a model's shapes, by the model's and the
// shape's Shadow and Volume bits: the parameters' size, the object list's entry and the vertices' stride.

#include <stdio.h>
#include <string.h>

#include "dc.h"

static int failures, checks;

#define CHECK(what, got, want) \
	do { \
		++checks; \
		unsigned long long g_ = (unsigned long long) (got), w_ = (unsigned long long) (want); \
		if (g_ != w_) { \
			printf("FAIL %s: got %llX, want %llX\n", what, g_, w_); \
			++failures; \
		} \
	} while (0)

enum { PARAMETERS = 0x110000, LISTS = 0x200000, SHAPE = 0x1000 };

static void set(struct DC* dc, uint32_t r, uint32_t v) {
	dc->holly.pvr[r >> 2] = v;
}

static uint32_t word(struct DC* dc, uint32_t a) {
	return dcPeek(dc, a) | (uint32_t) dcPeek(dc, a + 2) << 16;
}

// The CPU stores n words at a, then goes round a loop for a frame
static void store(struct DC* dc, uint32_t a, const uint32_t* v, unsigned n) {
	// mov.l @r1+,r2; mov.l r2,@r0; add #4,r0; dt r3; bf to the first; bra to itself; nop
	static const uint16_t code[] = { 0x6216, 0x2022, 0x7004, 0x4310, 0x8BFA, 0xAFFE, 0x0009 };
	memcpy(dc->ram + 0x10000, code, sizeof(code));
	memcpy(dc->ram + 0x20000, v, 4 * n);
	dc->cpu.regs.pc = 0x8C010000;
	dc->cpu.regs.r[0] = a;
	dc->cpu.regs.r[1] = 0x8C020000;
	dc->cpu.regs.r[3] = n;
	dcRunFrame(dc);
}

static void elan(struct DC* dc, uint32_t at, uint32_t v) {
	memcpy(dc->elanRam + at, &v, 4);
}

static void elanFloats(struct DC* dc, uint32_t at, const float* v, unsigned n) {
	memcpy(dc->elanRam + at, v, 4 * n);
}

// A model (its PCW's bits model) of one textured triangle (its PCW's bits shape) in the middle of the screen,
// and what the opaque list has of it
static void triangle(struct DC* dc, const char* name, uint32_t model, uint32_t shape, bool shadow, bool volumes) {
	static const float corners[3][5] = { { -0.02f, -0.02f, -1, 0, 0 }, { 0.02f, -0.02f, -1, 1, 0 }, { 0, 0.02f, -1, 0, 1 } };
	printf("%s\n", name);
	set(dc, 0x124, LISTS);                 // TA_OL_BASE
	set(dc, 0x128, PARAMETERS);            // TA_ISP_BASE
	set(dc, 0x12C, LISTS + 0x100000);      // TA_OL_LIMIT
	set(dc, 0x130, LISTS);                 // TA_ISP_LIMIT
	set(dc, 0x13C, 14 << 16 | 19);         // TA_GLOB_TILE_CLIP
	set(dc, 0x140, 1);                     // TA_ALLOC_CTRL: opaque lists of 8 words
	set(dc, 0x164, LISTS + 0x10000);       // TA_NEXT_OPB_INIT
	set(dc, 0x074, 0);                     // FPU_SHAD_SCALE: a shadow has the second volume's parameters
	store(dc, 0xA05F8144, (const uint32_t[]) { 0x80000000 }, 1);

	const uint32_t ich[8] = { 0x888C072C | shape, 0x82000000, 0x20080000, 0, 0x20080000, 0, 0x00A, 3 };
	for (unsigned i = 0; i < 8; ++i) {
		elan(dc, SHAPE + 4 * i, ich[i]);
	}
	for (unsigned i = 0; i < 3; ++i) {
		elan(dc, SHAPE + 32 + 24 * i, i == 2 ? 0x80000000 : 0);
		elanFloats(dc, SHAPE + 36 + 24 * i, corners[i], 5);
	}
	store(dc, 0xA9000000, (const uint32_t[]) { 0x08000800 | model, 0x18000000, 0, 0, SHAPE, 1, 32 + 3 * 24, 0 }, 8);

	unsigned header = volumes ? 5 : 3, stride = volumes ? 11 : 7;
	CHECK("the parameters' size", dc->holly.pvr[0x138 >> 2] - PARAMETERS, 4 * (header + 3 * stride));
	// the tile in the middle: its list's first entry (a strip: bit 24 the shadow, 21-23 a volume's words
	// past the position, 0-20 where)
	uint32_t entry = word(dc, 0xA5000000 + LISTS + 32 * (7 * 20 + 10));
	CHECK("a strip", entry >> 31, 0);
	CHECK("its shadow", entry >> 24 & 1, shadow);
	CHECK("a volume's words", entry >> 21 & 7, 4);
	CHECK("where", 4 * (entry & 0x1FFFFF), PARAMETERS & 0xFFFFF);  // (from PARAM_BASE)
	for (unsigned i = 0; i < 3; ++i) {
		uint32_t z = word(dc, 0xA5000000 + PARAMETERS + 4 * (header + stride * i + 2));
		CHECK("a corner's depth, at its stride", z, 0x3F800000);  // 1
	}
}

int main(void) {
	struct DC* dc = dcCreate();
	if (!dc) {
		printf("elantest: no memory\n");
		return 1;
	}
	dcSetSystem(dc, DC_SYSTEM_NAOMI2);
	// the projection: 512 the scale, the middle at 320, 240
	store(dc, 0xA9000000, (const uint32_t[]) { 0x08000300, 0, 0xC4000000, 0x43A00000, 0xC4000000, 0x43700000, 0, 0 }, 8);
	enum { SHADOW = 0x80, VOLUME = 0x40 };
	triangle(dc, "neither", 0, 0, false, false);
	triangle(dc, "both the shape's", 0, SHADOW | VOLUME, true, true);
	triangle(dc, "both the model's", SHADOW | VOLUME, 0, true, true);
	triangle(dc, "the shadow the model's, the volumes the shape's", SHADOW, VOLUME, true, true);
	triangle(dc, "the volumes alone", VOLUME, 0, false, false);
	printf("elantest: %d checks, %d failed\n", checks, failures);
	dcDestroy(dc);
	return failures != 0;
}
