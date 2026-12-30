/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// coretest: the tile accelerator and the renderer, with scenes put together the way KallistiOS's pvr
// driver sends them (its headers, vertices and region array), each pixel checked against what Sega's
// manual says it should be.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "holly/holly.h"

static uint64_t now;
static unsigned irl;
#define HOLLY_NOW(H) now
#define HOLLY_IRL(H, level) (irl = (level))
#define HOLLY_SCHEDULE(H) ((void) 0)
#define HOLLY_SYSTEM_RESET(H) ((void) 0)
#define HOLLY_CH2_DMA(H) ((void) 0)
#define HOLLY_PVR_DMA(H) true
#define HOLLY_SORT_DMA(H) 0u
#define HOLLY_MAPLE_DMA(H) 0u
static struct HollyCore core;
#define HOLLY_RENDER(H) hollyRender(H, &core)
#define HOLLY_GD_DMA(H) ((void) 0)
#define HOLLY_G2_DMA(H, c) ((void) (c), 0u)
// The words of video RAM Holly said it wrote
static uint8_t told[0x800000 / 4];
#define HOLLY_VRAM_WRITTEN(H, at) (told[(at) / 4] = 1)
#include "holly/holly.inc"

static int checks, failures;

static void check(int line, const char* what, uint64_t got, uint64_t want) {
	++checks;
	if (got != want) {
		++failures;
		printf("line %d: %s: %llX, should be %llX\n", line, what, (unsigned long long) got, (unsigned long long) want);
	}
}
#define CHECK(what, got, want) check(__LINE__, what, got, want)

static struct Holly* H;

// Where things go: in the 32-bit path below 2 MB (bank 0, the 64-bit path's even words of its first
// 4 MB), the frame buffer, the region array, the object lists and the parameters; the textures in the
// 64-bit path from 4 MB.
enum {
	FB = 0x000000, REGION = 0x130000, OL_BASE = 0x140000, OL_LIMIT = 0x180000,
	PARAMS = 0x100000, BACKGROUND = 0x180000, ISP_BASE = 0x180100, ISP_LIMIT = 0x200000,
	TEXTURE = 0x400000, WIDTH = 640, HEIGHT = 480, ACROSS = WIDTH / 32, DOWN = HEIGHT / 32,
};

static uint32_t bits(float f) {
	uint32_t v;
	memcpy(&v, &f, 4);
	return v;
}

static void reg(uint32_t r, uint32_t v) {
	hollyPvrWrite(H, r, v);
}

// 32 or 64 bytes into the tile accelerator
static void ta(const uint32_t* w, unsigned n) {
	for (unsigned i = 0; i < n; i += 8) {
		hollyTaInput(H, 0x10000000, w + i);
	}
}

static void endList(void) {
	uint32_t w[8] = { 0 };
	ta(w, 8);
}

// The scene's start: the registers as KallistiOS's pvr_init() and pvr_scene_begin() leave them, every
// list 16 words a tile, a 640 by 480 frame buffer in 8888 (so that each pixel is exact), and the
// background as a polygon of the colour given.
static void begin(uint32_t background) {
	reg(PVR_TA_GLOB_TILE_CLIP, (DOWN - 1) << 16 | (ACROSS - 1));
	reg(PVR_TA_ALLOC_CTRL, 0x22222);
	reg(PVR_TA_OL_BASE, OL_BASE);
	reg(PVR_TA_OL_LIMIT, OL_LIMIT);
	reg(PVR_TA_ISP_BASE, ISP_BASE);
	reg(PVR_TA_ISP_LIMIT, ISP_LIMIT);
	reg(PVR_TA_NEXT_OPB_INIT, OL_BASE + 5 * 16 * 4 * ACROSS * DOWN);
	reg(PVR_TA_LIST_INIT, 0x80000000);
	reg(PVR_PARAM_BASE, PARAMS);
	reg(PVR_REGION_BASE, REGION);
	reg(PVR_FPU_PARAM_CFG, 1u << 21);
	reg(PVR_FB_W_SOF1, FB);
	reg(PVR_FB_W_CTRL, 6);
	reg(PVR_FB_W_LINESTRIDE, WIDTH * 4 / 8);
	reg(PVR_FB_X_CLIP, (WIDTH - 1) << 16);
	reg(PVR_FB_Y_CLIP, (HEIGHT - 1) << 16);
	reg(PVR_ISP_BACKGND_D, bits(0.0001f));
	reg(PVR_ISP_BACKGND_T, (uint32_t) ((BACKGROUND - PARAMS) / 4) << 3 | 1u << 24);
	// the background: ISP/TSP, TSP (SRC 1, DST 0, no fog), texture, then three vertices
	uint32_t words[3 + 3 * 4] = { 0, 1u << 29 | 2u << 22, 0 };
	float xy[3][2] = { { 0, 0 }, { WIDTH, 0 }, { 0, HEIGHT } };
	for (unsigned i = 0; i < 3; ++i) {
		words[3 + 4 * i] = bits(xy[i][0]);
		words[4 + 4 * i] = bits(xy[i][1]);
		words[5 + 4 * i] = bits(0.0001f);
		words[6 + 4 * i] = background;
	}
	for (unsigned i = 0; i < 15; ++i) {
		taWrite(H, BACKGROUND + 4 * i, words[i]);
	}
}

// Each tile's region: its lists at their first blocks (the opaque, its modifier volumes, the
// translucent, its modifier volumes, the punch-through; `lists` has a bit for each in use), flags the
// control word's bits 28-30 (the Z keep, pre-sort and no flush).
static void regionArray(unsigned lists, uint32_t flags) {
	uint32_t at = REGION;
	for (unsigned y = 0; y < DOWN; ++y) {
		for (unsigned x = 0; x < ACROSS; ++x) {
			uint32_t t = y * ACROSS + x;
			bool last = t == ACROSS * DOWN - 1;
			taWrite(H, at, (last ? 0x80000000 : 0) | flags | y << 8 | x << 2);
			for (unsigned l = 0; l < 5; ++l) {
				uint32_t pointer = OL_BASE + (l * 16 * ACROSS * DOWN + 16 * t) * 4;
				taWrite(H, at + 4 + 4 * l, lists & (1u << l) ? pointer : 0x80000000);
			}
			at += 24;
		}
	}
}

static void render(unsigned lists, uint32_t flags) {
	regionArray(lists, flags);
	reg(PVR_STARTRENDER, 1);
}

static uint32_t pixel(unsigned x, unsigned y) {
	return taRead(H, FB + (y * WIDTH + x) * 4);
}

// A polygon's header: the parameter control word's list and bits (bits 0-7), strip length 2 as
// KallistiOS sends it, the ISP/TSP word's depth compare and culling, the TSP word, the texture word.
static void polygon(unsigned list, uint32_t pcw, uint32_t isp, uint32_t tsp, uint32_t tcw) {
	uint32_t w[8] = { 0x80000000 | list << 24 | 0x00800000 | 1u << 18 | pcw, isp, tsp, tcw };
	ta(w, 8);
}

// Vertex type 0 (packed colour, not textured)
static void vertex(float x, float y, float z, uint32_t argb, bool end) {
	uint32_t w[8] = { 0xE0000000 | (end ? 0x10000000 : 0), bits(x), bits(y), bits(z), 0, 0, argb, 0 };
	ta(w, 8);
}

// Vertex type 3 (packed colour, textured, 32-bit UVs)
static void vertexUv(float x, float y, float z, float u, float v, uint32_t argb, uint32_t offset, bool end) {
	uint32_t w[8] = { 0xE0000000 | (end ? 0x10000000 : 0), bits(x), bits(y), bits(z), bits(u), bits(v), argb, offset };
	ta(w, 8);
}

// A quad as a strip of two triangles: (x0, y0) to (x1, y1), flat, one colour
static void quad(float x0, float y0, float x1, float y1, float z, uint32_t argb) {
	vertex(x0, y1, z, argb, false);
	vertex(x0, y0, z, argb, false);
	vertex(x1, y1, z, argb, false);
	vertex(x1, y0, z, argb, true);
}

// The opaque list's usual header: greater or equal, no culling, SRC 1 DST 0, no fog
static const uint32_t GEQUAL = 6u << 29, OPAQUE_TSP = 1u << 29 | 2u << 22;

static void testAddresses(void) {
	// Fig. 3-64's example: TA_ALLOC_CTRL H'00021212, 2 by 2 tiles, TA_OL_BASE H'200000
	reg(PVR_TA_ALLOC_CTRL, 0x00021212);
	reg(PVR_TA_GLOB_TILE_CLIP, 0x00010001);
	reg(PVR_TA_OL_BASE, 0x200000);
	static const uint32_t want[5] = { 0x200040, 0x200120, 0x2001C0, 0x2002A0, 0x200340 };
	static const char* name[5] = { "tile (1, 0): opaque", "opaque modifier volumes", "translucent", "translucent modifier volumes", "punch-through" };
	for (unsigned l = 0; l < 5; ++l) {
		taBeginList(H, l);
		CHECK(name[l], H->taNext[1], want[l]);
	}
	hollyTaInit(H, false);
}

static void testBackground(void) {
	begin(0xFF102030);
	render(0, 0);
	CHECK("the background", pixel(0, 0), 0xFF102030);
	CHECK("the background, the last pixel", pixel(WIDTH - 1, HEIGHT - 1), 0xFF102030);
	CHECK("the render's end: ISP, TSP and video", now + HOLLY_RENDER_CLOCKS == H->eventAt[HOLLY_EVENT_RENDER], 1);
}

static void testTriangle(void) {
	begin(0xFF000000);
	polygon(0, 0, GEQUAL, OPAQUE_TSP, 0);
	vertex(100, 100, 1, 0xFFFF0000, false);
	vertex(200, 100, 1, 0xFFFF0000, false);
	vertex(100, 200, 1, 0xFFFF0000, true);
	endList();
	render(1, 0);
	CHECK("inside", pixel(120, 120), 0xFFFF0000);
	CHECK("its top-left corner (the sample at 100.5)", pixel(100, 100), 0xFFFF0000);
	CHECK("left of it", pixel(99, 120), 0xFF000000);
	CHECK("above it", pixel(120, 99), 0xFF000000);
	CHECK("by the long edge, inside", pixel(149, 148), 0xFFFF0000);
	CHECK("on the long edge (a bottom-right edge): out", pixel(150, 149), 0xFF000000);
	CHECK("a tile it doesn't reach", pixel(300, 300), 0xFF000000);
}

static void testDepthAndCulling(void) {
	begin(0xFF000000);
	// the nearer (larger Z) wins whatever the order; culling mode 2 drops the counter-clockwise
	polygon(0, 0, GEQUAL, OPAQUE_TSP, 0);
	quad(0, 0, 64, 64, 2.0f, 0xFF00FF00);
	polygon(0, 0, GEQUAL, OPAQUE_TSP, 0);
	quad(32, 32, 96, 96, 1.0f, 0xFF0000FF);
	polygon(0, 0, GEQUAL | 2u << 27, OPAQUE_TSP, 0);
	vertex(200, 200, 3, 0xFFFFFFFF, false);
	vertex(200, 250, 3, 0xFFFFFFFF, false);
	vertex(250, 200, 3, 0xFFFFFFFF, true);
	polygon(0, 0, GEQUAL | 2u << 27, OPAQUE_TSP, 0);
	vertex(300, 200, 3, 0xFFFFFFFF, false);
	vertex(350, 200, 3, 0xFFFFFFFF, false);
	vertex(300, 250, 3, 0xFFFFFFFF, true);
	endList();
	render(1, 0);
	CHECK("the nearer, drawn first", pixel(40, 40), 0xFF00FF00);
	CHECK("the farther, where it's alone", pixel(80, 80), 0xFF0000FF);
	CHECK("counter-clockwise, culled", pixel(210, 210), 0xFF000000);
	CHECK("clockwise, kept", pixel(310, 210), 0xFFFFFFFF);
}

static void testGouraud(void) {
	begin(0xFF000000);
	polygon(0, 2, GEQUAL, OPAQUE_TSP, 0);
	vertex(0, 0, 1, 0xFFFF0000, false);
	vertex(64, 0, 1, 0xFF00FF00, false);
	vertex(0, 64, 1, 0xFF0000FF, true);
	// a strip of two triangles, flat: each its third vertex's colour
	polygon(0, 0, GEQUAL, OPAQUE_TSP, 0);
	vertex(100, 164, 1, 0xFF111111, false);
	vertex(100, 100, 1, 0xFF222222, false);
	vertex(164, 164, 1, 0xFF333333, false);
	vertex(164, 100, 1, 0xFF444444, true);
	endList();
	render(1, 0);
	// at (16.5, 16.5): A 31/64, B and C 16.5/64 each
	CHECK("Gouraud, between the three", pixel(16, 16), 0xFF7C4242);
	CHECK("flat: the first triangle, its third vertex's", pixel(105, 150), 0xFF333333);
	CHECK("flat: the second triangle, its third vertex's", pixel(158, 110), 0xFF444444);
}

// A 565 texel's colour as a twiddled texture extends it
static uint32_t rgb565(uint32_t t) {
	uint32_t r = (t >> 11) & 31, g = (t >> 5) & 63, b = t & 31;
	return 0xFF000000 | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}

static void put16(uint32_t a, uint32_t v) {
	H->vram[a] = (uint8_t) v;
	H->vram[a + 1] = (uint8_t) (v >> 8);
}

static void testTextures(void) {
	// an 8 by 8 twiddled 565 texture, texel (u, v) = u * 4 + v * 2048 + 1
	for (unsigned v = 0; v < 8; ++v) {
		for (unsigned u = 0; u < 8; ++u) {
			put16(TEXTURE + coreTwiddle(u, v, 8, 8) * 2, u * 4 + v * 2048 + 1);
		}
	}
	// the same scanned, at +256
	for (unsigned v = 0; v < 8; ++v) {
		for (unsigned u = 0; u < 8; ++u) {
			put16(TEXTURE + 256 + (v * 8 + u) * 2, u * 4 + v * 2048 + 1);
		}
	}
	begin(0xFF000000);
	// decal, point sampled, 8 by 8, clamped: each texel 8 by 8 pixels
	uint32_t tsp = OPAQUE_TSP | 1u << 16 | 1u << 15;
	polygon(0, 8, GEQUAL, tsp, 1u << 27 | TEXTURE >> 3);
	vertexUv(0, 64, 1, 0, 1, 0xFFFFFFFF, 0, false);
	vertexUv(0, 0, 1, 0, 0, 0xFFFFFFFF, 0, false);
	vertexUv(64, 64, 1, 1, 1, 0xFFFFFFFF, 0, false);
	vertexUv(64, 0, 1, 1, 0, 0xFFFFFFFF, 0, true);
	polygon(0, 8, GEQUAL, tsp, 1u << 27 | 1u << 26 | (TEXTURE + 256) >> 3);
	vertexUv(64, 64, 1, 0, 1, 0xFFFFFFFF, 0, false);
	vertexUv(64, 0, 1, 0, 0, 0xFFFFFFFF, 0, false);
	vertexUv(128, 64, 1, 1, 1, 0xFFFFFFFF, 0, false);
	vertexUv(128, 0, 1, 1, 0, 0xFFFFFFFF, 0, true);
	// modulate with a grey base colour
	polygon(0, 8, GEQUAL, tsp | 1u << 6, 1u << 27 | TEXTURE >> 3);
	vertexUv(128, 64, 1, 0, 1, 0xFF808080, 0, false);
	vertexUv(128, 0, 1, 0, 0, 0xFF808080, 0, false);
	vertexUv(192, 64, 1, 1, 1, 0xFF808080, 0, false);
	vertexUv(192, 0, 1, 1, 0, 0xFF808080, 0, true);
	endList();
	render(1, 0);
	CHECK("twiddled texel (0, 0)", pixel(4, 4), rgb565(1));
	CHECK("twiddled texel (3, 5)", pixel(3 * 8 + 4, 5 * 8 + 4), rgb565(3 * 4 + 5 * 2048 + 1));
	CHECK("twiddled texel (7, 2)", pixel(7 * 8 + 4, 2 * 8 + 4), rgb565(7 * 4 + 2 * 2048 + 1));
	uint32_t scanned = 6 * 4 + 1 * 2048 + 1, sr = (scanned >> 11) & 31, sg = (scanned >> 5) & 63, sb = scanned & 31;
	CHECK("scanned texel (6, 1): its low bits zero", pixel(64 + 6 * 8 + 4, 1 * 8 + 4), 0xFF000000 | sr << 19 | sg << 10 | sb << 3);
	uint32_t t = rgb565(2 * 4 + 6 * 2048 + 1), m = 0xFF000000;
	for (unsigned c = 0; c < 24; c += 8) {
		m |= coreMul((t >> c) & 255, 0x80) << c;
	}
	CHECK("modulate: the texel times the base", pixel(128 + 2 * 8 + 4, 6 * 8 + 4), m);
}

static void testPalettesAndVq(void) {
	// a 4-bit palette texture: palette 3 (bits 21-26 = 3), texel (u, v) = (u + v) & 15
	reg(PVR_PAL_RAM_CTRL, 3);
	for (unsigned i = 0; i < 16; ++i) {
		reg(PVR_PALETTE + 4 * (3 * 16 + i), 0xFF000000 | i * 0x111111);
	}
	memset(H->vram + TEXTURE + 0x1000, 0, 32);
	for (unsigned v = 0; v < 8; ++v) {
		for (unsigned u = 0; u < 8; ++u) {
			unsigned at = coreTwiddle(u, v, 8, 8), i = (u + v) & 15;
			H->vram[TEXTURE + 0x1000 + at / 2] |= (uint8_t) (at & 1 ? i << 4 : i);
		}
	}
	// a VQ texture, 16 by 16: code book entry e's four texels e*4+k, each 2 by 2 block (bu, bv) the
	// entry bu + bv * 8
	for (unsigned e = 0; e < 256; ++e) {
		for (unsigned k = 0; k < 4; ++k) {
			put16(TEXTURE + 0x2000 + e * 8 + k * 2, (e * 4 + k) * 37);
		}
	}
	for (unsigned bv = 0; bv < 8; ++bv) {
		for (unsigned bu = 0; bu < 8; ++bu) {
			H->vram[TEXTURE + 0x2000 + 0x800 + coreTwiddle(bu, bv, 8, 8)] = (uint8_t) (bu + bv * 8);
		}
	}
	begin(0xFF000000);
	uint32_t tsp = OPAQUE_TSP | 1u << 16 | 1u << 15;
	polygon(0, 8, GEQUAL, tsp, 5u << 27 | 3u << 21 | (TEXTURE + 0x1000) >> 3);
	vertexUv(0, 64, 1, 0, 1, 0xFFFFFFFF, 0, false);
	vertexUv(0, 0, 1, 0, 0, 0xFFFFFFFF, 0, false);
	vertexUv(64, 64, 1, 1, 1, 0xFFFFFFFF, 0, false);
	vertexUv(64, 0, 1, 1, 0, 0xFFFFFFFF, 0, true);
	polygon(0, 8, GEQUAL, tsp | 1u << 3 | 1u, 1u << 30 | 1u << 27 | (TEXTURE + 0x2000) >> 3);
	vertexUv(64, 64, 1, 0, 1, 0xFFFFFFFF, 0, false);
	vertexUv(64, 0, 1, 0, 0, 0xFFFFFFFF, 0, false);
	vertexUv(128, 64, 1, 1, 1, 0xFFFFFFFF, 0, false);
	vertexUv(128, 0, 1, 1, 0, 0xFFFFFFFF, 0, true);
	endList();
	render(1, 0);
	CHECK("4-bit palette, texel (5, 6)", pixel(5 * 8 + 4, 6 * 8 + 4), 0xFF000000 | 11 * 0x111111);
	// VQ texel (5, 6): block (2, 3), entry 26, texel (1, 0) of it: k = 2
	CHECK("VQ, texel (5, 6)", pixel(64 + 5 * 4 + 2, 6 * 4 + 2), rgb565(((26 * 4 + 2) * 37) & 0xFFFF));
}

static void testBlendAndSort(void) {
	begin(0xFF000000);
	// translucent, SRC alpha, DST 1 - SRC alpha, Use Alpha: sent near first, far second; sorted, the far
	// is drawn first
	uint32_t tsp = 4u << 29 | 5u << 26 | 2u << 22 | 1u << 20;
	polygon(2, 0, GEQUAL, tsp, 0);
	quad(0, 0, 64, 64, 2.0f, 0x80FF0000);
	polygon(2, 0, GEQUAL, tsp, 0);
	quad(0, 0, 64, 64, 1.0f, 0x800000FF);
	endList();
	render(4, 0);
	// blue over black: blue 128, alpha 191; red over that: red 128, blue 64
	CHECK("sorted: the far first, the near over it", pixel(10, 10), 0x9F800040);
	// the same pre-sorted, without depth writes: as they came, the far over the near
	begin(0xFF000000);
	polygon(2, 0, GEQUAL | 1u << 26, tsp, 0);
	quad(0, 0, 64, 64, 2.0f, 0x80FF0000);
	polygon(2, 0, GEQUAL | 1u << 26, tsp, 0);
	quad(0, 0, 64, 64, 1.0f, 0x800000FF);
	endList();
	render(4, 1u << 29);
	CHECK("pre-sorted: as they came", pixel(10, 10), 0x9F400080);
}

static void testPunchThrough(void) {
	// a 1555 texture, 8 by 8: alpha 1 where u is even
	for (unsigned v = 0; v < 8; ++v) {
		for (unsigned u = 0; u < 8; ++u) {
			put16(TEXTURE + 0x3000 + coreTwiddle(u, v, 8, 8) * 2, (u & 1 ? 0 : 0x8000) | 0x7C00);
		}
	}
	begin(0xFF0000FF);
	polygon(4, 8, GEQUAL, 4u << 29 | 5u << 26 | 2u << 22 | 1u << 16 | 1u << 15, 0u << 27 | (TEXTURE + 0x3000) >> 3);
	vertexUv(0, 64, 1, 0, 1, 0xFFFFFFFF, 0, false);
	vertexUv(0, 0, 1, 0, 0, 0xFFFFFFFF, 0, false);
	vertexUv(64, 64, 1, 1, 1, 0xFFFFFFFF, 0, false);
	vertexUv(64, 0, 1, 1, 0, 0xFFFFFFFF, 0, true);
	endList();
	render(16, 0);
	CHECK("punch-through: alpha 1, drawn", pixel(4, 4), 0xFFFF0000);
	CHECK("punch-through: alpha 0, not drawn", pixel(12, 4), 0xFF0000FF);
}

static void testShadow(void) {
	// intensity volume mode: area 1 at half (scale 0x80)
	begin(0xFF000000);
	reg(PVR_FPU_SHAD_SCALE, 0x100 | 0x80);
	polygon(0, 0x80, GEQUAL, OPAQUE_TSP, 0);
	quad(0, 0, 128, 64, 1.0f, 0xFFC0C0C0);
	endList();
	// an inclusion volume of one triangle in front of the quad's left half
	uint32_t header[8] = { 0x80000000 | 1u << 24, 1u << 29 };
	ta(header, 8);
	uint32_t tri[16] = { 0xF0000000, bits(0), bits(0), bits(5), bits(64), bits(0), bits(5), bits(0), bits(64), bits(5) };
	ta(tri, 16);
	endList();
	render(1 | 2, 0);
	CHECK("in the volume: area 1, the colour scaled", pixel(4, 4), 0xFF606060);
	CHECK("out of it", pixel(100, 30), 0xFFC0C0C0);
	reg(PVR_FPU_SHAD_SCALE, 0);
}

static void testFog(void) {
	begin(0xFF000000);
	for (unsigned i = 0; i < 128; ++i) {
		reg(PVR_FOG_TABLE + 4 * i, 0x8080);
	}
	reg(PVR_FOG_DENSITY, 0xFF07);
	reg(PVR_FOG_COL_RAM, 0x0000FF);
	polygon(0, 0, GEQUAL, 1u << 29 | 0u << 22, 0);
	quad(0, 0, 64, 64, 1.0f, 0xFFFF0000);
	endList();
	render(1, 0);
	CHECK("table fog at 0x80: half red, half the fog's blue", pixel(10, 10), 0xFF000000 | coreMul(255, 0x7F) << 16 | coreMul(255, 0x80));
}

static void testFormatsAndScaler(void) {
	begin(0xFF000000);
	polygon(0, 0, GEQUAL, OPAQUE_TSP, 0);
	quad(0, 0, 2, 1, 1.0f, 0xFFFF0000);
	quad(2, 0, 4, 1, 1.0f, 0xFF0000FF);
	endList();
	// 565, halved across: each two pixels averaged; clipped at x 1
	reg(PVR_FB_W_CTRL, 1);
	reg(PVR_FB_W_LINESTRIDE, WIDTH * 2 / 8);
	reg(PVR_SCALER_CTL, 0x10400);
	reg(PVR_FB_X_CLIP, 1u << 16);
	taWrite(H, FB + 4, 0x12345678);
	render(1, 0);
	CHECK("565: two reds averaged", taRead(H, FB) & 0xFFFF, 0xF800);
	CHECK("565: two blues averaged", taRead(H, FB) >> 16, 0x001F);
	CHECK("clipped at x 1: nothing at 2", taRead(H, FB + 4), 0x12345678);
	reg(PVR_FB_W_CTRL, 6);
	reg(PVR_SCALER_CTL, 0x400);
	reg(PVR_FB_X_CLIP, (WIDTH - 1) << 16);
}

// A renderer on the GPU and the tile accelerator's runs go by what a write says it wrote: every word of
// video RAM a render changes is among it, in every format, by either path, from the middle of a word too
static void testRenderTold(void) {
	uint32_t white[5 * 2];
	memset(white, 0xFF, sizeof(white));
	reg(PVR_SCALER_CTL, 0x400);
	reg(PVR_FB_W_LINESTRIDE, 40 / 8);
	reg(PVR_FB_X_CLIP, 4u << 16);
	reg(PVR_FB_Y_CLIP, 1u << 16);
	for (unsigned format = 0; format < 7; ++format) {
		for (unsigned path = 0; path < 2; ++path) {
			memset(H->vram, 0, sizeof(H->vram));
			memset(told, 0, sizeof(told));
			reg(PVR_FB_W_CTRL, format);
			reg(PVR_FB_W_SOF1, path << 24 | 0x1002);
			hollyWriteRender(H, &core, white, 5, 2);
			unsigned changed = 0, untold = 0;
			for (uint32_t i = 0; i < H->vramMask / 4; ++i) {
				uint32_t word;
				memcpy(&word, H->vram + 4 * (size_t) i, 4);
				changed += word != 0;
				untold += word != 0 && !told[i];
			}
			CHECK("words written", changed != 0, 1);
			CHECK("words written and not told", untold, 0);
		}
	}
}

static void testBlocksAndLimits(void) {
	// twenty strips in tile 0: more than a block of 16 words holds, so the list links into another
	begin(0xFF000000);
	for (unsigned i = 0; i < 20; ++i) {
		polygon(0, 0, GEQUAL, OPAQUE_TSP, 0);
		quad(i, 0, i + 1, 1, 1.0f, 0xFF000000 | (i + 1));
	}
	endList();
	CHECK("a new block from TA_NEXT_OPB_INIT", HOLLY_PVR(H, PVR_TA_NEXT_OPB), OL_BASE + 5 * 16 * 4 * ACROSS * DOWN + 64);
	render(1, 0);
	CHECK("the first strip", pixel(0, 0), 0xFF000001);
	CHECK("the last, in the second block", pixel(19, 0), 0xFF000014);
	// the parameters' limit: the error, and the polygon dropped
	begin(0xFF000000);
	reg(PVR_TA_ISP_LIMIT, ISP_BASE + 16);
	hollySbWrite(H, SB_ISTERR, 0xFFFFFFFF);
	polygon(0, 0, GEQUAL, OPAQUE_TSP, 0);
	quad(0, 0, 8, 8, 1.0f, 0xFFFFFFFF);
	endList();
	CHECK("TA_ISP_LIMIT: SB_ISTERR bit 2", HOLLY_SB(H, SB_ISTERR) & 4, 4);
	render(1, 0);
	CHECK("TA_ISP_LIMIT: not drawn", pixel(2, 2), 0xFF000000);
	hollySbWrite(H, SB_ISTERR, 0xFFFFFFFF);
}

static void testMultipass(void) {
	// two passes in each tile: the first not flushed, the second keeping its depth and adding to its
	// colour. The second's lists come after TA_LIST_CONT from another TA_OL_BASE.
	begin(0xFF000000);
	polygon(0, 0, GEQUAL, OPAQUE_TSP, 0);
	quad(0, 0, 32, 32, 1.0f, 0xFF400000);
	endList();
	uint32_t second = OL_BASE + 0x20000;
	reg(PVR_TA_OL_BASE, second);
	reg(PVR_TA_LIST_CONT, 0x80000000);
	polygon(0, 0, GEQUAL, 1u << 29 | 1u << 26 | 2u << 22, 0);
	quad(0, 0, 16, 32, 1.0f, 0xFF002000);
	endList();
	uint32_t at = REGION;
	for (unsigned t = 0; t < ACROSS * DOWN; ++t) {
		uint32_t tile = (t / ACROSS) << 8 | (t % ACROSS) << 2;
		for (unsigned pass = 0; pass < 2; ++pass) {
			bool last = pass && t == ACROSS * DOWN - 1;
			taWrite(H, at, (last ? 0x80000000 : 0) | (pass ? 0x40000000 : 0x10000000) | tile);
			taWrite(H, at + 4, (pass ? second : OL_BASE) + 16 * 4 * t);
			for (unsigned l = 1; l < 5; ++l) {
				taWrite(H, at + 4 + 4 * l, 0x80000000);
			}
			at += 24;
		}
	}
	reg(PVR_STARTRENDER, 1);
	CHECK("the second pass added", pixel(4, 4), 0xFF402000);
	CHECK("the first pass alone", pixel(20, 4), 0xFF400000);
	CHECK("the background, the first pass's", pixel(40, 4), 0xFF000000);
}

int main(void) {
	H = calloc(1, sizeof(*H));
	H->vramMask = HOLLY_VRAM_SIZE - 1;  // a Dreamcast's
	hollyReset(H);
	testAddresses();
	testBackground();
	testTriangle();
	testDepthAndCulling();
	testGouraud();
	testTextures();
	testPalettesAndVq();
	testBlendAndSort();
	testPunchThrough();
	testShadow();
	testFog();
	testFormatsAndScaler();
	testRenderTold();
	testBlocksAndLimits();
	testMultipass();
	printf("coretest: %d checks, %d failed\n", checks, failures);
	free(core.polys);
	free(core.screen);
	free(H);
	return failures != 0;
}
