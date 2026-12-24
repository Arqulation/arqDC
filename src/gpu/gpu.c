/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fill.frag.h"
#include "fill.vert.h"
#include "linear_pvr.vert.h"
#include "linear_volume.frag.h"
#include "v0_pvr.frag.h"
#include "v1_pvr.frag.h"
#include "v3_pvr.frag.h"
#include "v4_pvr.frag.h"
#include "v5_pvr.frag.h"
#include "v7_pvr.frag.h"
#include "v9_pvr.frag.h"
#include "v11_pvr.frag.h"
#include "v13_pvr.frag.h"
#include "v15_pvr.frag.h"
#include "v17_pvr.frag.h"
#include "v19_pvr.frag.h"
#include "v21_pvr.frag.h"
#include "v23_pvr.frag.h"
#include "linear_v0_pvr.frag.h"
#include "linear_v1_pvr.frag.h"
#include "linear_v3_pvr.frag.h"
#include "linear_v4_pvr.frag.h"
#include "linear_v5_pvr.frag.h"
#include "linear_v7_pvr.frag.h"
#include "linear_v9_pvr.frag.h"
#include "linear_v11_pvr.frag.h"
#include "linear_v13_pvr.frag.h"
#include "linear_v15_pvr.frag.h"
#include "linear_v17_pvr.frag.h"
#include "linear_v19_pvr.frag.h"
#include "linear_v21_pvr.frag.h"
#include "linear_v23_pvr.frag.h"
#include "f0_pvr.frag.h"
#include "linear_f0_pvr.frag.h"
#include "f1_pvr.frag.h"
#include "linear_f1_pvr.frag.h"
#include "f3_pvr.frag.h"
#include "linear_f3_pvr.frag.h"
#include "f4_pvr.frag.h"
#include "linear_f4_pvr.frag.h"
#include "f5_pvr.frag.h"
#include "linear_f5_pvr.frag.h"
#include "f7_pvr.frag.h"
#include "linear_f7_pvr.frag.h"
#include "f9_pvr.frag.h"
#include "linear_f9_pvr.frag.h"
#include "f11_pvr.frag.h"
#include "linear_f11_pvr.frag.h"
#include "f13_pvr.frag.h"
#include "linear_f13_pvr.frag.h"
#include "f15_pvr.frag.h"
#include "linear_f15_pvr.frag.h"
#include "f17_pvr.frag.h"
#include "linear_f17_pvr.frag.h"
#include "f19_pvr.frag.h"
#include "linear_f19_pvr.frag.h"
#include "f21_pvr.frag.h"
#include "linear_f21_pvr.frag.h"
#include "f23_pvr.frag.h"
#include "linear_f23_pvr.frag.h"
#include "pvr.vert.h"
#include "volume.frag.h"

// The PowerVR2's registers read here, by their offsets (holly.inc and core.inc name them)
enum {
	PVR_FB_W_SOF1 = 0x060, PVR_FPU_SHAD_SCALE = 0x074, PVR_HALF_OFFSET = 0x080, PVR_FOG_COL_RAM = 0x0B0, PVR_FOG_COL_VERT = 0x0B4,
	PVR_FOG_DENSITY = 0x0B8, PVR_FOG_CLAMP_MAX = 0x0BC, PVR_FOG_CLAMP_MIN = 0x0C0, PVR_SPG_CONTROL = 0x0D0, PVR_TEXT_CONTROL = 0x0E4,
	PVR_SCALER_CTL = 0x0F4, PVR_PT_ALPHA_REF = 0x11C, PVR_FOG_TABLE = 0x200,
};
#define PVR(dc, r) ((dc)->holly.pvr[(r) >> 2])

enum {
	// textures kept at most, and the renders one may go unused before it is let go when that fills
	TEXTURES_MOST = 1024, TEXTURES_IDLE = 120,
	// renders kept for the video output to show
	FRAMES = 4,
	// pvr.frag's flags
	F_PUNCH_THROUGH = 1, F_SHADOW = 2, F_VOLUMES = 4, F_BACKGROUND = 8,
	// the stencil's bits: area 1, the shown polygon has the shadow bit, and the rest (planeBits) a modifier
	// volume's inside so far
	S_AREA = 2, S_SHADOW = 0x80, PLANES = 6,
	// the modifier volumes drawn together at most
	GROUP_MOST = 96,
};
static const uint8_t planeBits[PLANES] = { 0x01, 0x04, 0x08, 0x10, 0x20, 0x40 };

// A corner, as pvr.vert takes it
struct Vertex {
	float x, y, z;
	float uv[4];           // volume 0's U and V, then volume 1's
	uint32_t colours[4];   // volume 0's base and offset colours, then volume 1's
	uint32_t words[6];     // ISP/TSP; TSP and TCW of volume 0; TSP and TCW of volume 1; flags
};

// pvr.glsl's push constants
struct Constants {
	float screen[4];
	uint32_t pass;
	float background;
	float tsp;  // how far the TSP samples from the ISP, across and down, in the GPU's pixels
	uint32_t floatDepth;  // the fragment program writes Z times 2^-64 into a float depth buffer
};

// pvr.frag's registers
struct Registers {
	uint32_t colours[4];
	uint32_t misc[4];
};

// A texture made from video RAM: what it was made from (its TCW, its TSP's sizes and the stride it
// was read with), where it was in video RAM, the render it was made in, and the renders it was last
// used and last checked in
struct Texture {
	uint64_t key;
	GfxTexture* texture;
	uint32_t first, end;
	uint32_t made, used, checked;
};

// A render of the frame buffer at FB_W_SOF1's address (by the 32-bit path), kept to show: its extent in
// the console's pixels, the scaler's (2 across for halved, and the vertical factor over 0x400) and the
// render it was drawn in
struct Frame {
	GfxTexture* texture;
	int textureWidth, textureHeight;
	uint32_t address;
	unsigned width, height, across, factor;
	uint32_t render;
	uint64_t used;
};

enum { DRAW_POLYGONS, DRAW_VOLUMES, DRAW_FILL };

// pvr.frag's variants, by variantOf()
enum { GPU_VARIANTS = 24 };

// A draw: what program, with what state, texture, scissor and stencil reference, which vertices
struct Batch {
	uint8_t kind, pass, reference, variant;
	uint32_t sampling;  // specialize()'s
	GfxTexture* texture;
	int scissor[4];
	struct GfxState state;
	uint32_t first, count;
};

// A polygon's draw state, kept for the ones after it with the same words (a strip's triangles)
struct Shade {
	bool valid;
	uint8_t list, shadow, volumes, pass, reference, variant;
	uint32_t isp, tsp, tcw, sampling;
	GfxTexture* texture;
	struct GfxState state;
};

struct Gpu {
	GfxDevice* device;
	int scale;
	// The last polygon's (polygon()), while the scene's draws are made
	struct Shade shade;
	// The render's whole area, the scissor of a polygon inside its tiles (draws())
	int whole[4];
	// the polygons' programs by variant() (the unused ones NULL), exact and with Fast shading, the modifier
	// volumes' and the fill's
	GfxProgram *polygons[GPU_VARIANTS], *fastPolygons[GPU_VARIANTS], *volumes, *fill;
	// the depth from the corners, in 32-bit float depth (pvr.glsl's ARQ_DC_LINEAR_DEPTH)
	bool linearDepth, floatDepth;
	GfxTexture *depth, *palette, *blank, *picture, *copy;
	int depthWidth, depthHeight, pictureWidth, pictureHeight, copyWidth, copyHeight;
	GfxReadback* readback;
	size_t readbackSize;
	uint32_t paletteWords[1024], fogWords[128];
	bool paletteSent, fogSent;
	// every fog table entry 0: table fog (TSP fog mode 0) blends in none of the fog colour, so its polygons
	// take the variants without fog
	bool fogZero;
	// the render's colour clamp is to the whole range: a polygon's Colour Clamp bit changes nothing
	bool clampNone;
	struct Texture textures[TEXTURES_MOST];
	uint32_t textureCount;
	// textures let go while the draws are made, which earlier draws of the render may still use: freed
	// once the render's pass is drawn (dropDone())
	GfxTexture** dropped;
	uint32_t droppedCount, droppedCapacity;
	struct Frame frames[FRAMES];
	uint64_t frameClock;
	struct Vertex* vertices;
	uint32_t vertexCount, vertexCapacity;
	struct Batch* batches;
	uint32_t batchCount, batchCapacity;
	uint32_t* order;
	float* depths;
	uint32_t orderCapacity;
	uint32_t* pixels;
	size_t pixelCapacity;
	uint32_t render;
	struct GfxState base;
	// gpuSetFastFiltering's and gpuSetFastShading's
	bool fastFiltering, fastShading;
};

// ---- Resources

static GfxTexture* makeTexture(struct Gpu* G, int width, int height, enum GfxFormat format, unsigned usage) {
	return gfxCreateTexture(G->device, &(struct GfxTextureInfo) { width, height, format, usage, 1 });
}

static uint32_t* pixels(struct Gpu* G, size_t count) {
	if (count > G->pixelCapacity) {
		uint32_t* p = realloc(G->pixels, count * sizeof(*p));
		if (!p) {
			return NULL;
		}
		G->pixels = p;
		G->pixelCapacity = count;
	}
	return G->pixels;
}

struct Gpu* gpuCreate(GfxDevice* device, int scale, char* error, size_t errorSize) {
	struct Gpu* G = calloc(1, sizeof(*G));
	if (!G || !device) {
		snprintf(error, errorSize, "%s", G ? "no device" : "out of memory");
		free(G);
		return NULL;
	}
	G->device = device;
	G->scale = scale < 1 ? 1 : scale > 8 ? 8 : scale;
	// Linear depth needs a float depth buffer and clip space's depth from 0 to 1, as Vulkan's is and GL's
	// with clip control: GL's own goes from -1 to 1 and is halved and moved up by a half, which loses
	// depths as small as these.
	G->linearDepth = gfxCaps(device)->depth32fStencil && gfxCaps(device)->depthZeroToOne;
	// (the float depth buffer all the same without it, with the fragment program writing the depth: the
	// logarithm's 24 bits can't tell a polygon from the background just behind it. The GPU then shades the
	// hidden pixels too.)
	G->floatDepth = gfxCaps(device)->depth32fStencil && !G->linearDepth;
	struct GfxCode vertex = G->linearDepth ? (struct GfxCode) GFX_CODE(linear_pvr_vert) : (struct GfxCode) GFX_CODE(pvr_vert);
	static const struct GfxCode fragments[2][GPU_VARIANTS] = {
		{ [0] = GFX_CODE(v0_pvr_frag), [1] = GFX_CODE(v1_pvr_frag), [3] = GFX_CODE(v3_pvr_frag), [4] = GFX_CODE(v4_pvr_frag), [5] = GFX_CODE(v5_pvr_frag), [7] = GFX_CODE(v7_pvr_frag), [9] = GFX_CODE(v9_pvr_frag), [11] = GFX_CODE(v11_pvr_frag), [13] = GFX_CODE(v13_pvr_frag), [15] = GFX_CODE(v15_pvr_frag), [17] = GFX_CODE(v17_pvr_frag), [19] = GFX_CODE(v19_pvr_frag), [21] = GFX_CODE(v21_pvr_frag), [23] = GFX_CODE(v23_pvr_frag) },
		{ [0] = GFX_CODE(linear_v0_pvr_frag), [1] = GFX_CODE(linear_v1_pvr_frag), [3] = GFX_CODE(linear_v3_pvr_frag), [4] = GFX_CODE(linear_v4_pvr_frag), [5] = GFX_CODE(linear_v5_pvr_frag), [7] = GFX_CODE(linear_v7_pvr_frag), [9] = GFX_CODE(linear_v9_pvr_frag), [11] = GFX_CODE(linear_v11_pvr_frag), [13] = GFX_CODE(linear_v13_pvr_frag), [15] = GFX_CODE(linear_v15_pvr_frag), [17] = GFX_CODE(linear_v17_pvr_frag), [19] = GFX_CODE(linear_v19_pvr_frag), [21] = GFX_CODE(linear_v21_pvr_frag), [23] = GFX_CODE(linear_v23_pvr_frag) },
	};
	static const struct GfxCode fastFragments[2][GPU_VARIANTS] = {
		{ [0] = GFX_CODE(f0_pvr_frag), [1] = GFX_CODE(f1_pvr_frag), [3] = GFX_CODE(f3_pvr_frag), [4] = GFX_CODE(f4_pvr_frag), [5] = GFX_CODE(f5_pvr_frag), [7] = GFX_CODE(f7_pvr_frag), [9] = GFX_CODE(f9_pvr_frag), [11] = GFX_CODE(f11_pvr_frag), [13] = GFX_CODE(f13_pvr_frag), [15] = GFX_CODE(f15_pvr_frag), [17] = GFX_CODE(f17_pvr_frag), [19] = GFX_CODE(f19_pvr_frag), [21] = GFX_CODE(f21_pvr_frag), [23] = GFX_CODE(f23_pvr_frag) },
		{ [0] = GFX_CODE(linear_f0_pvr_frag), [1] = GFX_CODE(linear_f1_pvr_frag), [3] = GFX_CODE(linear_f3_pvr_frag), [4] = GFX_CODE(linear_f4_pvr_frag), [5] = GFX_CODE(linear_f5_pvr_frag), [7] = GFX_CODE(linear_f7_pvr_frag), [9] = GFX_CODE(linear_f9_pvr_frag), [11] = GFX_CODE(linear_f11_pvr_frag), [13] = GFX_CODE(linear_f13_pvr_frag), [15] = GFX_CODE(linear_f15_pvr_frag), [17] = GFX_CODE(linear_f17_pvr_frag), [19] = GFX_CODE(linear_f19_pvr_frag), [21] = GFX_CODE(linear_f21_pvr_frag), [23] = GFX_CODE(linear_f23_pvr_frag) },
	};
	bool programs = true;
	for (unsigned v = 0; v < GPU_VARIANTS; ++v) {
		if (!fragments[0][v].size) {
			continue;  // a kind variantOf() never gives (filtered or with a texture's kind, but untextured)
		}
		G->polygons[v] = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = vertex, .fragment = fragments[G->linearDepth][v],
		                                                                  .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_UNIFORM },
		                                                                  .constantBytes = sizeof(struct Constants), .specs = 3, .name = "arqDC polygons" });
		G->fastPolygons[v] = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = vertex, .fragment = fastFragments[G->linearDepth][v],
		                                                                      .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_UNIFORM },
		                                                                      .constantBytes = sizeof(struct Constants), .specs = 3, .name = "arqDC polygons (fast)" });
		programs &= G->polygons[v] != NULL && G->fastPolygons[v] != NULL;
	}
	G->volumes = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = vertex, .fragment = G->linearDepth ? (struct GfxCode) GFX_CODE(linear_volume_frag) : (struct GfxCode) GFX_CODE(volume_frag),
	                                                              .constantBytes = sizeof(struct Constants), .name = "arqDC modifier volumes" });
	G->fill = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = GFX_CODE(fill_vert), .fragment = GFX_CODE(fill_frag),
	                                                           .name = "arqDC stencil" });
	G->palette = makeTexture(G, 1024, 3, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
	G->blank = makeTexture(G, 1, 1, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
	if (!programs || !G->volumes || !G->fill || !G->palette || !G->blank) {
		snprintf(error, errorSize, "%s", gfxError(device));
		gpuDestroy(G);
		return NULL;
	}
	// the state every polygon's draw starts from: pvr.vert's corners
	static const struct GfxVertexAttribute attributes[GFX_ATTRIBUTES_MAX] = {
		{ GFX_FLOAT3, 0, offsetof(struct Vertex, x) },
		{ GFX_FLOAT4, 1, offsetof(struct Vertex, uv) },
		{ GFX_UBYTE4, 2, offsetof(struct Vertex, colours[0]) },
		{ GFX_UBYTE4, 3, offsetof(struct Vertex, colours[1]) },
		{ GFX_UBYTE4, 4, offsetof(struct Vertex, colours[2]) },
		{ GFX_UBYTE4, 5, offsetof(struct Vertex, colours[3]) },
		{ GFX_UINT4, 6, offsetof(struct Vertex, words[0]) },
		{ GFX_UINT2, 7, offsetof(struct Vertex, words[4]) },
	};
	G->base.topology = GFX_TRIANGLES;
	G->base.depthTest = true;
	G->base.stride = sizeof(struct Vertex);
	memcpy(G->base.attributes, attributes, sizeof(attributes));
	return G;
}

static void dropDone(struct Gpu* G);

void gpuDestroy(struct Gpu* G) {
	if (!G) {
		return;
	}
	GfxDevice* D = G->device;
	dropDone(G);
	free(G->dropped);
	for (uint32_t i = 0; i < G->textureCount; ++i) {
		gfxDestroyTexture(D, G->textures[i].texture);
	}
	for (unsigned i = 0; i < FRAMES; ++i) {
		if (G->frames[i].texture) {
			gfxDestroyTexture(D, G->frames[i].texture);
		}
	}
	GfxTexture* textures[] = { G->depth, G->palette, G->blank, G->picture, G->copy };
	for (unsigned i = 0; i < sizeof(textures) / sizeof(textures[0]); ++i) {
		if (textures[i]) {
			gfxDestroyTexture(D, textures[i]);
		}
	}
	GfxProgram* programs[2 + 2 * GPU_VARIANTS] = { G->volumes, G->fill };
	memcpy(&programs[2], G->polygons, sizeof(G->polygons));
	memcpy(&programs[2 + GPU_VARIANTS], G->fastPolygons, sizeof(G->fastPolygons));
	for (unsigned i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i) {
		if (programs[i]) {
			gfxDestroyProgram(D, programs[i]);
		}
	}
	if (G->readback) {
		gfxDestroyReadback(D, G->readback);
	}
	free(G->vertices);
	free(G->batches);
	free(G->order);
	free(G->depths);
	free(G->pixels);
	free(G);
}

// ---- Textures

// Each level as video RAM stores it, side by side: level 0 at the left, the smaller ones down its right
// (level n at x = w, y = w - (w >> (n - 1))), as pvr.frag finds them
static bool makeFrom(struct Gpu* G, struct DC* dc, struct Texture* T, uint32_t tcw, uint32_t tsp) {
	unsigned w = 8u << ((tsp >> 3) & 7), h = 8u << (tsp & 7), format = (tcw >> 27) & 7;
	bool mip = (tcw & 0x80000000) && (format >= 5 || !(tcw & 0x04000000));
	unsigned width = mip ? 2 * w : w, height = mip && w > h ? w : h;
	uint32_t* p = pixels(G, (size_t) width * height);
	if (!p) {
		return false;
	}
	if (!T->texture) {
		T->texture = makeTexture(G, (int) width, (int) height, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
		if (!T->texture) {
			return false;
		}
	}
	if (mip) {
		memset(p, 0, (size_t) width * height * sizeof(*p));
	}
	dcTextureLevel(dc, tcw, tsp, 0, p, width);
	for (unsigned level = 1; mip && (w >> level) >= 1; ++level) {
		dcTextureLevel(dc, tcw, tsp, level, p + (size_t) (w - (w >> (level - 1))) * width + w, width);
	}
	gfxUploadTexture(G->device, T->texture, 0, 0, (int) width, (int) height, p, 0);
	dcTextureSpan(dc, tcw, tsp, &T->first, &T->end);
	T->made = G->render;
	return true;
}

static void dropLater(struct Gpu* G, GfxTexture* texture) {
	if (G->droppedCount == G->droppedCapacity) {
		uint32_t capacity = G->droppedCapacity ? 2 * G->droppedCapacity : TEXTURES_MOST;
		GfxTexture** dropped = realloc(G->dropped, capacity * sizeof(*dropped));
		if (!dropped) {
			gfxDestroyTexture(G->device, texture);  // (out of memory: as before, at once)
			return;
		}
		G->dropped = dropped;
		G->droppedCapacity = capacity;
	}
	G->dropped[G->droppedCount++] = texture;
}

static void dropDone(struct Gpu* G) {
	for (uint32_t i = 0; i < G->droppedCount; ++i) {
		gfxDestroyTexture(G->device, G->dropped[i]);
	}
	G->droppedCount = 0;
}

// The textures not used lately let go, and all of them if that isn't enough (after the pass: the
// render's draws so far may use some)
static void forget(struct Gpu* G) {
	uint32_t kept = 0;
	for (uint32_t i = 0; i < G->textureCount; ++i) {
		struct Texture* T = &G->textures[i];
		if (G->render - T->used < TEXTURES_IDLE) {
			G->textures[kept++] = *T;
		} else {
			dropLater(G, T->texture);
		}
	}
	G->textureCount = kept;
	if (kept > TEXTURES_MOST / 2) {
		for (uint32_t i = 0; i < kept; ++i) {
			dropLater(G, G->textures[i].texture);
		}
		G->textureCount = 0;
	}
}

// The texture for a polygon's TCW and TSP: kept, made again if its video RAM was written since, or made
static GfxTexture* textureFor(struct Gpu* G, struct DC* dc, uint32_t tcw, uint32_t tsp) {
	bool stride = (tcw & 0x04000000) && (tcw & 0x02000000) && !(tcw & 0x40000000);
	uint64_t key = tcw | (uint64_t) (tsp & 0x3F) << 32 | (uint64_t) (stride ? PVR(dc, PVR_TEXT_CONTROL) & 31 : 0) << 38;
	for (uint32_t i = 0; i < G->textureCount; ++i) {
		struct Texture* T = &G->textures[i];
		if (T->key != key) {
			continue;
		}
		if (T->checked != G->render) {
			T->checked = G->render;
			if (dcVramWrittenSince(dc, T->first, T->end, T->made) && !makeFrom(G, dc, T, tcw, tsp)) {
				return G->blank;
			}
		}
		T->used = G->render;
		// (found, it goes to the front: the next look finds it sooner)
		if (i > 0) {
			struct Texture t = *T;
			G->textures[i] = G->textures[0];
			G->textures[0] = t;
		}
		return G->textures[0].texture;
	}
	if (G->textureCount == TEXTURES_MOST) {
		forget(G);
	}
	struct Texture* T = &G->textures[G->textureCount];
	memset(T, 0, sizeof(*T));
	T->key = key;
	if (!makeFrom(G, dc, T, tcw, tsp)) {
		if (T->texture) {
			gfxDestroyTexture(G->device, T->texture);
		}
		return G->blank;
	}
	T->used = T->checked = G->render;
	++G->textureCount;
	return T->texture;
}

// ---- Draws

static struct Vertex* moreVertices(struct Gpu* G, uint32_t n) {
	if (G->vertexCount + n > G->vertexCapacity) {
		uint32_t capacity = G->vertexCapacity ? 2 * G->vertexCapacity : 16384;
		while (capacity < G->vertexCount + n) {
			capacity *= 2;
		}
		struct Vertex* v = realloc(G->vertices, capacity * sizeof(*v));
		if (!v) {
			return NULL;
		}
		G->vertices = v;
		G->vertexCapacity = capacity;
	}
	struct Vertex* v = G->vertices + G->vertexCount;
	G->vertexCount += n;
	return v;
}

// A draw of n vertices from first, joined to the last one where it can be
static void batch(struct Gpu* G, uint8_t kind, uint8_t pass, uint8_t reference, uint8_t variant, uint32_t sampling, GfxTexture* texture,
                  const int scissor[4], const struct GfxState* state, uint32_t first, uint32_t n) {
	if (G->batchCount) {
		struct Batch* B = &G->batches[G->batchCount - 1];
		if (B->kind == kind && kind != DRAW_FILL && B->pass == pass && B->reference == reference && B->variant == variant && B->sampling == sampling && B->texture == texture &&
		    B->first + B->count == first && !memcmp(B->scissor, scissor, sizeof(B->scissor)) && !memcmp(&B->state, state, sizeof(*state))) {
			B->count += n;
			return;
		}
	}
	if (G->batchCount == G->batchCapacity) {
		uint32_t capacity = G->batchCapacity ? 2 * G->batchCapacity : 1024;
		struct Batch* b = realloc(G->batches, capacity * sizeof(*b));
		if (!b) {
			return;
		}
		G->batches = b;
		G->batchCapacity = capacity;
	}
	struct Batch* B = &G->batches[G->batchCount++];
	memset(B, 0, sizeof(*B));
	B->kind = kind;
	B->pass = pass;
	B->reference = reference;
	B->variant = variant;
	B->sampling = sampling;
	B->texture = texture;
	memcpy(B->scissor, scissor, sizeof(B->scissor));
	B->state = *state;
	B->first = first;
	B->count = n;
}

// Whether a polygon's tiles' scissor would leave all of the pixels it covers: then the render's whole
// area does as well, and the polygons on either side with the same state make one draw with it. Its
// corners move right and down by half a pixel at most (pvr.glsl's screen.zw), so a corner on its tiles'
// left or top edge, or half a pixel inside their right or bottom edge, covers no pixel centre past
// them; and a side of the tiles on the render's own edge leaves nothing out.
static bool insideTiles(const struct HollyScenePoly* P, const struct HollyScene* S) {
	float left = P->tiles[0] ? (float) (P->tiles[0] * 32) : -INFINITY, top = P->tiles[1] ? (float) (P->tiles[1] * 32) : -INFINITY;
	float right = (float) ((P->tiles[2] + 1) * 32), bottom = (float) ((P->tiles[3] + 1) * 32);
	right = right >= (float) S->width ? INFINITY : right - 0.5f;
	bottom = bottom >= (float) S->height ? INFINITY : bottom - 0.5f;
	for (unsigned c = 0; c < P->corners; ++c) {
		if (!(P->x[c] >= left && P->x[c] <= right && P->y[c] >= top && P->y[c] <= bottom)) {
			return false;
		}
	}
	return true;
}

// A polygon's tiles as a scissor, in the target's pixels

static void tilesOf(const uint8_t* tiles, int scale, int scissor[4]) {
	scissor[0] = tiles[0] * 32 * scale;
	scissor[1] = tiles[1] * 32 * scale;
	scissor[2] = (tiles[2] - tiles[0] + 1) * 32 * scale;
	scissor[3] = (tiles[3] - tiles[1] + 1) * 32 * scale;
}

// A polygon's corners: three, or a quad's six (ABC and ACD)
static uint32_t corners(struct Gpu* G, const struct HollyScenePoly* P, uint32_t flags) {
	static const unsigned order[6] = { 0, 1, 2, 0, 2, 3 };
	uint32_t n = P->corners == 4 ? 6 : 3, first = G->vertexCount;
	struct Vertex* v = moreVertices(G, n);
	if (!v) {
		return UINT32_MAX;
	}
	for (uint32_t i = 0; i < n; ++i) {
		unsigned c = order[i];
		v[i] = (struct Vertex) {
			P->x[c], P->y[c], P->z[c],
			{ P->u[0][c], P->v[0][c], P->u[1][c], P->v[1][c] },
			{ P->base[0][c], P->offset[0][c], P->base[1][c], P->offset[1][c] },
			{ P->isp, P->tsp[0], P->tcw[0], P->tsp[1], P->tcw[1], flags },
		};
	}
	return first;
}

static const uint8_t sourceFactor[8] = { GFX_ZERO, GFX_ONE, GFX_DST_COLOR, GFX_ONE_MINUS_DST_COLOR, GFX_SRC_ALPHA, GFX_ONE_MINUS_SRC_ALPHA, GFX_DST_ALPHA, GFX_ONE_MINUS_DST_ALPHA };
static const uint8_t destinationFactor[8] = { GFX_ZERO, GFX_ONE, GFX_SRC_COLOR, GFX_ONE_MINUS_SRC_COLOR, GFX_SRC_ALPHA, GFX_ONE_MINUS_SRC_ALPHA, GFX_DST_ALPHA, GFX_ONE_MINUS_DST_ALPHA };

// A polygon of the background, opaque, punch-through or translucent list, as drawn the first time (pass
// 0) or again in area 1 (pass 1). stencil: the render has opaque modifier volumes.
// Which of pvr.frag's variants shades a polygon with these ISP/TSP and TSP words: bit 0 when it's
// textured, bit 1 when its texture is filtered (any mode but point sampling), bit 2 when its fog mode
// changes its colour (the table, or the vertex's with an offset colour to take it from), bits 3-4 the
// texture's kind (1 palette, 2 bump map, 0 the others)
static uint8_t variantOf(uint32_t isp, uint32_t tsp, uint32_t tcw) {
	bool textured = isp & (1u << 25), offset = textured && (isp & (1u << 24));
	unsigned fog = (tsp >> 22) & 3, format = (tcw >> 27) & 7;
	bool fogged = fog == 0 || fog == 3 || (fog == 1 && offset);
	unsigned kind = !textured ? 0 : format == 5 || format == 6 ? 1 : format == 4 ? 2 : 0;
	return (uint8_t) ((textured ? 1 : 0) | (textured && ((tsp >> 13) & 3) ? 2 : 0) | (fogged ? 4 : 0) | kind << 3);
}

// The draw's specialization (pvr.frag's SPEC_TSP, SPEC_TCW and SPEC_MORE) for a polygon's words, flags
// and pass, kept for its program once that is built for it: until then the draw takes the general
// program, which shades the same, while the driver builds the special one beside the emulation.
// sampling: 0, or 1 and the TSP's clamp and flip bits for the GPU's sampler to go by.
static void specialize(struct Gpu* G, struct GfxState* state, uint8_t variant, uint32_t isp, uint32_t tsp, uint32_t tcw, uint32_t flags,
                       unsigned pass, uint32_t* sampling) {
	bool textured = isp & (1u << 25);
	// (an untextured polygon's: Use Alpha, colour clamp and fog)
	uint32_t words = tsp & (textured ? 0x00FFE0C0u : 0x00F00000u);
	// Words that shade the same get the same program: a change of program costs the driver more than any
	// other between two draws. So the bits that pvr.frag wouldn't look at, or that change nothing, are left
	// out: the fog mode of a variant without fog, a colour clamp to the whole range,
	words &= variant & 4 ? ~0u : ~0x00C00000u;
	words &= G->clampNone ? ~0x00200000u : ~0u;
	// a flip where the texture is clamped, and the filter but for tri-linear between mipmaps (the variant
	// has the rest of it),
	words &= tsp & (1u << 16) ? ~(1u << 18) : ~0u;
	words &= tsp & (1u << 15) ? ~(1u << 17) : ~0u;
	unsigned format = (tcw >> 27) & 7;
	bool mip = textured && (tcw & 0x80000000u) && (format >= 5 || !(tcw & 0x04000000u));
	words &= mip && (tsp & (1u << 14)) ? ~0u : ~0x00006000u;
	*sampling = 0;
	if (G->fastShading && textured && !mip && !(variant >> 3)) {
		// the wrapping, where the GPU's sampler does it (gpuRender()),
		*sampling = 1u | (words & 0x00078000u);
		words &= ~0x00078000u;
	}
	// all of the texture control word but whether there are mipmaps, and the flags that count only in area
	// 1 (F_SHADOW and F_VOLUMES) or only for a depth the fragment program writes (F_BACKGROUND)
	flags &= (pass == 1 ? F_SHADOW | F_VOLUMES : 0u) | F_PUNCH_THROUGH | (G->linearDepth ? 0u : F_BACKGROUND);
	state->specs[0] = words;
	state->specs[1] = mip ? 0x80000000u : 0;
	state->specs[2] = 1u | (textured && (isp & (1u << 24)) ? 2u : 0) | flags << 4 | (pass == 1 ? 0x100u : 0) | (textured && G->fastFiltering ? 0x200u : 0);
	struct GfxLayout layout = { { GFX_FORMAT_RGBA8 }, G->linearDepth || G->floatDepth ? GFX_FORMAT_DEPTH32F_STENCIL : GFX_FORMAT_DEPTH_STENCIL, 1 };
	GfxProgram* program = G->fastShading ? G->fastPolygons[variant] : G->polygons[variant];
	if (!gfxPrepared(G->device, program, state, &layout)) {
		gfxPrepare(G->device, program, state, &layout);
		state->specs[0] = state->specs[1] = state->specs[2] = 0;
		*sampling = 0;
	}
}

// The draw state of a polygon's words into G->shade
static void shadeFor(struct Gpu* G, struct DC* dc, const struct HollyScenePoly* P, unsigned pass, bool stencil, bool preSort, uint32_t flags) {
	unsigned list = P->list, vol = pass && P->volumes;
	uint32_t isp = P->isp, tsp = P->tsp[vol];
	struct GfxState state = G->base;
	bool translucent = list == HOLLY_SCENE_TRANSLUCENT;
	state.depthCompare = list == HOLLY_SCENE_BACKGROUND ? GFX_ALWAYS : list == HOLLY_SCENE_PUNCH_THROUGH ? GFX_GREATER_EQUAL
	                     : translucent && !preSort ? GFX_GREATER_EQUAL : (uint8_t) (isp >> 29);
	state.depthWrite = list == HOLLY_SCENE_BACKGROUND || (!(isp & (1u << 26)) && !(translucent && !preSort));
	uint8_t reference = 0;
	if (translucent) {
		state.blend = true;
		state.colorSrc = state.alphaSrc = sourceFactor[tsp >> 29];
		state.colorDst = state.alphaDst = destinationFactor[(tsp >> 26) & 7];
		state.colorOp = state.alphaOp = GFX_ADD;
	} else if (pass) {
		// area 1: where this polygon is the one shown, with its shadow bit, inside the volumes
		state.depthCompare = GFX_EQUAL;
		state.depthWrite = false;
		state.stencil = true;
		state.stencilCompare = GFX_EQUAL;
		state.stencilRead = S_AREA | S_SHADOW;
		reference = S_AREA | S_SHADOW;
	} else if (stencil) {
		// the shown polygon's shadow bit kept in the stencil
		state.stencil = true;
		state.stencilCompare = GFX_ALWAYS;
		state.stencilPass = GFX_REPLACE;
		state.stencilWrite = S_SHADOW;
		reference = P->shadow ? S_SHADOW : 0;
	}
	GfxTexture* texture = isp & (1u << 25) ? textureFor(G, dc, P->tcw[vol], tsp) : G->blank;
	uint8_t variant = variantOf(isp, tsp, P->tcw[vol]);
	if (G->fogZero && ((tsp >> 22) & 3) == 0) {
		variant &= (uint8_t) ~4u;
	}
	uint32_t sampling;
	specialize(G, &state, variant, isp, tsp, P->tcw[vol], flags, pass, &sampling);
	G->shade = (struct Shade) { true, P->list, P->shadow, P->volumes, (uint8_t) pass, reference, variant, isp, tsp, P->tcw[vol], sampling, texture, state };
}

static void polygon(struct Gpu* G, struct DC* dc, const struct HollyScene* S, const struct HollyScenePoly* P, unsigned pass, bool stencil, bool preSort,
                    int scale) {
	unsigned list = P->list, vol = pass && P->volumes;
	uint32_t flags = (list == HOLLY_SCENE_PUNCH_THROUGH ? F_PUNCH_THROUGH : 0) | (P->shadow ? F_SHADOW : 0) | (P->volumes ? F_VOLUMES : 0) |
	                 (list == HOLLY_SCENE_BACKGROUND ? F_BACKGROUND : 0);
	const struct Shade* H = &G->shade;
	bool same = H->valid && H->isp == P->isp && H->tsp == P->tsp[vol] && H->tcw == P->tcw[vol] && H->list == list && H->shadow == P->shadow &&
	            H->volumes == P->volumes && H->pass == pass;
	if (!same) {
		shadeFor(G, dc, P, pass, stencil, preSort, flags);
	}
	int scissor[4];
	if (insideTiles(P, S)) {
		memcpy(scissor, G->whole, sizeof(scissor));
	} else {
		tilesOf(P->tiles, scale, scissor);
	}
	uint32_t first = corners(G, P, flags);
	if (first != UINT32_MAX) {
		// (the last draw is the last polygon's, so with the same words only the scissor can part them)
		struct Batch* B = same && G->batchCount ? &G->batches[G->batchCount - 1] : NULL;
		if (B && B->first + B->count == first && !memcmp(B->scissor, scissor, sizeof(scissor))) {
			B->count += G->vertexCount - first;
			return;
		}
		batch(G, DRAW_POLYGONS, (uint8_t) pass, H->reference, H->variant, H->sampling, H->texture, scissor, &H->state, first, G->vertexCount - first);
	} else {
		G->shade.valid = false;
	}
}

// An opaque modifier volume: its triangles in the scene, its tiles and its corners' box
struct Volume {
	uint32_t first, end;
	uint8_t tiles[4], plane;
	float left, top, right, bottom;
};

// Volumes of one instruction (1 inclusion, 2 exclusion) one after another, drawn together
struct VolumeGroup {
	struct Volume volumes[GROUP_MOST];
	unsigned count, planes, instruction;
	uint8_t tiles[4];
};

// A group's draws: each plane's volumes count the insides against the depth in a stencil bit of their
// own, then area 1 is set (or cleared, for exclusion) where any of the bits is, and the bits cleared
static void volumeGroup(struct Gpu* G, const struct HollyScene* S, struct VolumeGroup* V, const int* scissor, int scale) {
	struct GfxState inside = G->base, fill = { 0 };
	inside.depthCompare = GFX_GREATER_EQUAL;
	inside.noWrite = GFX_NO_RED | GFX_NO_GREEN | GFX_NO_BLUE | GFX_NO_ALPHA;
	inside.stencil = true;
	inside.stencilCompare = GFX_ALWAYS;
	inside.stencilPass = GFX_INVERT;
	uint8_t bits = 0;
	for (unsigned plane = 0; plane < V->planes; ++plane) {
		inside.stencilWrite = planeBits[plane];
		bits |= planeBits[plane];
		uint32_t start = G->vertexCount;
		for (unsigned i = 0; i < V->count; ++i) {
			for (uint32_t p = V->volumes[i].first; V->volumes[i].plane == plane && p < V->volumes[i].end; ++p) {
				if (corners(G, &S->polys[p], 0) == UINT32_MAX) {
					return;
				}
			}
		}
		batch(G, DRAW_VOLUMES, 0, 0, 0, 0, NULL, scissor ? scissor : G->whole, &inside, start, G->vertexCount - start);
	}
	if (V->planes) {
		int area[4];
		tilesOf(V->tiles, scale, area);
		fill.noWrite = inside.noWrite;
		fill.stencil = true;
		// (the reference has none of the bits read: not equal is any of them set)
		fill.stencilCompare = GFX_NOT_EQUAL;
		fill.stencilRead = bits;
		fill.stencilWrite = S_AREA | bits;
		fill.stencilPass = GFX_REPLACE;
		batch(G, DRAW_FILL, 0, V->instruction == 1 ? S_AREA : 0, 0, 0, NULL, area, &fill, 0, 3);
	}
	V->count = V->planes = 0;
	V->tiles[0] = V->tiles[1] = 255;
	V->tiles[2] = V->tiles[3] = 0;
}

static void joinTiles(uint8_t* to, const uint8_t* tiles) {
	for (unsigned k = 0; k < 2; ++k) {
		to[k] = tiles[k] < to[k] ? tiles[k] : to[k];
		to[k + 2] = tiles[k + 2] > to[k + 2] ? tiles[k + 2] : to[k + 2];
	}
}

// The first of the group's planes with no volume that V may share a pixel with, or a new one; PLANES
// without either
static unsigned planeFor(const struct VolumeGroup* group, const struct Volume* V) {
	uint8_t taken = 0;
	for (unsigned i = 0; i < group->count; ++i) {
		const struct Volume* W = &group->volumes[i];
		// (a pixel to spare on each side, for the corners' shift)
		if (V->left < W->right + 2 && W->left < V->right + 2 && V->top < W->bottom + 2 && W->top < V->bottom + 2) {
			taken |= (uint8_t) (1u << W->plane);
		}
	}
	unsigned plane = 0;
	while (plane < PLANES && (taken >> plane & 1)) {
		++plane;
	}
	return plane;
}

// The opaque modifier volumes, each ended by a triangle with an instruction (ISP/TSP bits 29-31: 1
// inclusion, 2 exclusion): the pixels inside one an odd number of times get area 1, or lose it. One after
// another with the same instruction it's the same whichever is first, so they are drawn in groups.
static void volumes(struct Gpu* G, const struct HollyScene* S, int scale) {
	struct VolumeGroup group = { .tiles = { 255, 255, 0, 0 } };
	uint32_t end = S->first[HOLLY_SCENE_TRANSLUCENT];
	struct Volume V = { .first = S->first[HOLLY_SCENE_OPAQUE_MODIFIER], .tiles = { 255, 255, 0, 0 }, .left = INFINITY, .top = INFINITY, .right = -INFINITY, .bottom = -INFINITY };
	bool number = true;  // every corner of it is one
	for (uint32_t i = V.first; i < end; ++i) {
		const struct HollyScenePoly* P = &S->polys[i];
		joinTiles(V.tiles, P->tiles);
		for (unsigned c = 0; c < P->corners; ++c) {
			V.left = P->x[c] >= V.left ? V.left : P->x[c];
			V.top = P->y[c] >= V.top ? V.top : P->y[c];
			V.right = P->x[c] <= V.right ? V.right : P->x[c];
			V.bottom = P->y[c] <= V.bottom ? V.bottom : P->y[c];
			number &= P->x[c] == P->x[c] && P->y[c] == P->y[c];
		}
		unsigned instruction = P->isp >> 29;
		if (instruction != 1 && instruction != 2) {
			continue;
		}
		V.end = i + 1;
		// its corners' box as a polygon: does its tiles' scissor leave any of it out?
		struct HollyScenePoly box = { .corners = 2, .x = { V.left, V.right }, .y = { V.top, V.bottom } };
		memcpy(box.tiles, V.tiles, sizeof(box.tiles));
		bool whole = number && insideTiles(&box, S);
		number = true;
		unsigned plane = whole && group.count < GROUP_MOST && group.instruction == instruction ? planeFor(&group, &V) : PLANES;
		if (plane == PLANES) {
			volumeGroup(G, S, &group, NULL, scale);
			plane = 0;
		}
		V.plane = (uint8_t) plane;
		group.instruction = instruction;
		group.planes = plane >= group.planes ? plane + 1 : group.planes;
		joinTiles(group.tiles, V.tiles);
		group.volumes[group.count++] = V;
		if (!whole) {
			int scissor[4];
			tilesOf(V.tiles, scale, scissor);
			volumeGroup(G, S, &group, scissor, scale);
		}
		V = (struct Volume) { .first = i + 1, .tiles = { 255, 255, 0, 0 }, .left = INFINITY, .top = INFINITY, .right = -INFINITY, .bottom = -INFINITY };
	}
	volumeGroup(G, S, &group, NULL, scale);
}

// The translucent polygons' order when the hardware sorts them: from the back (the least Z at their
// middle) to the front, the earlier first of two at the same depth
static const float* sortDepths;
static int byDepth(const void* a, const void* b) {
	uint32_t i = *(const uint32_t*) a, j = *(const uint32_t*) b;
	float x = sortDepths[i], y = sortDepths[j];
	return x < y ? -1 : x > y ? 1 : i < j ? -1 : i > j;
}

// The scene's draws, in order: vertices into G->vertices and draws into G->batches
static void draws(struct Gpu* G, struct DC* dc, const struct HollyScene* S, int scale) {
	const uint32_t* first = S->first;
	bool stencil = first[HOLLY_SCENE_OPAQUE_MODIFIER] < first[HOLLY_SCENE_TRANSLUCENT];
	G->vertexCount = G->batchCount = 0;
	G->shade.valid = false;
	G->clampNone = PVR(dc, PVR_FOG_CLAMP_MIN) == 0 && PVR(dc, PVR_FOG_CLAMP_MAX) == 0xFFFFFFFFu;
	G->whole[0] = G->whole[1] = 0;
	G->whole[2] = (int) S->width * scale;
	G->whole[3] = (int) S->height * scale;
	for (uint32_t i = first[HOLLY_SCENE_BACKGROUND]; i < first[HOLLY_SCENE_OPAQUE_MODIFIER]; ++i) {
		polygon(G, dc, S, &S->polys[i], 0, stencil, S->preSort, scale);
	}
	if (stencil) {
		volumes(G, S, scale);
		for (uint32_t i = first[HOLLY_SCENE_BACKGROUND]; i < first[HOLLY_SCENE_OPAQUE_MODIFIER]; ++i) {
			if (S->polys[i].shadow) {
				polygon(G, dc, S, &S->polys[i], 1, stencil, S->preSort, scale);
			}
		}
	}
	uint32_t n = first[HOLLY_SCENE_TRANSLUCENT_MODIFIER] - first[HOLLY_SCENE_TRANSLUCENT];
	if (S->preSort || n < 2) {
		for (uint32_t i = first[HOLLY_SCENE_TRANSLUCENT]; i < first[HOLLY_SCENE_TRANSLUCENT_MODIFIER]; ++i) {
			polygon(G, dc, S, &S->polys[i], 0, false, S->preSort, scale);
		}
		return;
	}
	if (n > G->orderCapacity) {
		uint32_t* order = realloc(G->order, n * sizeof(*order));
		float* depths = realloc(G->depths, n * sizeof(*depths));
		G->order = order ? order : G->order;
		G->depths = depths ? depths : G->depths;
		if (!order || !depths) {
			return;
		}
		G->orderCapacity = n;
	}
	for (uint32_t i = 0; i < n; ++i) {
		const struct HollyScenePoly* P = &S->polys[first[HOLLY_SCENE_TRANSLUCENT] + i];
		float z = 0;
		for (unsigned c = 0; c < P->corners; ++c) {
			z += P->z[c];
		}
		G->order[i] = i;
		G->depths[i] = z / P->corners;
	}
	sortDepths = G->depths;
	qsort(G->order, n, sizeof(*G->order), byDepth);
	for (uint32_t i = 0; i < n; ++i) {
		polygon(G, dc, S, &S->polys[first[HOLLY_SCENE_TRANSLUCENT] + G->order[i]], 0, false, false, scale);
	}
}

// ---- Renders

// The target for a render of the frame buffer at address, width by height: the one kept for it, or the
// one shown longest ago
static struct Frame* frameFor(struct Gpu* G, uint32_t address, int width, int height) {
	struct Frame* F = NULL;
	for (unsigned i = 0; i < FRAMES && !F; ++i) {
		F = G->frames[i].texture && G->frames[i].address == address ? &G->frames[i] : NULL;
	}
	for (unsigned i = 0; i < FRAMES && !F; ++i) {
		F = !G->frames[i].texture ? &G->frames[i] : NULL;
	}
	if (!F) {
		F = &G->frames[0];
		for (unsigned i = 1; i < FRAMES; ++i) {
			F = G->frames[i].used < F->used ? &G->frames[i] : F;
		}
	}
	if (F->texture && (F->textureWidth != width || F->textureHeight != height)) {
		gfxDestroyTexture(G->device, F->texture);
		F->texture = NULL;
	}
	if (!F->texture) {
		F->texture = makeTexture(G, width, height, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
		F->textureWidth = width;
		F->textureHeight = height;
	}
	F->address = address;
	F->used = ++G->frameClock;
	return F->texture ? F : NULL;
}

// The render's registers for pvr.frag
static void registers(struct DC* dc, struct Registers* R) {
	R->colours[0] = PVR(dc, PVR_FOG_COL_RAM);
	R->colours[1] = PVR(dc, PVR_FOG_COL_VERT);
	R->colours[2] = PVR(dc, PVR_FOG_CLAMP_MIN);
	R->colours[3] = PVR(dc, PVR_FOG_CLAMP_MAX);
	R->misc[0] = PVR(dc, PVR_FOG_DENSITY);
	R->misc[1] = PVR(dc, PVR_FPU_SHAD_SCALE);
	R->misc[2] = PVR(dc, PVR_PT_ALPHA_REF);
	R->misc[3] = PVR(dc, PVR_HALF_OFFSET);
}

void gpuSetFastFiltering(struct Gpu* G, bool fast) {
	G->fastFiltering = fast;
}

void gpuSetFastShading(struct Gpu* G, bool fast) {
	G->fastShading = fast;
}

// pvr.glsl's with ARQ_DC_LINEAR_DEPTH: Z times 2^-64
static float linearDepthOf(float z) {
	return z > 0 ? ldexpf(z, -64) : 0;
}

static float depthOf(float z) {
	if (!(z > 0)) {
		return 0;
	}
	// pvr.glsl's: log2(z), from the float's exponent and its mantissa's own log2 (near enough: the clear
	// only has to sit at the background's depth, which the background's draw writes exactly)
	int e;
	float m = frexpf(z, &e);
	float v = ((float) (e - 1) + log2f(2 * m) + 64) / 128;
	return v < 0 ? 0 : v > 1 ? 1 : v;
}

bool gpuRender(void* user, struct DC* dc) {
	struct Gpu* G = user;
	GfxDevice* D = G->device;
	const struct HollyScene* S = &dc->scene;
	G->render = dc->core.renders;
	dropDone(G);  // (any a render that ended early left)
	G->fogZero = true;
	for (unsigned i = 0; i < 128 && G->fogZero; ++i) {
		G->fogZero = !(PVR(dc, PVR_FOG_TABLE + 4 * i) & 0xFFFF);
	}
	uint32_t sof1 = PVR(dc, PVR_FB_W_SOF1), scaler = PVR(dc, PVR_SCALER_CTL);
	bool toTexture = sof1 & 0x01000000;
	int scale = toTexture ? 1 : G->scale, width = (int) S->width * scale, height = (int) S->height * scale;
	if (width <= 0 || height <= 0 || width > gfxCaps(D)->maxTextureSize || height > gfxCaps(D)->maxTextureSize) {
		return false;
	}
	// what the draws read, made and sent before the pass: the textures (as the draws find them), the
	// palette, the vertices and the registers
	draws(G, dc, S, scale);
	uint32_t palette[1024];
	dcPalette(dc, palette);
	if (!G->paletteSent || memcmp(palette, G->paletteWords, sizeof(palette))) {
		memcpy(G->paletteWords, palette, sizeof(palette));
		gfxUploadTexture(D, G->palette, 0, 0, 1024, 1, palette, 0);
		G->paletteSent = true;
	}
	// the fog table's coefficient for each of the 2048 places a Z's bits pick (pvr.frag's fogTable()):
	// entry, the one after it and the sixteenth between, worked out here once instead of at each pixel
	uint32_t fog[128];
	for (unsigned i = 0; i < 128; ++i) {
		fog[i] = PVR(dc, PVR_FOG_TABLE + 4 * i) & 0xFFFF;
	}
	if (!G->fogSent || memcmp(fog, G->fogWords, sizeof(fog))) {
		memcpy(G->fogWords, fog, sizeof(fog));
		uint32_t* coefficients = pixels(G, 2048);
		for (unsigned key = 0; key < 2048; ++key) {
			int here = (int) ((fog[key >> 4] >> 8) & 255), next = (int) (fog[key >> 4] & 255), d = (next - here) * (int) (key & 15);
			coefficients[key] = (uint32_t) (here + d / 16) * 0x01010101u;
		}
		gfxUploadTexture(D, G->palette, 0, 1, 1024, 2, coefficients, 0);
		G->fogSent = true;
	}
	GfxRef vertices = { 0 }, uniforms = { 0 };
	if (G->vertexCount) {
		void* v = gfxStream(D, G->vertexCount * sizeof(struct Vertex), 16, &vertices);
		if (!v) {
			return false;
		}
		memcpy(v, G->vertices, G->vertexCount * sizeof(struct Vertex));
	}
	struct Registers* R = gfxStream(D, sizeof(struct Registers), 256, &uniforms);
	if (!R) {
		return false;
	}
	registers(dc, R);
	if (G->fastFiltering) {
		R->misc[3] |= 0x80000000u;
	}
	// the target, and the depth and stencil
	struct Frame* F = NULL;
	GfxTexture* target;
	if (toTexture) {
		if (!G->copy || G->copyWidth != width || G->copyHeight != height) {
			if (G->copy) {
				gfxDestroyTexture(D, G->copy);
			}
			G->copy = makeTexture(G, width, height, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
			G->copyWidth = width;
			G->copyHeight = height;
		}
		target = G->copy;
	} else {
		F = frameFor(G, sof1 & dc->holly.vramMask, width, height);
		target = F ? F->texture : NULL;
	}
	if (!G->depth || G->depthWidth < width || G->depthHeight < height) {
		if (G->depth) {
			gfxDestroyTexture(D, G->depth);
		}
		G->depthWidth = width > G->depthWidth ? width : G->depthWidth;
		G->depthHeight = height > G->depthHeight ? height : G->depthHeight;
		G->depth = makeTexture(G, G->depthWidth, G->depthHeight, G->linearDepth || G->floatDepth ? GFX_FORMAT_DEPTH32F_STENCIL : GFX_FORMAT_DEPTH_STENCIL, GFX_TEXTURE_TARGET);
	}
	if (!target || !G->depth) {
		return false;
	}
	bool background = S->first[HOLLY_SCENE_OPAQUE] > S->first[HOLLY_SCENE_BACKGROUND];
	gfxBeginPass(D, &(struct GfxPass) {
		.colors = { { target, GFX_CLEAR, false, { 0, 0, 0, 0 } } },
		.depth = { G->depth, GFX_CLEAR, true, { background ? (G->linearDepth || G->floatDepth ? linearDepthOf(S->backgroundDepth) : depthOf(S->backgroundDepth)) : 0, 0, 0, 0 } },
		.area = { 0, 0, width, height },
	});
	gfxViewport(D, 0, 0, (float) width, (float) height);
	// the ISP samples a pixel at its corner or its centre (HALF_OFFSET bit 0), the TSP at its own (bit 1)
	uint32_t half = PVR(dc, PVR_HALF_OFFSET);
	float shift = half & 1 ? 0 : 0.5f, tsp = (float) ((int) ((half >> 1) & 1) - (int) (half & 1)) * 0.5f * (float) scale;
	struct Constants k = { { 2.0f / (float) S->width, 2.0f / (float) S->height, shift, shift }, 0, S->backgroundDepth, tsp, G->floatDepth };
	// (they change only with the pass, and are sent only then: the GL device streams them again for
	// each draw they are sent for)
	bool sent = false;
	for (uint32_t i = 0; i < G->batchCount; ++i) {
		const struct Batch* B = &G->batches[i];
		int x0 = B->scissor[0] < width ? B->scissor[0] : width, y0 = B->scissor[1] < height ? B->scissor[1] : height;
		int x1 = B->scissor[0] + B->scissor[2], y1 = B->scissor[1] + B->scissor[3];
		x1 = x1 < width ? x1 : width;
		y1 = y1 < height ? y1 : height;
		if (x1 <= x0 || y1 <= y0) {
			continue;
		}
		gfxScissor(D, x0, y0, x1 - x0, y1 - y0);
		if (B->state.stencil) {
			gfxStencilReference(D, B->reference);
		}
		if (B->kind == DRAW_FILL) {
			gfxUse(D, G->fill, &B->state);
			gfxDraw(D, 3, 0);
			continue;
		}
		gfxUse(D, B->kind == DRAW_VOLUMES ? G->volumes : (G->fastShading ? G->fastPolygons : G->polygons)[B->variant], &B->state);
		if (!sent || k.pass != B->pass) {
			k.pass = B->pass;
			gfxConstants(D, &k, sizeof(k));
			sent = true;
		}
		if (B->kind == DRAW_POLYGONS) {
			struct GfxSampler sampler = { G->fastFiltering || G->fastShading ? GFX_LINEAR : GFX_NEAREST, GFX_CLAMP, GFX_CLAMP };
			if (B->sampling) {
				// Fast shading's specialized programs sample a texture without mipmaps through the GPU's own
				// wrapping (pvr.frag's fastFiltered()): its clamp and flip bits, and its filter
				uint32_t tsp = B->sampling;
				sampler.filter = B->variant & 2 ? GFX_LINEAR : GFX_NEAREST;
				sampler.wrapU = tsp & (1u << 16) ? GFX_CLAMP : tsp & (1u << 18) ? GFX_MIRROR : GFX_REPEAT;
				sampler.wrapV = tsp & (1u << 15) ? GFX_CLAMP : tsp & (1u << 17) ? GFX_MIRROR : GFX_REPEAT;
			}
			gfxBindTexture(D, 0, B->texture, sampler);
			gfxBindTexture(D, 1, G->palette, (struct GfxSampler) { 0 });
			gfxBindBuffer(D, 2, uniforms, sizeof(struct Registers));
		}
		gfxBindVertices(D, vertices);
		gfxDraw(D, (int) B->count, (int) B->first);
	}
	gfxEndPass(D);
	dropDone(G);
	if (!toTexture) {
		F->width = S->width;
		F->height = S->height;
		F->across = scaler & 0x10000 ? 2 : 1;
		F->factor = scaler & 0xFFFF ? scaler & 0xFFFF : 0x400;
		F->render = G->render;
		return true;
	}
	// a texture: read back and written into video RAM as the CPU's renderer writes it
	size_t bytes = (size_t) width * height * 4;
	if (!G->readback || G->readbackSize < bytes) {
		if (G->readback) {
			gfxDestroyReadback(D, G->readback);
		}
		G->readback = gfxCreateReadback(D, bytes);
		G->readbackSize = G->readback ? bytes : 0;
	}
	if (!G->readback) {
		return false;
	}
	gfxReadTexture(D, G->readback, target, 0, 0, width, height);
	const uint8_t* rgba = gfxReadbackWait(D, G->readback);
	uint32_t* argb = pixels(G, (size_t) width * height);
	if (!rgba || !argb) {
		return false;
	}
	for (size_t i = 0; i < (size_t) width * height; ++i) {
		argb[i] = (uint32_t) rgba[4 * i + 3] << 24 | (uint32_t) rgba[4 * i] << 16 | (uint32_t) rgba[4 * i + 1] << 8 | rgba[4 * i + 2];
	}
	dcWriteRender(dc, argb, (unsigned) width, (unsigned) height);
	return true;
}

// ---- The picture

// Where a 32-bit path offset's word is by the 64-bit path, near enough to say which pages a span takes:
// in each 8 MB, the offsets below 4 MB are the even words, twice as far, and those above the odd ones
// (a NAOMI's 16 MB are two such)
static uint32_t path64(uint32_t a) {
	return (a & 0xFF800000u) | ((a & 0x3FFFFFu) << 1);
}

bool gpuShow(struct Gpu* G, struct DC* dc, GfxTexture* target) {
	GfxDevice* D = G->device;
	unsigned width, height;
	if (!dcFramebuffer(dc, NULL, &width, &height)) {
		return false;
	}
	int s = G->scale, to[4] = { 0, 0, (int) width * s, (int) height * s };
	// a render of the frame buffer the output reads, unless the CPU wrote into it since
	uint32_t first, end, first2, end2;
	dcFramebufferSpan(dc, 0, &first, &end);
	dcFramebufferSpan(dc, 1, &first2, &end2);
	bool interlaced = PVR(dc, PVR_SPG_CONTROL) & 0x10;
	for (unsigned i = 0; i < FRAMES; ++i) {
		struct Frame* F = &G->frames[i];
		if (!F->texture || F->address != first) {
			continue;
		}
		bool written = dcVramWrittenSince(dc, path64(first), path64(end - 1) + 8, F->render);
		written |= interlaced && dcVramWrittenSince(dc, path64(first2), path64(end2 - 1) + 8, F->render);
		if (written) {
			break;
		}
		// the frame buffer's pixels from the render's: halved across, and a line every factor over 0x400
		int from[4] = { 0, 0, (int) (width * F->across) * s, (int) ((uint64_t) height * F->factor / 0x400) * s };
		from[2] = from[2] < F->textureWidth ? from[2] : F->textureWidth;
		from[3] = from[3] < F->textureHeight ? from[3] : F->textureHeight;
		F->used = ++G->frameClock;
		gfxBlitTexture(D, target, to, F->texture, from, GFX_LINEAR);
		return true;
	}
	// the frame buffer as it is in video RAM
	uint32_t* p = pixels(G, (size_t) width * height);
	return p && dcFramebuffer(dc, p, &width, &height) && gpuPixels(G, target, p, width, height, width, to);
}

bool gpuPixels(struct Gpu* G, GfxTexture* target, const uint32_t* from, unsigned width, unsigned height, size_t pitch, const int to[4]) {
	GfxDevice* D = G->device;
	if (!width || !height) {
		return false;
	}
	if (!G->picture || G->pictureWidth < (int) width || G->pictureHeight < (int) height) {
		if (G->picture) {
			gfxDestroyTexture(D, G->picture);
		}
		G->pictureWidth = (int) width > G->pictureWidth ? (int) width : G->pictureWidth;
		G->pictureHeight = (int) height > G->pictureHeight ? (int) height : G->pictureHeight;
		G->picture = makeTexture(G, G->pictureWidth, G->pictureHeight, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
		if (!G->picture) {
			return false;
		}
	}
	// (opaque: the frontend may mind the alpha)
	uint32_t* p = malloc((size_t) width * height * sizeof(*p));
	if (!p) {
		return false;
	}
	for (unsigned y = 0; y < height; ++y) {
		for (unsigned x = 0; x < width; ++x) {
			p[(size_t) y * width + x] = from[y * pitch + x] | 0xFF000000;
		}
	}
	gfxUploadTexture(D, G->picture, 0, 0, (int) width, (int) height, p, 0);
	free(p);
	gfxBlitTexture(D, target, to, G->picture, (int[4]) { 0, 0, (int) width, (int) height }, GFX_NEAREST);
	return true;
}
