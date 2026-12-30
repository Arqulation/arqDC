/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// screentest: whether the frame buffer the output reads was written since a render
// (dcFramebufferWrittenSince), which a renderer on the GPU asks before it shows its own picture of it.

#include <stdio.h>
#include <string.h>

#include "dc.h"

// The PVR registers used, by their offsets (System Architecture manual)
enum {
	PVR_VO_BORDER_COL = 0x040, PVR_FB_R_CTRL = 0x044, PVR_FB_W_CTRL = 0x048, PVR_FB_W_LINESTRIDE = 0x04C,
	PVR_FB_R_SOF1 = 0x050, PVR_FB_R_SOF2 = 0x054,
	PVR_FB_R_SIZE = 0x05C, PVR_FB_W_SOF1 = 0x060, PVR_FB_X_CLIP = 0x068, PVR_FB_Y_CLIP = 0x06C,
	PVR_SPG_CONTROL = 0x0D0, PVR_VO_CONTROL = 0x0E8, PVR_SCALER_CTL = 0x0F4,
};

static int checks, failures;

static void check(int line, const char* what, uint64_t got, uint64_t want) {
	++checks;
	if (got != want) {
		++failures;
		printf("line %d: %s: %llX, should be %llX\n", line, what, (unsigned long long) got, (unsigned long long) want);
	}
}
#define CHECK(what, got, want) check(__LINE__, what, (uint64_t) (got), (uint64_t) (want))

// A render of 32 pixels by 2 to a texture at a 64-bit path offset, as render number renders
static void renderAt(struct DC* dc, uint32_t at, uint32_t renders) {
	uint32_t pixels[32 * 2];
	memset(pixels, 0xFF, sizeof(pixels));
	uint32_t* pvr = dc->holly.pvr;
	pvr[PVR_SCALER_CTL / 4] = 0x400;  // one for one
	pvr[PVR_FB_W_CTRL / 4] = 1;  // RGB565
	pvr[PVR_FB_W_SOF1 / 4] = 0x01000000 | at;
	pvr[PVR_FB_W_LINESTRIDE / 4] = 64 / 8;
	pvr[PVR_FB_X_CLIP / 4] = 31u << 16;
	pvr[PVR_FB_Y_CLIP / 4] = 1u << 16;
	dc->core.renders = renders;
	dcWriteRender(dc, pixels, 32, 2);
}

// 640 by 480 in RGB565, as KallistiOS sets it up: the first buffer at at, and interlaced, the second
// field's lines between the first's
static void screenAt(struct DC* dc, uint32_t at, bool interlaced) {
	uint32_t* pvr = dc->holly.pvr;
	uint32_t lines = interlaced ? 240 : 480, skip = interlaced ? 321 : 1;
	pvr[PVR_FB_R_SIZE / 4] = (skip << 20) | ((lines - 1) << 10) | (320 - 1);
	pvr[PVR_FB_R_SOF1 / 4] = at;
	pvr[PVR_FB_R_SOF2 / 4] = at + (interlaced ? 1280 : 0);
	pvr[PVR_SPG_CONTROL / 4] = interlaced ? 0x10 : 0;
}

// The screen's 0x96000 bytes from 0x16780 are 0x2CF00 to 0x158F00 by the 64-bit path, in either half of
// video RAM: KallistiOS's first texture begins in the same 4 KB page, at 0x158F20
static void testScreen(struct DC* dc, bool interlaced) {
	for (uint32_t base = 0x16780; base < 0x800000; base += 0x400000) {
		dc->core.renders = 1;
		dcReset(dc);  // (every page written, in render 1)
		dc->core.renders = 2;
		screenAt(dc, base, interlaced);
		CHECK("nothing written since", dcFramebufferWrittenSince(dc, 2), 0);
		renderAt(dc, 0x158F20, 3);
		CHECK("a render to the texture after the screen", dcFramebufferWrittenSince(dc, 2), 0);
		renderAt(dc, 0x2CE00, 4);
		CHECK("a write before the screen, in its first page", dcFramebufferWrittenSince(dc, 2), 0);
		renderAt(dc, 0x90000, 5);
		CHECK("a write into the screen", dcFramebufferWrittenSince(dc, 2), 1);
		CHECK("a write before the render asked about", dcFramebufferWrittenSince(dc, 6), 0);
		renderAt(dc, 0x2D000, 7);
		CHECK("the screen's first whole page", dcFramebufferWrittenSince(dc, 7), 1);
		renderAt(dc, 0x157F00, 8);
		CHECK("the screen's last whole page", dcFramebufferWrittenSince(dc, 8), 1);
	}
}

// VO_CONTROL's blank_video hides the frame buffer behind the border's colour
static void testBlank(struct DC* dc) {
	static uint32_t pixels[640 * 480];
	uint32_t* pvr = dc->holly.pvr;
	unsigned width = 0, height = 0;
	screenAt(dc, 0x200000, true);
	pvr[PVR_FB_R_CTRL / 4] = 1 << 2 | 1;
	memset(dc->holly.vram, 0xFF, 0x800000);
	pvr[PVR_VO_BORDER_COL / 4] = 0x123456;
	pvr[PVR_VO_CONTROL / 4] = 0x160000;
	CHECK("the output is on", dcFramebuffer(dc, pixels, &width, &height), 1);
	CHECK("and shows the frame buffer", pixels[1234], 0xF8FCF8);
	pvr[PVR_VO_CONTROL / 4] = 0x160008;
	CHECK("blanked, it is still on", dcFramebuffer(dc, pixels, &width, &height), 1);
	CHECK("as wide", width, 640);
	CHECK("as high", height, 480);
	CHECK("its first pixel the border's", pixels[0], 0x123456);
	CHECK("and its last", pixels[640 * 480 - 1], 0x123456);
}

int main(void) {
	struct DC* dc = dcCreate();
	if (!dc) {
		return 1;
	}
	testScreen(dc, false);
	testScreen(dc, true);
	testBlank(dc);
	printf("screentest: %d checks, %d failed\n", checks, failures);
	dcDestroy(dc);
	return failures != 0;
}
