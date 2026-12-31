/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu.h"
#include "gfx-gl.h"

#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "linear_pvr.vert.h"
#include "linear_secondary.frag.h"
#include "linear_volume.frag.h"
#include "over.frag.h"
#include "over.vert.h"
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
#include "secondary.frag.h"
#include "volume.frag.h"

// The PowerVR2's registers read here, by their offsets (holly.inc and core.inc name them)
enum {
	PVR_FB_W_CTRL = 0x048, PVR_FB_W_LINESTRIDE = 0x04C, PVR_FB_W_SOF1 = 0x060, PVR_FB_W_SOF2 = 0x064,
	PVR_FB_Y_CLIP = 0x06C, PVR_FPU_SHAD_SCALE = 0x074, PVR_HALF_OFFSET = 0x080, PVR_FOG_COL_RAM = 0x0B0,
	PVR_FOG_COL_VERT = 0x0B4,
	PVR_FOG_DENSITY = 0x0B8, PVR_FOG_CLAMP_MAX = 0x0BC, PVR_FOG_CLAMP_MIN = 0x0C0, PVR_SPG_CONTROL = 0x0D0, PVR_TEXT_CONTROL = 0x0E4,
	PVR_SCALER_CTL = 0x0F4, PVR_PT_ALPHA_REF = 0x11C, PVR_FOG_TABLE = 0x200,
};
#define PVR(dc, r) ((dc)->holly.pvr[(r) >> 2])

enum {
	// textures kept at most, their texels together (128 MB), and the renders one may go unused before it is
	// let go when either fills. What one render uses past them is drawn blank: only a broken scene does.
	TEXTURES_MOST = 8192, TEXELS_MOST = 1 << 25, TEXTURES_IDLE = 120,
	// where they are found by their keys
	TEXTURES_AT = 1 << 14,
	// renders kept for the video output to show
	FRAMES = 4,
	// pvr.frag's flags
	F_PUNCH_THROUGH = HOLLY_SCENE_F_PUNCH_THROUGH, F_SHADOW = HOLLY_SCENE_F_SHADOW, F_VOLUMES = HOLLY_SCENE_F_VOLUMES,
	F_BACKGROUND = HOLLY_SCENE_F_BACKGROUND,
	// the stencil's bits: area 1, the shown polygon has the shadow bit, and the rest (planeBits) a modifier
	// volume's inside so far
	S_AREA = 2, S_SHADOW = 0x80, PLANES = 6,
	// the modifier volumes drawn together at most
	GROUP_MOST = 96,
};
static const uint8_t planeBits[PLANES] = { 0x01, 0x04, 0x08, 0x10, 0x20, 0x40 };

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

// A texture on the device. The emulation says what is done to it in a render's job (struct Op), and only
// the thread that draws makes it, fills it and lets it go.
struct Tex {
	GfxTexture* gfx;
};

// A texture made from video RAM: what it was made from (its TCW, its TSP's sizes and the stride it
// was read with), where it was in video RAM, the render it was made in, and the renders it was last
// used and last checked in
struct Texture {
	uint64_t key;
	struct Tex* texture;
	uint32_t first, end;
	uint32_t made, used, checked, texels;
};

// A render's picture: its texture and, with a thread that draws, the job that draws it, the fence set after
// that and the one set after it was last shown (each a GLsync the other context waits for), and the
// texture as the context that shows it has it
struct Picture {
	struct Tex* texture;
	int width, height;
	uint64_t job;
	void *drawn, *shown;
	GfxTexture* wrapped;
};

// A render of the frame buffer at FB_W_SOF1's address (by the 32-bit path), kept to show: its extent in
// the console's pixels, the scaler's (2 across for halved, and the vertical factor over 0x400) and the
// render it was drawn in.
struct Frame {
	struct Picture* picture;
	uint32_t address;
	unsigned width, height, across, factor;
	uint32_t render;
	uint64_t used;
	// Where video RAM is to have it (32-bit path offsets), with what registers, for gpuFetch()
	uint32_t first, end, registers[DC_DRAWN_REGS];
};

// (DRAW_TO_SECONDARY: polygons into the secondary accumulation buffer; DRAW_FROM_SECONDARY: with its colors)
enum { DRAW_POLYGONS, DRAW_VOLUMES, DRAW_TO_SECONDARY, DRAW_FROM_SECONDARY };

// pvr.frag's variants, by variantOf()
enum { GPU_VARIANTS = 24 };

// A draw: what program, with what state, texture, scissor and stencil reference, which of the
// scene's vertices (by the indices from first)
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
	uint8_t list, shadow, volumes, pass, reference, variant, kind;
	uint32_t isp, tsp, tcw, sampling;
	GfxTexture* texture;
	struct GfxState state;
};

// What a job does to a texture: makes it (width by height, its format and usage), fills a rectangle of it
// (from the job's data at offset) or lets it go (after the pass, which may still draw with it)
enum { OP_MAKE, OP_FILL, OP_DROP };
struct Op {
	uint8_t kind, format;
	uint16_t usage;
	struct Tex* tex;
	int x, y, width, height;
	size_t offset;
};

enum { TEXTURES_OF = 4096 };
struct TextureOf {
	uint32_t tsp, tcw;
	bool taken;
	struct Tex* tex;
};

// A render as it was at STARTRENDER, for the thread that draws, with nothing of the machine's in it: the
// scene, a texture for each volume of each polygon (NULL for none), the textures' work and its pixels, the
// registers, and the target. A render to a texture has its pixels read back into read, as ARGB; a fetch
// draws nothing, and has the target's (fetchWidth by fetchHeight, fetchScale as large there).
struct Job {
	struct HollyScene scene;
	// The scene comes later, from the tile accelerator's thread (dc.h's dcSetRendererLate()): whether it has
	// (lock guards it), and until then the textures it may name, by their words (textureOf()'s table)
	bool late, ready;
	struct TextureOf* of;
	struct Tex** textures;
	uint32_t textureCapacity;
	struct Op* ops;
	uint32_t opCount, opCapacity;
	uint32_t* data;
	size_t dataCount, dataCapacity;
	struct Registers registers;
	int scale;
	bool fogZero, clampNone, fastFiltering, fastShading, toTexture, fetch, readOk;
	int fetchWidth, fetchHeight, fetchScale;
	struct Tex *target, *depth;
	struct Picture* picture;
	void* wait;
	uint32_t* read;
	size_t readCapacity;
};

// (one that is drawn and one behind it)
enum { JOBS = 2 };

// The special programs asked for, in order, and how many of them the thread that builds them (building())
// has done. No more than BUILDS: a driver keeps some megabytes for each, and a broken scene's polygons can
// ask for thousands. The others' draws keep to the general programs.
enum { BUILDS = 512 };
struct Wanted {
	bool fast;
	uint8_t variant;
	bool done;
	uint32_t specs[3];
};
struct Builder {
	const struct GfxHost* host;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t changed;
	struct Wanted wanted[BUILDS];
	uint32_t count, built;
	bool on, failed, quit;
};

// The renderer in two halves. The emulation's: gpuRender() makes a job of each render, with the textures
// from video RAM and the frames kept, and gpuShow() shows one. The drawing's: run() does a job on the
// device. The second is on a thread and device of its own after gpuCreateThreaded(), else one calls the
// other.
struct Gpu {
	// the drawing's device, and the one the frontend's picture is drawn with (the same without a thread)
	GfxDevice *device, *show;
	int scale;
	// The jobs given and done so far, and the thread (lock guards these and the frames' drawn)
	struct Job jobs[JOBS];
	uint64_t given, done;
	// A late scene named a texture that wasn't among its job's: the renders after have their scenes first
	// for a while (early of them)
	bool missed;
	unsigned early;
	bool threaded, quit, started, failed;
	const struct GfxHost* host;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t changed;
	char* error;
	size_t errorSize;
	struct Builder builder;
	// The job run() is at
	struct Job* job;
	// The last polygon's (polygon()), while the scene's draws are made
	struct Shade shade;
	// The render's whole area, the scissor of a polygon inside its tiles (draws())
	int whole[4];
	// the polygons' programs by variant() (the unused ones NULL), exact and with Fast shading, the modifier
	// volumes'
	GfxProgram *polygons[GPU_VARIANTS], *fastPolygons[GPU_VARIANTS], *volumes;
	// the depth from the corners, in 32-bit float depth (pvr.glsl's ARQ_DC_LINEAR_DEPTH)
	bool linearDepth, floatDepth;
	GfxTexture *blank, *picture, *small;
	// gpuOver()'s, on show
	GfxProgram* overProgram;
	GfxTexture* over;
	int overWidth, overHeight;
	struct Tex *depth, *palette, *copy;
	// the secondary accumulation buffer, once a scene draws into it or takes from it, and what draws from it
	GfxTexture* secondary;
	int secondaryWidth, secondaryHeight;
	GfxProgram* fromSecondary;
	bool secondaryUsed;
	int depthWidth, depthHeight, pictureWidth, pictureHeight, copyWidth, copyHeight, smallWidth, smallHeight;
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
	uint32_t textureCount, texels;
	uint16_t textureAt[TEXTURES_AT];  // (by textureSlot(): one more than its place in textures, 0 for none)
	struct Frame frames[FRAMES];
	// (one for each frame, one held to be shown and one to draw meanwhile)
	struct Picture pictures[FRAMES + 2];
	// Pictures shown a frame late (gpuSetShowLater()): the one the last gpuShow() came to, NULL for none,
	// with the rectangles it is shown from and to
	bool showLater;
	struct Picture* held;
	int heldFrom[4], heldTo[4];
	uint64_t frameClock;
	uint32_t* indices;  // (of the job's scene's vertices)
	uint32_t indexCount, indexCapacity;
	struct Batch* batches;
	uint32_t batchCount, batchCapacity;
	uint32_t* order;
	float* depths;
	uint32_t orderCapacity;
	uint32_t* pixels;
	size_t pixelCapacity;
	uint32_t render;
	struct GfxState base;
	// gpuSetFastFiltering's and gpuSetFastShading's, and the job's
	bool wantFiltering, wantShading, fastFiltering, fastShading;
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

// The job the emulation makes
static struct Job* making(struct Gpu* G) {
	return &G->jobs[G->given % JOBS];
}

static struct Op* op(struct Gpu* G, uint8_t kind, struct Tex* tex) {
	struct Job* J = making(G);
	if (J->opCount == J->opCapacity) {
		uint32_t capacity = J->opCapacity ? 2 * J->opCapacity : 256;
		struct Op* ops = realloc(J->ops, capacity * sizeof(*ops));
		if (!ops) {
			return NULL;
		}
		J->ops = ops;
		J->opCapacity = capacity;
	}
	struct Op* o = &J->ops[J->opCount++];
	*o = (struct Op) { .kind = kind, .tex = tex };
	return o;
}

// A texture the job makes
static struct Tex* texMake(struct Gpu* G, int width, int height, enum GfxFormat format, unsigned usage) {
	struct Tex* T = calloc(1, sizeof(*T));
	struct Op* o = T ? op(G, OP_MAKE, T) : NULL;
	if (!o) {
		free(T);
		return NULL;
	}
	o->format = (uint8_t) format;
	o->usage = (uint16_t) usage;
	o->width = width;
	o->height = height;
	return T;
}

// Where to put the pixels the job fills a rectangle of the texture with, packed (until the next texFill())
static uint32_t* texFill(struct Gpu* G, struct Tex* T, int x, int y, int width, int height) {
	struct Job* J = making(G);
	size_t count = (size_t) width * height;
	if (J->dataCount + count > J->dataCapacity) {
		size_t capacity = J->dataCapacity ? 2 * J->dataCapacity : 1 << 20;
		while (capacity < J->dataCount + count) {
			capacity *= 2;
		}
		uint32_t* data = realloc(J->data, capacity * sizeof(*data));
		if (!data) {
			return NULL;
		}
		J->data = data;
		J->dataCapacity = capacity;
	}
	struct Op* o = op(G, OP_FILL, T);
	if (!o) {
		return NULL;
	}
	o->x = x;
	o->y = y;
	o->width = width;
	o->height = height;
	o->offset = J->dataCount;
	J->dataCount += count;
	return J->data + o->offset;
}

// A texture the job lets go. (Out of memory for that, it is kept for good: an earlier job may still use it.)
static void texDrop(struct Gpu* G, struct Tex* T) {
	if (T) {
		op(G, OP_DROP, T);
	}
}

static void texFree(struct Gpu* G, struct Tex* T) {
	if (T) {
		if (T->gfx) {
			gfxDestroyTexture(G->device, T->gfx);
		}
		free(T);
	}
}

// pvr.frag's programs on a device, by variantOf(), exact and with Fast shading
static bool polygonPrograms(GfxDevice* device, bool linearDepth, GfxProgram** polygons, GfxProgram** fastPolygons) {
	struct GfxCode vertex = linearDepth ? (struct GfxCode) GFX_CODE(linear_pvr_vert) : (struct GfxCode) GFX_CODE(pvr_vert);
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
		polygons[v] = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = vertex, .fragment = fragments[linearDepth][v],
		                                                                  .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_UNIFORM },
		                                                                  .constantBytes = sizeof(struct Constants), .specs = 3, .name = "arqDC polygons" });
		fastPolygons[v] = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = vertex, .fragment = fastFragments[linearDepth][v],
		                                                                      .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_UNIFORM },
		                                                                      .constantBytes = sizeof(struct Constants), .specs = 3, .name = "arqDC polygons (fast)" });
		programs &= polygons[v] != NULL && fastPolygons[v] != NULL;
	}
	return programs;
}

// The drawing's programs and textures, on its thread. False with the reason in error.
static bool begin(struct Gpu* G, char* error, size_t errorSize) {
	GfxDevice* device = G->device;
	// Linear depth needs a float depth buffer and clip space's depth from 0 to 1, as Vulkan's is and GL's
	// with clip control: GL's own goes from -1 to 1 and is halved and moved up by a half, which loses
	// depths as small as these.
	G->linearDepth = gfxCaps(device)->depth32fStencil && gfxCaps(device)->depthZeroToOne;
	// (the float depth buffer all the same without it, with the fragment program writing the depth: the
	// logarithm's 24 bits can't tell a polygon from the background just behind it. The GPU then shades the
	// hidden pixels too.)
	G->floatDepth = gfxCaps(device)->depth32fStencil && !G->linearDepth;
	struct GfxCode vertex = G->linearDepth ? (struct GfxCode) GFX_CODE(linear_pvr_vert) : (struct GfxCode) GFX_CODE(pvr_vert);
	bool programs = polygonPrograms(device, G->linearDepth, G->polygons, G->fastPolygons);
	G->volumes = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = vertex, .fragment = G->linearDepth ? (struct GfxCode) GFX_CODE(linear_volume_frag) : (struct GfxCode) GFX_CODE(volume_frag),
	                                                              .constantBytes = sizeof(struct Constants), .name = "arqDC modifier volumes" });
	G->fromSecondary = gfxCreateProgram(device, &(struct GfxProgramInfo) { .vertex = vertex, .fragment = G->linearDepth ? (struct GfxCode) GFX_CODE(linear_secondary_frag) : (struct GfxCode) GFX_CODE(secondary_frag),
	                                                                    .bindings = { GFX_BIND_TEXTURE }, .constantBytes = sizeof(struct Constants), .name = "arqDC polygons from the secondary buffer" });
	G->palette = calloc(1, sizeof(*G->palette));
	if (G->palette) {
		G->palette->gfx = makeTexture(G, 1024, 3, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
	}
	G->blank = makeTexture(G, 1, 1, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
	if (!programs || !G->volumes || !G->fromSecondary || !G->palette || !G->palette->gfx || !G->blank) {
		snprintf(error, errorSize, "%s", gfxError(device));
		return false;
	}
	// the state every polygon's draw starts from: pvr.vert's corners
	static const struct GfxVertexAttribute attributes[GFX_ATTRIBUTES_MAX] = {
		{ GFX_FLOAT3, 0, offsetof(struct HollySceneVertex, x) },
		{ GFX_FLOAT4, 1, offsetof(struct HollySceneVertex, uv) },
		{ GFX_UBYTE4, 2, offsetof(struct HollySceneVertex, colours[0]) },
		{ GFX_UBYTE4, 3, offsetof(struct HollySceneVertex, colours[1]) },
		{ GFX_UBYTE4, 4, offsetof(struct HollySceneVertex, colours[2]) },
		{ GFX_UBYTE4, 5, offsetof(struct HollySceneVertex, colours[3]) },
		{ GFX_UINT4, 6, offsetof(struct HollySceneVertex, words[0]) },
		{ GFX_UINT2, 7, offsetof(struct HollySceneVertex, words[4]) },
	};
	G->base.topology = GFX_TRIANGLES;
	G->base.depthTest = true;
	G->base.stride = sizeof(struct HollySceneVertex);
	memcpy(G->base.attributes, attributes, sizeof(attributes));
	return true;
}

// Everything on the drawing's device let go, on its thread, with every job done
static void end(struct Gpu* G) {
	GfxDevice* D = G->device;
	// (what a job that wasn't given has made so far)
	struct Job* J = making(G);
	for (uint32_t i = 0; i < J->opCount; ++i) {
		if (J->ops[i].kind == OP_DROP) {
			texFree(G, J->ops[i].tex);
		}
	}
	for (uint32_t i = 0; i < G->textureCount; ++i) {
		texFree(G, G->textures[i].texture);
	}
	for (unsigned i = 0; i < FRAMES + 2; ++i) {
		texFree(G, G->pictures[i].texture);
	}
	texFree(G, G->depth);
	texFree(G, G->palette);
	texFree(G, G->copy);
	if (G->small) {
		gfxDestroyTexture(D, G->small);
	}
	if (G->secondary) {
		gfxDestroyTexture(D, G->secondary);
	}
	if (G->fromSecondary) {
		gfxDestroyProgram(D, G->fromSecondary);
	}
	if (G->blank) {
		gfxDestroyTexture(D, G->blank);
	}
	GfxProgram* programs[1 + 2 * GPU_VARIANTS] = { G->volumes };
	memcpy(&programs[1], G->polygons, sizeof(G->polygons));
	memcpy(&programs[1 + GPU_VARIANTS], G->fastPolygons, sizeof(G->fastPolygons));
	for (unsigned i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i) {
		if (programs[i]) {
			gfxDestroyProgram(D, programs[i]);
		}
	}
	if (G->readback) {
		gfxDestroyReadback(D, G->readback);
	}
}

static void run(struct Gpu* G, struct Job* J);

static void* drawing(void* user) {
	struct Gpu* G = user;
	G->device = G->host->make(G->host->user, G->error, G->errorSize);
	bool made = G->device && begin(G, G->error, G->errorSize);
	pthread_mutex_lock(&G->lock);
	G->started = true;
	G->failed = !made;
	pthread_cond_broadcast(&G->changed);
	while (made) {
		while (G->done == G->given && !G->quit) {
			pthread_cond_wait(&G->changed, &G->lock);
		}
		if (G->done == G->given) {
			break;
		}
		struct Job* J = &G->jobs[G->done % JOBS];
		pthread_mutex_unlock(&G->lock);
		run(G, J);
		pthread_mutex_lock(&G->lock);
		++G->done;
		pthread_cond_broadcast(&G->changed);
	}
	pthread_mutex_unlock(&G->lock);
	if (G->device) {
		end(G);
		G->host->drop(G->host->user, G->device);
	}
	return NULL;
}

// ---- Programs built beside the drawing

// Drivers do much of a program's compiling in the call that asks for it, "in the background" or not: some
// 75 ms each on a handheld, which held the picture up the first time a scene was drawn. So a thread with a
// device of its own builds them, which leaves them in the devices' cache folder, and the drawing's device
// loads them from there.

static struct GfxLayout targetLayout(const struct Gpu* G) {
	return (struct GfxLayout) { { GFX_FORMAT_RGBA8 }, G->linearDepth || G->floatDepth ? GFX_FORMAT_DEPTH32F_STENCIL : GFX_FORMAT_DEPTH_STENCIL, 1 };
}

static void* building(void* user) {
	struct Gpu* G = user;
	struct Builder* U = &G->builder;
	char error[256];
	GfxDevice* D = U->host->make(U->host->user, error, sizeof(error));
	GfxProgram* programs[2][GPU_VARIANTS] = { 0 };
	bool made = D && polygonPrograms(D, G->linearDepth, programs[0], programs[1]);
	struct GfxState state = G->base;
	struct GfxLayout const layout = targetLayout(G);
	pthread_mutex_lock(&U->lock);
	U->failed = !made;
	while (made) {
		while (U->built == U->count && !U->quit) {
			pthread_cond_wait(&U->changed, &U->lock);
		}
		if (U->quit) {
			break;
		}
		struct Wanted* W = &U->wanted[U->built];
		pthread_mutex_unlock(&U->lock);
		memcpy(state.specs, W->specs, sizeof(W->specs));
		GfxProgram* program = programs[W->fast][W->variant];
		gfxPrepare(D, program, &state, &layout);
		for (unsigned i = 0; i < 3000 && !gfxPrepared(D, program, &state, &layout); ++i) {
			nanosleep(&(struct timespec) { .tv_nsec = 1000000 }, NULL);
		}
		pthread_mutex_lock(&U->lock);
		W->done = true;
		++U->built;
	}
	pthread_mutex_unlock(&U->lock);
	for (unsigned v = 0; D && v < 2 * GPU_VARIANTS; ++v) {
		if (programs[v / GPU_VARIANTS][v % GPU_VARIANTS]) {
			gfxDestroyProgram(D, programs[v / GPU_VARIANTS][v % GPU_VARIANTS]);
		}
	}
	if (D) {
		U->host->drop(U->host->user, D);
	}
	return NULL;
}

// Whether the drawing's device may make a special program: the builder has done with it (asked for now if
// it wasn't) or can't be asked, and it is one of the BUILDS
static bool built(struct Gpu* G, bool fast, uint8_t variant, const uint32_t specs[3]) {
	struct Builder* U = &G->builder;
	if (U->on) {
		pthread_mutex_lock(&U->lock);
	}
	uint32_t i = U->count;
	while (i > 0 && !(U->wanted[i - 1].variant == variant && U->wanted[i - 1].fast == fast && !memcmp(U->wanted[i - 1].specs, specs, sizeof(U->wanted[0].specs)))) {
		--i;
	}
	if (!i && U->count < BUILDS) {
		U->wanted[U->count++] = (struct Wanted) { fast, variant, false, { specs[0], specs[1], specs[2] } };
		i = U->count;
		if (U->on) {
			pthread_cond_signal(&U->changed);
		}
	}
	bool may = i && (!U->on || U->failed || U->wanted[i - 1].done);
	if (U->on) {
		pthread_mutex_unlock(&U->lock);
	}
	return may;
}

void gpuBuildBeside(struct Gpu* G, const struct GfxHost* host) {
	struct Builder* U = &G->builder;
	if (U->on || !G->threaded) {
		return;
	}
	U->host = host;
	pthread_mutex_init(&U->lock, NULL);
	pthread_cond_init(&U->changed, NULL);
	// the general programs first, which draw until the special ones are there
	for (unsigned v = 0; v < GPU_VARIANTS; ++v) {
		if (G->polygons[v] && U->count < BUILDS) {
			U->wanted[U->count++] = (struct Wanted) { G->wantShading, (uint8_t) v, false, { 0 } };
		}
	}
	U->on = pthread_create(&U->thread, NULL, building, G) == 0;
	if (!U->on) {
		pthread_mutex_destroy(&U->lock);
		pthread_cond_destroy(&U->changed);
	}
}

static void buildingEnd(struct Gpu* G) {
	struct Builder* U = &G->builder;
	if (U->on) {
		pthread_mutex_lock(&U->lock);
		U->quit = true;
		pthread_cond_signal(&U->changed);
		pthread_mutex_unlock(&U->lock);
		pthread_join(U->thread, NULL);
		pthread_mutex_destroy(&U->lock);
		pthread_cond_destroy(&U->changed);
		U->on = false;
	}
}

static struct Gpu* create(GfxDevice* show, int scale, char* error, size_t errorSize) {
	struct Gpu* G = calloc(1, sizeof(*G));
	if (!G || !show) {
		snprintf(error, errorSize, "%s", G ? "no device" : "out of memory");
		free(G);
		return NULL;
	}
	G->show = show;
	G->scale = scale < 1 ? 1 : scale > 8 ? 8 : scale;
	pthread_mutex_init(&G->lock, NULL);
	pthread_cond_init(&G->changed, NULL);
	return G;
}

struct Gpu* gpuCreate(GfxDevice* device, int scale, char* error, size_t errorSize) {
	struct Gpu* G = create(device, scale, error, errorSize);
	if (G) {
		G->device = device;
		if (!begin(G, error, errorSize)) {
			gpuDestroy(G);
			return NULL;
		}
	}
	return G;
}

struct Gpu* gpuCreateThreaded(const struct GfxHost* host, GfxDevice* show, int scale, char* error, size_t errorSize) {
	struct Gpu* G = create(show, scale, error, errorSize);
	if (!G) {
		return NULL;
	}
	G->host = host;
	G->error = error;
	G->errorSize = errorSize;
	G->threaded = pthread_create(&G->thread, NULL, drawing, G) == 0;
	if (G->threaded) {
		pthread_mutex_lock(&G->lock);
		while (!G->started) {
			pthread_cond_wait(&G->changed, &G->lock);
		}
		pthread_mutex_unlock(&G->lock);
	} else {
		snprintf(error, errorSize, "no thread");
	}
	if (!G->threaded || G->failed) {
		gpuDestroy(G);
		return NULL;
	}
	return G;
}

// A fence let go: only waiting for it does that
static void fenceDrop(GfxDevice* device, void* fence) {
	if (fence) {
		gfxGlWait(device, fence);
	}
}

void gpuDestroy(struct Gpu* G) {
	if (!G) {
		return;
	}
	buildingEnd(G);
	if (G->threaded) {
		pthread_mutex_lock(&G->lock);
		G->quit = true;
		pthread_cond_broadcast(&G->changed);
		pthread_mutex_unlock(&G->lock);
		pthread_join(G->thread, NULL);
	} else if (G->device) {
		end(G);
	}
	for (unsigned i = 0; i < FRAMES + 2; ++i) {
		if (G->pictures[i].wrapped) {
			gfxDestroyTexture(G->show, G->pictures[i].wrapped);
		}
		fenceDrop(G->show, G->pictures[i].drawn);
		fenceDrop(G->show, G->pictures[i].shown);
	}
	if (G->over) {
		gfxDestroyTexture(G->show, G->over);
	}
	if (G->overProgram) {
		gfxDestroyProgram(G->show, G->overProgram);
	}
	if (G->picture) {
		gfxDestroyTexture(G->show, G->picture);
	}
	for (unsigned i = 0; i < JOBS; ++i) {
		struct Job* J = &G->jobs[i];
		free(J->scene.polys);
		free(J->scene.vertices);
		free(J->textures);
		free(J->of);
		free(J->ops);
		free(J->data);
		free(J->read);
	}
	pthread_mutex_destroy(&G->lock);
	pthread_cond_destroy(&G->changed);
	free(G->indices);
	free(G->batches);
	free(G->order);
	free(G->depths);
	free(G->pixels);
	free(G);
}

// Until the drawing has done that many of the jobs
static void waitFor(struct Gpu* G, uint64_t jobs) {
	if (G->threaded) {
		pthread_mutex_lock(&G->lock);
		while (G->done < jobs) {
			pthread_cond_wait(&G->changed, &G->lock);
		}
		pthread_mutex_unlock(&G->lock);
	}
}

// ---- Textures

// A texture's size as the GPU has it, with its mipmaps beside it: whether it has them
static bool textureSize(uint32_t tcw, uint32_t tsp, unsigned* width, unsigned* height) {
	unsigned w = 8u << ((tsp >> 3) & 7), h = 8u << (tsp & 7);
	bool mip = (tcw & 0x80000000) && (((tcw >> 27) & 7) >= 5 || !(tcw & 0x04000000));
	*width = mip ? 2 * w : w;
	*height = mip && w > h ? w : h;
	return mip;
}

// Each level as video RAM stores it, side by side: level 0 at the left, the smaller ones down its right
// (level n at x = w, y = w - (w >> (n - 1))), as pvr.frag finds them
static bool makeFrom(struct Gpu* G, struct DC* dc, struct Texture* T, uint32_t tcw, uint32_t tsp) {
	unsigned w = 8u << ((tsp >> 3) & 7), width, height;
	bool mip = textureSize(tcw, tsp, &width, &height);
	if (!T->texture) {
		T->texture = texMake(G, (int) width, (int) height, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
		if (!T->texture) {
			return false;
		}
	}
	uint32_t* p = texFill(G, T->texture, 0, 0, (int) width, (int) height);
	if (!p) {
		return false;
	}
	if (mip) {
		memset(p, 0, (size_t) width * height * sizeof(*p));
	}
	dcTextureLevel(dc, tcw, tsp, 0, p, width);
	for (unsigned level = 1; mip && (w >> level) >= 1; ++level) {
		dcTextureLevel(dc, tcw, tsp, level, p + (size_t) (w - (w >> (level - 1))) * width + w, width);
	}
	dcTextureSpan(dc, tcw, tsp, &T->first, &T->end);
	T->made = G->render;
	return true;
}

// A key's slot: where its texture is, or an empty one
static uint32_t textureSlot(const struct Gpu* G, uint64_t key) {
	uint32_t at = (uint32_t) ((key * 0x9E3779B97F4A7C15u) >> 50);
	while (G->textureAt[at] && G->textures[G->textureAt[at] - 1].key != key) {
		at = (at + 1) & (TEXTURES_AT - 1);
	}
	return at;
}

// The textures not used for idle renders let go (1: all this one hasn't used)
static void forget(struct Gpu* G, uint32_t idle) {
	uint32_t kept = 0;
	memset(G->textureAt, 0, sizeof(G->textureAt));
	for (uint32_t i = 0; i < G->textureCount; ++i) {
		struct Texture* T = &G->textures[i];
		if (G->render - T->used < idle) {
			G->textures[kept] = *T;
			G->textureAt[textureSlot(G, T->key)] = (uint16_t) ++kept;
		} else {
			G->texels -= T->texels;
			texDrop(G, T->texture);
		}
	}
	G->textureCount = kept;
}

// The texture for a polygon's TCW and TSP: kept, made again if its video RAM was written since, or made.
// NULL without the memory for it.
static struct Tex* textureFor(struct Gpu* G, struct DC* dc, uint32_t tcw, uint32_t tsp) {
	bool stride = (tcw & 0x04000000) && (tcw & 0x02000000) && !(tcw & 0x40000000);
	uint64_t key = tcw | (uint64_t) (tsp & 0x3F) << 32 | (uint64_t) (stride ? PVR(dc, PVR_TEXT_CONTROL) & 31 : 0) << 38;
	uint32_t slot = textureSlot(G, key);
	if (G->textureAt[slot]) {
		struct Texture* T = &G->textures[G->textureAt[slot] - 1];
		if (T->checked != G->render) {
			T->checked = G->render;
			if (dcVramWrittenSince(dc, T->first, T->end, T->made) && !makeFrom(G, dc, T, tcw, tsp)) {
				return NULL;
			}
		}
		T->used = G->render;
		return T->texture;
	}
	unsigned width, height;
	textureSize(tcw, tsp, &width, &height);
	if (G->textureCount == TEXTURES_MOST || G->texels + width * height > TEXELS_MOST) {
		forget(G, TEXTURES_IDLE);
		if (G->textureCount > TEXTURES_MOST / 2 || G->texels + width * height > TEXELS_MOST) {
			forget(G, 1);
		}
		if (G->textureCount == TEXTURES_MOST || G->texels + width * height > TEXELS_MOST) {
			return NULL;
		}
	}
	struct Texture* T = &G->textures[G->textureCount];
	memset(T, 0, sizeof(*T));
	T->key = key;
	if (!makeFrom(G, dc, T, tcw, tsp)) {
		texDrop(G, T->texture);
		return NULL;
	}
	T->used = T->checked = G->render;
	T->texels = width * height;
	G->texels += T->texels;
	++G->textureCount;
	G->textureAt[textureSlot(G, key)] = (uint16_t) G->textureCount;
	return T->texture;
}

// The place in a job's table for a texture's words
static struct TextureOf* textureOf(struct Job* J, uint32_t tsp, uint32_t tcw) {
	tsp &= 0x3F;
	uint32_t at = (tcw * 0x9E3779B1u + tsp * 0x85EBCA6Bu) >> 20;
	while (J->of[at].taken && (J->of[at].tcw != tcw || J->of[at].tsp != tsp)) {
		at = (at + 1) & (TEXTURES_OF - 1);
	}
	return &J->of[at];
}

// The textures a scene still to come may name
static bool texturesLate(struct Gpu* G, struct DC* dc, struct Job* J) {
	if (!J->of && !(J->of = malloc(TEXTURES_OF * sizeof(*J->of)))) {
		return false;
	}
	memset(J->of, 0, TEXTURES_OF * sizeof(*J->of));
	for (uint32_t i = 0; i < dc->late.textureCount; ++i) {
		uint32_t tsp = dc->late.textures[i][0], tcw = dc->late.textures[i][1];
		struct TextureOf* o = textureOf(J, tsp, tcw);
		*o = (struct TextureOf) { tsp & 0x3F, tcw, true, textureFor(G, dc, tcw, tsp) };
	}
	return true;
}

// The textures the job's draws will use, for each polygon by volume, from video RAM. (A scene that comes
// later has the job's table instead: shadeFor().)
static bool texturesFor(struct Gpu* G, struct DC* dc, struct Job* J) {
	const struct HollyScene* S = &J->scene;
	if (S->count > J->textureCapacity) {
		struct Tex** textures = realloc(J->textures, 2 * (size_t) S->count * sizeof(*textures));
		if (!textures) {
			return false;
		}
		J->textures = textures;
		J->textureCapacity = S->count;
	}
	bool stencil = S->first[HOLLY_SCENE_OPAQUE_MODIFIER] < S->first[HOLLY_SCENE_TRANSLUCENT], known = false;
	uint32_t tcw = 0, tsp = 0;
	struct Tex* texture = NULL;
	for (uint32_t i = 0; i < S->count; ++i) {
		const struct HollyScenePoly* P = &S->polys[i];
		if (P->list == HOLLY_SCENE_OPAQUE_MODIFIER || P->list == HOLLY_SCENE_TRANSLUCENT_MODIFIER || !(P->isp & (1u << 25))) {
			continue;
		}
		// (the second volume's is for area 1's draws)
		for (unsigned vol = 0; vol <= (stencil && P->shadow && P->volumes); ++vol) {
			if (!known || P->tcw[vol] != tcw || P->tsp[vol] != tsp) {
				known = true;
				tcw = P->tcw[vol];
				tsp = P->tsp[vol];
				texture = textureFor(G, dc, tcw, tsp);
			}
			J->textures[2 * (size_t) i + vol] = texture;
		}
	}
	return true;
}

// ---- Draws

static uint32_t* moreIndices(struct Gpu* G, uint32_t n) {
	if (G->indexCount + n > G->indexCapacity) {
		uint32_t capacity = G->indexCapacity ? 2 * G->indexCapacity : 16384;
		uint32_t* v = realloc(G->indices, capacity * sizeof(*v));
		if (!v) {
			return NULL;
		}
		G->indices = v;
		G->indexCapacity = capacity;
	}
	uint32_t* v = G->indices + G->indexCount;
	G->indexCount += n;
	return v;
}

// A draw of n indices from first, joined to the last one where it can be
static void batch(struct Gpu* G, uint8_t kind, uint8_t pass, uint8_t reference, uint8_t variant, uint32_t sampling, GfxTexture* texture,
                  const int scissor[4], const struct GfxState* state, uint32_t first, uint32_t n) {
	if (G->batchCount) {
		struct Batch* B = &G->batches[G->batchCount - 1];
		if (B->kind == kind && B->pass == pass && B->reference == reference && B->variant == variant && B->sampling == sampling && B->texture == texture &&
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
// them; and a side of the tiles on the render's own edge leaves nothing out. At 1x the next pixel's
// centre is half a pixel past the edge itself, so there a sixteenth inside it does, for the GPU's
// rounding of the corners.
struct Inside {
	float left, top, right, bottom;
};
static inline struct Inside insideOf(const uint8_t* tiles, const struct HollyScene* S, int scale) {
	float margin = scale == 1 ? 0.0625f : 0.5f;
	struct Inside I = { tiles[0] ? (float) (tiles[0] * 32) : -INFINITY, tiles[1] ? (float) (tiles[1] * 32) : -INFINITY,
	                    (float) ((tiles[2] + 1) * 32), (float) ((tiles[3] + 1) * 32) };
	I.right = I.right >= (float) S->width ? INFINITY : I.right - margin;
	I.bottom = I.bottom >= (float) S->height ? INFINITY : I.bottom - margin;
	return I;
}
static inline bool insideAt(const struct Inside* I, float x, float y) {
	return x >= I->left && x <= I->right && y >= I->top && y <= I->bottom;
}
static bool insideTiles(const struct HollyScenePoly* P, const struct HollyScene* S, int scale) {
	uint32_t right = scale == 1 ? HOLLY_SCENE_OUT_RIGHT_FAR : HOLLY_SCENE_OUT_RIGHT, below = scale == 1 ? HOLLY_SCENE_OUT_BELOW_FAR : HOLLY_SCENE_OUT_BELOW;
	return !(P->out & HOLLY_SCENE_OUT_BEFORE) && (!(P->out & right) || (P->tiles[2] + 1u) * 32 >= S->width) &&
	       (!(P->out & below) || (P->tiles[3] + 1u) * 32 >= S->height);
}

// A polygon's tiles as a scissor, in the target's pixels

static void tilesOf(const uint8_t* tiles, int scale, int scissor[4]) {
	scissor[0] = tiles[0] * 32 * scale;
	scissor[1] = tiles[1] * 32 * scale;
	scissor[2] = (tiles[2] - tiles[0] + 1) * 32 * scale;
	scissor[3] = (tiles[3] - tiles[1] + 1) * 32 * scale;
}

// A polygon's corners: three, or a quad's six (ABC and ACD)
static uint32_t corners(struct Gpu* G, const struct HollyScenePoly* P) {
	uint32_t first = G->indexCount, *v = moreIndices(G, P->corners == 4 ? 6 : 3);
	if (!v) {
		return UINT32_MAX;
	}
	v[0] = P->at[0];
	v[1] = P->at[1];
	v[2] = P->at[2];
	if (P->corners == 4) {
		v[3] = P->at[0];
		v[4] = P->at[2];
		v[5] = P->at[3];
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

// The passes of translucent polygons that the hardware sorts, pixel by pixel. Where a pixel lets nothing
// through from behind, an alpha of 1 or a blend that takes only the source, only the nearest such counts
// and the depth buffer finds it: those pixels first, with their depth (PASS_SOLID), then the others in
// front of them (PASS_SHEER) in the polygons' order.
enum { PASS_SOLID = 2, PASS_SHEER = 3, PASS_WHOLE = 4 };  // (PASS_WHOLE: a polygon all of such pixels)
// The TSP instruction's blend, source factor and destination factor
enum { SHOWN_ALONE = 1 << 3 | 0, BY_ALPHA = 4 << 3 | 5 };

// The draw's specialization (pvr.frag's SPEC_TSP, SPEC_TCW and SPEC_MORE) for a polygon's words, flags
// and pass, kept for its program once that is built for it: until then the draw takes the general
// program, which shades the same, while the driver builds the special one beside the emulation.
// sampling: 0, or 1, 2 for a filter other than point sampling and the TSP's clamp and flip bits, for the
// GPU's sampler to go by; variant: changed where one program does for two.
static void specialize(struct Gpu* G, struct GfxState* state, uint8_t* variantAt, uint32_t isp, uint32_t tsp, uint32_t tcw, uint32_t flags,
                       unsigned pass, uint32_t* sampling) {
	uint8_t variant = *variantAt;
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
		// the wrapping and the filter, where the GPU's sampler does them (drawPass()),
		*sampling = 1u | (variant & 2u) | (words & 0x00078000u);
		words &= ~0x00078000u;
		variant |= 2;
	} else if (G->fastShading && mip) {
		// the wrapping with mipmaps, which Fast shading takes from the polygon's words,
		words &= ~0x00078000u;
	}
	// all of the texture control word but whether there are mipmaps, and the flags that count only in area
	// 1 (F_SHADOW and F_VOLUMES) or only for a depth the fragment program writes (F_BACKGROUND)
	flags &= (pass == 1 ? F_SHADOW | F_VOLUMES : 0u) | F_PUNCH_THROUGH | (G->linearDepth ? 0u : F_BACKGROUND);
	state->specs[0] = words;
	state->specs[1] = mip || *sampling ? 0x80000000u : 0;
	state->specs[2] = 1u | (textured && (isp & (1u << 24)) ? 2u : 0) | flags << 4 | (pass == 1 ? 0x100u : 0) | (textured && G->fastFiltering ? 0x200u : 0) |
	                  (pass == PASS_SOLID || pass == PASS_SHEER ? (pass - 1) << 10 : 0);
	struct GfxLayout const layout = targetLayout(G);
	GfxProgram* program = G->fastShading ? G->fastPolygons[variant] : G->polygons[variant];
	bool ready = gfxPrepared(G->device, program, state, &layout);
	if (!ready && built(G, G->fastShading, variant, state->specs)) {
		gfxPrepare(G->device, program, state, &layout);
		ready = gfxPrepared(G->device, program, state, &layout);
	}
	if (!ready) {
		state->specs[0] = state->specs[1] = state->specs[2] = 0;
		*sampling = 0;
		return;
	}
	*variantAt = variant;
}

// The draw state of a polygon's words into G->shade
static void shadeFor(struct Gpu* G, const struct HollyScenePoly* P, unsigned pass, bool stencil, bool preSort, uint32_t flags) {
	unsigned list = P->list, vol = pass == 1 && P->volumes;
	uint32_t isp = P->isp, tsp = P->tsp[vol];
	struct GfxState state = G->base;
	bool translucent = list == HOLLY_SCENE_TRANSLUCENT;
	state.depthCompare = list == HOLLY_SCENE_BACKGROUND ? GFX_ALWAYS : list == HOLLY_SCENE_PUNCH_THROUGH ? GFX_GREATER_EQUAL
	                     : translucent && !preSort ? GFX_GREATER_EQUAL : (uint8_t) (isp >> 29);
	state.depthWrite = list == HOLLY_SCENE_BACKGROUND || (!(isp & (1u << 26)) && !(translucent && !preSort));
	uint8_t reference = 0;
	if (pass == PASS_SOLID || pass == PASS_WHOLE) {
		state.depthWrite = true;
	} else if (translucent) {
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
	const struct Tex* kept = NULL;
	if (isp & (1u << 25)) {
		if (G->job->late) {
			const struct TextureOf* o = textureOf(G->job, tsp, P->tcw[vol]);
			kept = o->tex;
			if (!o->taken) {
				__atomic_store_n(&G->missed, true, __ATOMIC_RELAXED);
			}
		} else {
			kept = G->job->textures[2 * (size_t) (P - G->job->scene.polys) + vol];
		}
	}
	GfxTexture* texture = kept && kept->gfx ? kept->gfx : G->blank;
	uint8_t variant = variantOf(isp, tsp, P->tcw[vol]);
	if (G->fogZero && ((tsp >> 22) & 3) == 0) {
		variant &= (uint8_t) ~4u;
	}
	// (one that takes from the secondary buffer and draws into it too would need a copy of it: no game is known
	// to, and it's drawn as if it only drew into it)
	bool toSecondary = tsp & (1u << 24), fromSecondary = !toSecondary && (tsp & (1u << 25));
	G->secondaryUsed |= toSecondary || fromSecondary;
	uint32_t sampling = 0;
	if (!fromSecondary) {
		specialize(G, &state, &variant, isp, tsp, P->tcw[vol], flags, pass, &sampling);
	}
	G->shade = (struct Shade) { true, P->list, P->shadow, P->volumes, (uint8_t) pass, reference, variant, toSecondary ? DRAW_TO_SECONDARY : fromSecondary ? DRAW_FROM_SECONDARY : DRAW_POLYGONS, isp, tsp, P->tcw[vol], sampling, texture, state };
}

static void polygon(struct Gpu* G, const struct HollyScene* S, const struct HollyScenePoly* P, unsigned pass, bool stencil, bool preSort,
                    int scale) {
	unsigned list = P->list, vol = pass == 1 && P->volumes;
	uint32_t flags = (list == HOLLY_SCENE_PUNCH_THROUGH ? F_PUNCH_THROUGH : 0) | (P->shadow ? F_SHADOW : 0) | (P->volumes ? F_VOLUMES : 0) |
	                 (list == HOLLY_SCENE_BACKGROUND ? F_BACKGROUND : 0);
	const struct Shade* H = &G->shade;
	bool same = H->valid && H->isp == P->isp && H->tsp == P->tsp[vol] && H->tcw == P->tcw[vol] && H->list == list && H->shadow == P->shadow &&
	            H->volumes == P->volumes && H->pass == pass;
	if (!same) {
		shadeFor(G, P, pass, stencil, preSort, flags);
	}
	int scissor[4];
	if (insideTiles(P, S, scale)) {
		memcpy(scissor, G->whole, sizeof(scissor));
	} else {
		tilesOf(P->tiles, scale, scissor);
	}
	uint32_t first = corners(G, P);
	if (first != UINT32_MAX) {
		// (the last draw is the last polygon's, so with the same words only the scissor can part them)
		struct Batch* B = same && G->batchCount ? &G->batches[G->batchCount - 1] : NULL;
		if (B && B->first + B->count == first && !memcmp(B->scissor, scissor, sizeof(scissor))) {
			B->count += G->indexCount - first;
			return;
		}
		batch(G, H->kind, (uint8_t) pass, H->reference, H->variant, H->sampling, H->texture, scissor, &H->state, first, G->indexCount - first);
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
	struct GfxState inside = G->base, fill = G->base;
	fill.depthTest = false;
	inside.depthCompare = GFX_GREATER_EQUAL;
	inside.noWrite = GFX_NO_RED | GFX_NO_GREEN | GFX_NO_BLUE | GFX_NO_ALPHA;
	inside.stencil = true;
	inside.stencilCompare = GFX_ALWAYS;
	inside.stencilPass = GFX_INVERT;
	uint8_t bits = 0;
	for (unsigned plane = 0; plane < V->planes; ++plane) {
		inside.stencilWrite = planeBits[plane];
		bits |= planeBits[plane];
		uint32_t start = G->indexCount;
		for (unsigned i = 0; i < V->count; ++i) {
			for (uint32_t p = V->volumes[i].first; V->volumes[i].plane == plane && p < V->volumes[i].end; ++p) {
				if (corners(G, &S->polys[p]) == UINT32_MAX) {
					return;
				}
			}
		}
		batch(G, DRAW_VOLUMES, 0, 0, 0, 0, NULL, scissor ? scissor : G->whole, &inside, start, G->indexCount - start);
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
		// the triangle over the whole render that run() puts after the scene's corners: with the volumes'
		// own program, since a change of program costs the driver more than the triangle
		uint32_t start = G->indexCount, *at = moreIndices(G, 3);
		if (at) {
			at[0] = S->vertexCount;
			at[1] = S->vertexCount + 1;
			at[2] = S->vertexCount + 2;
			batch(G, DRAW_VOLUMES, 0, V->instruction == 1 ? S_AREA : 0, 0, 0, NULL, area, &fill, start, 3);
		}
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
			float x = S->vertices[P->at[c]].x, y = S->vertices[P->at[c]].y;
			V.left = x >= V.left ? V.left : x;
			V.top = y >= V.top ? V.top : y;
			V.right = x <= V.right ? V.right : x;
			V.bottom = y <= V.bottom ? V.bottom : y;
			number &= x == x && y == y;
		}
		unsigned instruction = P->isp >> 29;
		if (instruction != 1 && instruction != 2) {
			continue;
		}
		V.end = i + 1;
		// its corners' box as a polygon: does its tiles' scissor leave any of it out?
		struct Inside box = insideOf(V.tiles, S, scale);
		bool whole = number && insideAt(&box, V.left, V.top) && insideAt(&box, V.right, V.bottom);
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

// Which pixels a sorted translucent polygon may have, as pvr.frag works their alpha out: those that let
// nothing through (PART_SOLID), and the others (PART_SHEER). One that is all at one depth, as flat
// pictures are, stays whole: the order of the polygons is exact for it, and of those at the same depth
// the one that came first is behind, which the depth buffer couldn't tell.
enum { PART_SOLID = 1, PART_SHEER = 2 };
static unsigned partsOf(const struct HollyScene* S, const struct HollyScenePoly* P) {
	uint32_t tsp = P->tsp[0], blend = tsp >> 26;
	if (tsp & (3u << 24)) {
		return PART_SHEER;  // (into or from the secondary buffer: nothing behind it is hidden)
	}
	bool flat = true;
	for (unsigned k = 1; k < P->corners; ++k) {
		flat = flat && S->vertices[P->at[k]].z == S->vertices[P->at[0]].z;
	}
	if (flat) {
		return PART_SHEER;
	}
	if (blend != BY_ALPHA) {
		return blend == SHOWN_ALONE ? PART_SOLID : PART_SHEER;
	}
	if (((tsp >> 22) & 3) == 3 || (tsp & (1u << 21))) {
		return PART_SOLID | PART_SHEER;  // (the fog's alpha, or a clamped one)
	}
	bool textured = P->isp & (1u << 25);
	unsigned format = (P->tcw[0] >> 27) & 7, instruction = (tsp >> 6) & 3;
	// the texture's: 1 where it isn't used or its format has none, unless tri-linear filtering scales it
	bool full = !textured || instruction == 2 || (tsp & (1u << 19)) || ((format == 1 || format == 3) && ((tsp >> 13) & 3) < 2);
	if ((!textured || instruction >= 2) && (tsp & (1u << 20))) {
		uint32_t least = 255, most = 0;
		for (unsigned k = 0; k < P->corners; ++k) {
			uint32_t alpha = S->vertices[P->at[k]].colours[0] >> 24;
			least = alpha < least ? alpha : least;
			most = alpha > most ? alpha : most;
		}
		if (most < 250) {
			return PART_SHEER;  // (well under, for what the interpolation rounds)
		}
		full = full && least == 255;
	}
	return full ? PART_SOLID : PART_SOLID | PART_SHEER;
}

// The scene's draws, in order: indices into G->indices and draws into G->batches
static void draws(struct Gpu* G, const struct HollyScene* S, int scale) {
	const uint32_t* first = S->first;
	bool stencil = first[HOLLY_SCENE_OPAQUE_MODIFIER] < first[HOLLY_SCENE_TRANSLUCENT];
	G->indexCount = G->batchCount = 0;
	G->secondaryUsed = false;
	G->shade.valid = false;
	G->whole[0] = G->whole[1] = 0;
	G->whole[2] = (int) S->width * scale;
	G->whole[3] = (int) S->height * scale;
	for (uint32_t i = first[HOLLY_SCENE_BACKGROUND]; i < first[HOLLY_SCENE_OPAQUE_MODIFIER]; ++i) {
		polygon(G, S, &S->polys[i], 0, stencil, S->preSort, scale);
	}
	if (stencil) {
		volumes(G, S, scale);
		for (uint32_t i = first[HOLLY_SCENE_BACKGROUND]; i < first[HOLLY_SCENE_OPAQUE_MODIFIER]; ++i) {
			if (S->polys[i].shadow) {
				polygon(G, S, &S->polys[i], 1, stencil, S->preSort, scale);
			}
		}
	}
	uint32_t n = first[HOLLY_SCENE_TRANSLUCENT_MODIFIER] - first[HOLLY_SCENE_TRANSLUCENT];
	if (S->preSort || n < 2) {
		for (uint32_t i = first[HOLLY_SCENE_TRANSLUCENT]; i < first[HOLLY_SCENE_TRANSLUCENT_MODIFIER]; ++i) {
			polygon(G, S, &S->polys[i], 0, false, S->preSort, scale);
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
			z += S->vertices[P->at[c]].z;
		}
		G->depths[i] = z / P->corners;
	}
	uint32_t left = 0;
	for (uint32_t i = 0; i < n; ++i) {
		const struct HollyScenePoly* P = &S->polys[first[HOLLY_SCENE_TRANSLUCENT] + i];
		unsigned parts = partsOf(S, P);
		if (parts & PART_SOLID) {
			polygon(G, S, P, parts & PART_SHEER ? PASS_SOLID : PASS_WHOLE, false, false, scale);
		}
		if (parts & PART_SHEER) {
			G->order[left++] = i;
		}
	}
	sortDepths = G->depths;
	qsort(G->order, left, sizeof(*G->order), byDepth);
	for (uint32_t i = 0; i < left; ++i) {
		const struct HollyScenePoly* P = &S->polys[first[HOLLY_SCENE_TRANSLUCENT] + G->order[i]];
		polygon(G, S, P, partsOf(S, P) & PART_SOLID ? PASS_SHEER : 0, false, false, scale);
	}
}

// ---- Renders

// A picture no frame has and that isn't held, of a size: one that has it already if there is one
static struct Picture* pictureFor(struct Gpu* G, int width, int height) {
	struct Picture* P = NULL;
	for (unsigned i = 0; i < FRAMES + 2; ++i) {
		struct Picture* N = &G->pictures[i];
		bool taken = N == G->held;
		for (unsigned f = 0; f < FRAMES; ++f) {
			taken |= N == G->frames[f].picture;
		}
		if (!taken && (!P || (N->texture && N->width == width && N->height == height))) {
			P = N;
		}
	}
	if (P->texture && (P->width != width || P->height != height)) {
		texDrop(G, P->texture);
		P->texture = NULL;
		if (P->wrapped) {
			gfxDestroyTexture(G->show, P->wrapped);
			P->wrapped = NULL;
		}
	}
	if (!P->texture) {
		P->texture = texMake(G, width, height, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
		P->width = width;
		P->height = height;
	}
	return P->texture ? P : NULL;
}

// The target for a render of the frame buffer at address, width by height: the one kept for it, or the
// one shown longest ago
static struct Frame* frameFor(struct Gpu* G, uint32_t address, int width, int height) {
	struct Frame* F = NULL;
	for (unsigned i = 0; i < FRAMES && !F; ++i) {
		F = G->frames[i].picture && G->frames[i].address == address ? &G->frames[i] : NULL;
	}
	for (unsigned i = 0; i < FRAMES && !F; ++i) {
		F = !G->frames[i].picture ? &G->frames[i] : NULL;
	}
	if (!F) {
		F = &G->frames[0];
		for (unsigned i = 1; i < FRAMES; ++i) {
			F = G->frames[i].used < F->used ? &G->frames[i] : F;
		}
	}
	if (!F->picture || F->picture == G->held || F->picture->width != width || F->picture->height != height) {
		F->picture = NULL;
		F->picture = pictureFor(G, width, height);
	}
	F->address = address;
	F->used = ++G->frameClock;
	return F->picture ? F : NULL;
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
	G->wantFiltering = fast;
}

void gpuSetFastShading(struct Gpu* G, bool fast) {
	G->wantShading = fast;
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

// The secondary accumulation buffer for a scene that uses it, empty. (The console's keeps what it had, tile to
// tile, but a game draws into it before it takes from it.) False without the memory for it.
static bool secondaryFor(struct Gpu* G, int width, int height) {
	GfxDevice* D = G->device;
	if (!G->secondary || G->secondaryWidth < width || G->secondaryHeight < height) {
		if (G->secondary) {
			gfxDestroyTexture(D, G->secondary);
		}
		G->secondaryWidth = width > G->secondaryWidth ? width : G->secondaryWidth;
		G->secondaryHeight = height > G->secondaryHeight ? height : G->secondaryHeight;
		G->secondary = makeTexture(G, G->secondaryWidth, G->secondaryHeight, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
	}
	if (G->secondary) {
		gfxClearTexture(D, G->secondary, (float[4]) { 0, 0, 0, 0 });
	}
	return G->secondary != NULL;
}

// The job's pass: G's vertices and draws into its target. With the secondary accumulation buffer it's in several,
// a new one wherever the draws go over to the other buffer.
static void drawPass(struct Gpu* G, const struct Job* J, int width, int height, GfxRef vertices, GfxRef indices, GfxRef uniforms) {
	GfxDevice* D = G->device;
	const struct HollyScene* S = &J->scene;
	bool background = S->first[HOLLY_SCENE_OPAQUE] > S->first[HOLLY_SCENE_BACKGROUND];
	bool secondary = G->secondaryUsed && secondaryFor(G, width, height), inSecondary = false;
	gfxBeginPass(D, &(struct GfxPass) {
		.colors = { { J->target->gfx, GFX_CLEAR, false, { 0, 0, 0, 0 } } },
		.depth = { J->depth->gfx, GFX_CLEAR, !secondary, { background ? (G->linearDepth || G->floatDepth ? linearDepthOf(S->backgroundDepth) : depthOf(S->backgroundDepth)) : 0, 0, 0, 0 } },
		.area = { 0, 0, width, height },
	});
	gfxViewport(D, 0, 0, (float) width, (float) height);
	// the ISP samples a pixel at its corner or its centre (HALF_OFFSET bit 0), the TSP at its own (bit 1)
	uint32_t half = J->registers.misc[3];
	float shift = half & 1 ? 0 : 0.5f, tsp = (float) ((int) ((half >> 1) & 1) - (int) (half & 1)) * 0.5f * (float) J->scale;
	struct Constants k = { { 2.0f / (float) S->width, 2.0f / (float) S->height, shift, shift }, 0, S->backgroundDepth, tsp, G->floatDepth };
	// (they change only with the pass, and are sent only then: the GL device streams them again for
	// each draw they are sent for)
	bool sent = false;
	// every draw's corners and their order, and the scissor set last
	gfxBindVertices(D, vertices);
	gfxBindIndices(D, indices, true);
	int scissor[4] = { -1, -1, -1, -1 };
	for (uint32_t i = 0; i < G->batchCount; ++i) {
		const struct Batch* B = &G->batches[i];
		int x0 = B->scissor[0] < width ? B->scissor[0] : width, y0 = B->scissor[1] < height ? B->scissor[1] : height;
		int x1 = B->scissor[0] + B->scissor[2], y1 = B->scissor[1] + B->scissor[3];
		x1 = x1 < width ? x1 : width;
		y1 = y1 < height ? y1 : height;
		if (x1 <= x0 || y1 <= y0) {
			continue;
		}
		if (secondary && (B->kind == DRAW_TO_SECONDARY) != inSecondary) {
			inSecondary = !inSecondary;
			gfxEndPass(D);
			gfxBeginPass(D, &(struct GfxPass) {
				.colors = { { inSecondary ? G->secondary : J->target->gfx, GFX_LOAD, false, { 0, 0, 0, 0 } } },
				.depth = { J->depth->gfx, GFX_LOAD, false, { 0, 0, 0, 0 } },
				.area = { 0, 0, width, height },
			});
			gfxViewport(D, 0, 0, (float) width, (float) height);
			gfxBindVertices(D, vertices);
			gfxBindIndices(D, indices, true);
			scissor[0] = -1;
			sent = false;
		}
		int const to[4] = { x0, y0, x1 - x0, y1 - y0 };
		if (memcmp(scissor, to, sizeof(scissor))) {
			memcpy(scissor, to, sizeof(scissor));
			gfxScissor(D, to[0], to[1], to[2], to[3]);
		}
		if (B->state.stencil) {
			gfxStencilReference(D, B->reference);
		}
		gfxUse(D, B->kind == DRAW_VOLUMES ? G->volumes : B->kind == DRAW_FROM_SECONDARY ? G->fromSecondary : (G->fastShading ? G->fastPolygons : G->polygons)[B->variant], &B->state);
		if (!sent || k.pass != B->pass) {
			k.pass = B->pass;
			gfxConstants(D, &k, sizeof(k));
			sent = true;
		}
		if (B->kind == DRAW_FROM_SECONDARY) {
			gfxBindTexture(D, 0, secondary ? G->secondary : G->blank, (struct GfxSampler) { 0 });
		} else if (B->kind != DRAW_VOLUMES) {
			struct GfxSampler sampler = { G->fastFiltering || G->fastShading ? GFX_LINEAR : GFX_NEAREST, GFX_CLAMP, GFX_CLAMP };
			if (B->sampling) {
				// Fast shading's specialized programs sample a texture without mipmaps through the GPU's own
				// wrapping (pvr.frag's fastFiltered()): its clamp and flip bits, and its filter
				uint32_t tsp = B->sampling;
				sampler.filter = B->sampling & 2 ? GFX_LINEAR : GFX_NEAREST;
				sampler.wrapU = tsp & (1u << 16) ? GFX_CLAMP : tsp & (1u << 18) ? GFX_MIRROR : GFX_REPEAT;
				sampler.wrapV = tsp & (1u << 15) ? GFX_CLAMP : tsp & (1u << 17) ? GFX_MIRROR : GFX_REPEAT;
			}
			gfxBindTexture(D, 0, B->texture, sampler);
			gfxBindTexture(D, 1, G->palette->gfx, (struct GfxSampler) { 0 });
			gfxBindBuffer(D, 2, uniforms, sizeof(struct Registers));
		}
		gfxDrawIndexed(D, (int) B->count, (int) B->first, 0);
	}
	gfxEndPass(D);
}

// A texture's pixels into the job's read
static void readBack(struct Gpu* G, struct Job* J, GfxTexture* from, int width, int height) {
	GfxDevice* D = G->device;
	size_t bytes = (size_t) width * height * 4;
	if (!G->readback || G->readbackSize < bytes) {
		if (G->readback) {
			gfxDestroyReadback(D, G->readback);
		}
		G->readback = gfxCreateReadback(D, bytes);
		G->readbackSize = G->readback ? bytes : 0;
	}
	if (G->readback) {
		gfxReadTexture(D, G->readback, from, 0, 0, width, height);
		const uint8_t* rgba = gfxReadbackWait(D, G->readback);
		for (size_t i = 0; rgba && i < (size_t) width * height; ++i) {
			J->read[i] = (uint32_t) rgba[4 * i + 3] << 24 | (uint32_t) rgba[4 * i] << 16 | (uint32_t) rgba[4 * i + 1] << 8 | rgba[4 * i + 2];
		}
		J->readOk = rgba != NULL;
	}
}

// The target's pixels at the console's own size into the job's read: a larger one's are the middle one of each
// square, taken on the GPU, as reading them all takes long
static void fetchBack(struct Gpu* G, struct Job* J) {
	int width = J->fetchWidth, height = J->fetchHeight, from[4] = { 0, 0, width * J->fetchScale, height * J->fetchScale };
	if (J->fetchScale == 1) {
		readBack(G, J, J->target->gfx, width, height);
		return;
	}
	GfxDevice* D = G->device;
	if (!G->small || G->smallWidth != width || G->smallHeight != height) {
		if (G->small) {
			gfxDestroyTexture(D, G->small);
		}
		G->small = makeTexture(G, width, height, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
		G->smallWidth = width;
		G->smallHeight = height;
	}
	if (G->small) {
		gfxBlitTexture(D, G->small, (int[4]) { 0, 0, width, height }, J->target->gfx, from, GFX_NEAREST);
		readBack(G, J, G->small, width, height);
	}
}

// The job's pass, and a render to a texture read back
static void drawJob(struct Gpu* G, struct Job* J) {
	GfxDevice* D = G->device;
	const struct HollyScene* S = &J->scene;
	int scale = J->scale, width = (int) S->width * scale, height = (int) S->height * scale;
	// what the draws read, made and sent before the pass: the vertices and the registers
	draws(G, S, scale);
	GfxRef vertices = { 0 }, indices = { 0 }, uniforms = { 0 };
	struct HollySceneVertex* v = G->indexCount ? gfxStream(D, (S->vertexCount + 3) * sizeof(*S->vertices), 16, &vertices) : NULL;
	void* at = G->indexCount ? gfxStream(D, G->indexCount * sizeof(*G->indices), 16, &indices) : NULL;
	struct Registers* R = gfxStream(D, sizeof(struct Registers), 256, &uniforms);
	bool made = J->target && J->target->gfx && J->depth && J->depth->gfx && R && ((v && at) || !G->indexCount);
	if (v && at) {
		memcpy(v, S->vertices, S->vertexCount * sizeof(*S->vertices));
		// (volumeGroup()'s fill)
		float x = (float) S->width, y = (float) S->height;
		v[S->vertexCount] = (struct HollySceneVertex) { .x = -x, .y = -y, .z = 1 };
		v[S->vertexCount + 1] = (struct HollySceneVertex) { .x = 5 * x, .y = -y, .z = 1 };
		v[S->vertexCount + 2] = (struct HollySceneVertex) { .x = -x, .y = 5 * y, .z = 1 };
		memcpy(at, G->indices, G->indexCount * sizeof(*G->indices));
	}
	if (R) {
		*R = J->registers;
	}
	if (made) {
		drawPass(G, J, width, height, vertices, indices, uniforms);
	}
	if (made && J->toTexture) {
		readBack(G, J, J->target->gfx, width, height);
	}
}

// The job's work on the device: its textures made and filled, the pass drawn, a render to a texture read
// back, and the textures let go
static void run(struct Gpu* G, struct Job* J) {
	GfxDevice* D = G->device;
	G->job = J;
	G->fogZero = J->fogZero;
	G->clampNone = J->clampNone;
	G->fastFiltering = J->fastFiltering;
	G->fastShading = J->fastShading;
	J->readOk = false;
	if (J->wait) {
		// (the frame drawn into may still be being shown)
		gfxGlWait(D, J->wait);
		J->wait = NULL;
	}
	for (uint32_t i = 0; i < J->opCount; ++i) {
		const struct Op* o = &J->ops[i];
		if (o->kind == OP_MAKE) {
			o->tex->gfx = makeTexture(G, o->width, o->height, (enum GfxFormat) o->format, o->usage);
		} else if (o->kind == OP_FILL && o->tex->gfx) {
			gfxUploadTexture(D, o->tex->gfx, o->x, o->y, o->width, o->height, J->data + o->offset, 0);
		}
	}
	if (J->late) {
		// (its textures needn't wait for it)
		pthread_mutex_lock(&G->lock);
		while (!J->ready) {
			pthread_cond_wait(&G->changed, &G->lock);
		}
		pthread_mutex_unlock(&G->lock);
	}
	if (J->fetch) {
		fetchBack(G, J);
	} else {
		drawJob(G, J);
	}
	for (uint32_t i = 0; i < J->opCount; ++i) {
		if (J->ops[i].kind == OP_DROP) {
			texFree(G, J->ops[i].tex);
		}
	}
	J->opCount = 0;
	J->dataCount = 0;
	if (G->threaded) {
		// (nothing else ends the device's turn or sends its work)
		gfxFlush(D);
		if (J->picture) {
			void* fence = gfxGlFence(D);
			pthread_mutex_lock(&G->lock);
			void* old = J->picture->drawn;
			J->picture->drawn = fence;
			pthread_mutex_unlock(&G->lock);
			fenceDrop(D, old);
		}
	}
}

// The tile accelerator's thread has made a job's scene
static void sceneReady(void* user, struct HollyScene* scene) {
	struct Gpu* G = user;
	struct Job* J = (struct Job*) ((char*) scene - offsetof(struct Job, scene));
	pthread_mutex_lock(&G->lock);
	J->ready = true;
	pthread_cond_broadcast(&G->changed);
	pthread_mutex_unlock(&G->lock);
}

static void give(struct Gpu* G, struct Job* J) {
	if (!G->threaded) {
		run(G, J);
		++G->given;
		++G->done;
	} else {
		pthread_mutex_lock(&G->lock);
		++G->given;
		pthread_cond_broadcast(&G->changed);
		pthread_mutex_unlock(&G->lock);
	}
}

static bool readRoom(struct Job* J, size_t count) {
	if (count > J->readCapacity) {
		free(J->read);
		J->read = malloc(count * sizeof(*J->read));
		J->readCapacity = J->read ? count : 0;
	}
	return J->read;
}

// The console is about to read or write a frame that video RAM doesn't have yet: each such one at the
// console's own size, the oldest first (they may share memory). One that something else has written over
// since stays as video RAM has it, as in gpuShow().
void gpuFetch(void* user, struct DC* dc) {
	struct Gpu* G = user;
	bool here[FRAMES];
	for (unsigned i = 0; i < FRAMES; ++i) {
		const struct Frame* F = &G->frames[i];
		here[i] = F->picture && F->end > F->first && dcDrawnHere(dc, F->first, F->end) &&
		          !dcDrawnOverSince(dc, F->first, F->end, F->render);
	}
	for (;;) {
		struct Frame* F = NULL;
		for (unsigned i = 0; i < FRAMES; ++i) {
			if (here[i] && (!F || (int32_t) (G->frames[i].render - F->render) < 0)) {
				F = &G->frames[i];
			}
		}
		if (!F) {
			return;
		}
		here[F - G->frames] = false;
		waitFor(G, G->given);
		struct Job* J = making(G);
		if (!F->picture->texture || !F->picture->texture->gfx || !readRoom(J, (size_t) F->width * F->height)) {
			continue;
		}
		J->fetch = true;
		J->toTexture = J->late = false;
		J->target = F->picture->texture;
		J->picture = NULL;
		J->fetchWidth = (int) F->width;
		J->fetchHeight = (int) F->height;
		J->fetchScale = F->picture->width / (int) F->width;
		give(G, J);
		waitFor(G, G->given);
		if (!J->readOk) {
			continue;
		}
		dcWriteDrawn(dc, J->read, F->width, F->height, F->registers, F->first, F->end);
	}
}

// Where the frame goes in video RAM, for gpuFetch()
static void frameDrawn(struct DC* dc, struct Frame* F) {
	memcpy(F->registers, &PVR(dc, PVR_FB_W_CTRL), sizeof(F->registers));
	uint32_t scaler = PVR(dc, PVR_SCALER_CTL), last = (PVR(dc, PVR_FB_Y_CLIP) >> 16) & 0x3FF;
	uint32_t lines = (uint32_t) (((uint64_t) F->height * 0x400 + F->factor - 1) / F->factor), stride = (PVR(dc, PVR_FB_W_LINESTRIDE) & 0x1FF) * 8;
	lines = scaler & 0x20000 ? (lines + 1) / 2 : lines;
	lines = lines < last + 1 ? lines : last + 1;
	F->first = PVR(dc, (scaler & 0x60000) == 0x60000 ? PVR_FB_W_SOF2 : PVR_FB_W_SOF1) & dc->holly.vramMask;
	F->end = F->first + lines * stride;
	if (F->end > F->first) {
		dcDrawn(dc, F->first, F->end);
	}
}

bool gpuRender(void* user, struct DC* dc) {
	struct Gpu* G = user;
	bool late = dc->late.on;
	if (late) {
		if (__atomic_exchange_n(&G->missed, false, __ATOMIC_RELAXED)) {
			G->early = 600;
		}
		if (!G->threaded || G->early) {
			G->early -= G->early > 0;
			return false;
		}
	}
	unsigned across = late ? dc->late.width : dc->scene.width, down = late ? dc->late.height : dc->scene.height;
	uint32_t sof1 = PVR(dc, PVR_FB_W_SOF1), scaler = PVR(dc, PVR_SCALER_CTL);
	bool toTexture = sof1 & 0x01000000;
	int scale = toTexture ? 1 : G->scale, width = (int) across * scale, height = (int) down * scale;
	if (width <= 0 || height <= 0 || width > gfxCaps(G->show)->maxTextureSize || height > gfxCaps(G->show)->maxTextureSize) {
		return false;
	}
	if (G->given >= JOBS) {
		waitFor(G, G->given - JOBS + 1);
	}
	struct Job* J = making(G);
	G->render = dc->core.renders;
	J->scale = scale;
	J->toTexture = toTexture;
	J->fetch = false;
	J->fastFiltering = G->wantFiltering;
	J->fastShading = G->wantShading;
	// The scene: its polygons are the job's from here, and the machine gets the ones of the job before
	J->late = late;
	J->ready = false;
	if (!late) {
		hollySceneMove(&J->scene, &dc->scene);
	}
	bool textured = late ? texturesLate(G, dc, J) : texturesFor(G, dc, J);
	uint32_t palette[1024];
	dcPalette(dc, palette);
	if (!G->paletteSent || memcmp(palette, G->paletteWords, sizeof(palette))) {
		uint32_t* p = texFill(G, G->palette, 0, 0, 1024, 1);
		G->paletteSent = p != NULL;
		if (p) {
			memcpy(G->paletteWords, palette, sizeof(palette));
			memcpy(p, palette, sizeof(palette));
		}
	}
	// the fog table's coefficient for each of the 2048 places a Z's bits pick (pvr.frag's fogTable()):
	// entry, the one after it and the sixteenth between, worked out here once instead of at each pixel
	uint32_t fog[128];
	J->fogZero = true;
	for (unsigned i = 0; i < 128; ++i) {
		fog[i] = PVR(dc, PVR_FOG_TABLE + 4 * i) & 0xFFFF;
		J->fogZero &= !fog[i];
	}
	if (!G->fogSent || memcmp(fog, G->fogWords, sizeof(fog))) {
		uint32_t* coefficients = texFill(G, G->palette, 0, 1, 1024, 2);
		G->fogSent = coefficients != NULL;
		if (coefficients) {
			memcpy(G->fogWords, fog, sizeof(fog));
			for (unsigned key = 0; key < 2048; ++key) {
				int here = (int) ((fog[key >> 4] >> 8) & 255), next = (int) (fog[key >> 4] & 255), d = (next - here) * (int) (key & 15);
				coefficients[key] = (uint32_t) (here + d / 16) * 0x01010101u;
			}
		}
	}
	J->clampNone = PVR(dc, PVR_FOG_CLAMP_MIN) == 0 && PVR(dc, PVR_FOG_CLAMP_MAX) == 0xFFFFFFFFu;
	registers(dc, &J->registers);
	if (J->fastFiltering) {
		J->registers.misc[3] |= 0x80000000u;
	}
	// the target, and the depth and stencil
	struct Frame* F = NULL;
	if (toTexture) {
		if (!G->copy || G->copyWidth != width || G->copyHeight != height) {
			texDrop(G, G->copy);
			G->copy = texMake(G, width, height, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
			G->copyWidth = width;
			G->copyHeight = height;
		}
		J->target = G->copy;
		readRoom(J, (size_t) width * height);
	} else {
		F = frameFor(G, sof1 & dc->holly.vramMask, width, height);
		J->target = F ? F->picture->texture : NULL;
	}
	if (!G->depth || G->depthWidth < width || G->depthHeight < height) {
		texDrop(G, G->depth);
		G->depthWidth = width > G->depthWidth ? width : G->depthWidth;
		G->depthHeight = height > G->depthHeight ? height : G->depthHeight;
		G->depth = texMake(G, G->depthWidth, G->depthHeight, G->linearDepth || G->floatDepth ? GFX_FORMAT_DEPTH32F_STENCIL : GFX_FORMAT_DEPTH_STENCIL, GFX_TEXTURE_TARGET);
	}
	J->depth = G->depth;
	if (!textured || !J->target || !J->depth || (toTexture && !J->read)) {
		return false;  // (out of memory; the textures' work so far goes with the next job)
	}
	J->picture = F ? F->picture : NULL;
	if (F) {
		J->wait = J->picture->shown;
		J->picture->shown = NULL;
		J->picture->job = G->given + 1;
		F->width = across;
		F->height = down;
		F->across = scaler & 0x10000 ? 2 : 1;
		F->factor = scaler & 0xFFFF ? scaler & 0xFFFF : 0x400;
		F->render = G->render;
		frameDrawn(dc, F);
	}
	if (late) {
		dcSceneInto(dc, &J->scene, sceneReady, G);
	}
	give(G, J);
	if (toTexture) {
		// (into video RAM, as the CPU's renderer writes it, which the console sees at once)
		waitFor(G, G->given);
		if (!J->readOk) {
			return false;
		}
		dcWriteRender(dc, J->read, (unsigned) width, (unsigned) height);
	}
	return true;
}

// ---- The picture

// A picture drawn on the other context: from there once its job is done and its fence passed, with a fence
// for the next job that draws over it
static bool showPicture(struct Gpu* G, struct Picture* P, GfxTexture* target, const int to[4], const int from[4]) {
	GfxDevice* D = G->show;
	waitFor(G, P->job);
	if (!P->texture || !P->texture->gfx) {
		return false;
	}
	fenceDrop(D, P->drawn);
	P->drawn = NULL;
	if (!P->wrapped) {
		P->wrapped = gfxGlWrap(D, gfxGlTexture(P->texture->gfx), P->width, P->height, GFX_FORMAT_RGBA8);
	}
	if (!P->wrapped) {
		return false;
	}
	gfxBlitTexture(D, target, to, P->wrapped, from, GFX_LINEAR);
	fenceDrop(D, P->shown);
	P->shown = gfxGlFence(D);
	return true;
}

// The picture shown now when the output has come to P: the last one it came to, whose drawing has had a
// frame's time, or P itself if there is none or the output's size has changed
static bool showHeld(struct Gpu* G, struct Picture* P, GfxTexture* target, const int to[4], const int from[4]) {
	struct Picture* last = G->held;
	int lastFrom[4];
	bool same = last && !memcmp(G->heldTo, to, sizeof(G->heldTo));
	memcpy(lastFrom, G->heldFrom, sizeof(lastFrom));
	G->held = P;
	memcpy(G->heldFrom, from, sizeof(G->heldFrom));
	memcpy(G->heldTo, to, sizeof(G->heldTo));
	return same ? showPicture(G, last, target, to, lastFrom) : showPicture(G, P, target, to, from);
}

void gpuSetShowLater(struct Gpu* G, bool later) {
	G->showLater = later && G->threaded;
	G->held = G->showLater ? G->held : NULL;
}


bool gpuShow(struct Gpu* G, struct DC* dc, GfxTexture* target) {
	GfxDevice* D = G->show;
	unsigned width, height;
	if (!dcFramebuffer(dc, NULL, &width, &height)) {
		return false;
	}
	int s = G->scale, to[4] = { 0, 0, (int) width * s, (int) height * s };
	// a render of the frame buffer the output reads, unless the CPU wrote into it since: in an interlaced
	// mode either field's, the later one (a game that draws each field on its own has a whole picture in each)
	uint32_t first, first2, end;
	dcFramebufferSpan(dc, 0, &first, &end);
	dcFramebufferSpan(dc, 1, &first2, &end);
	bool interlaced = PVR(dc, PVR_SPG_CONTROL) & 0x10;
	struct Frame* F = NULL;
	for (unsigned i = 0; i < FRAMES; ++i) {
		struct Frame* f = &G->frames[i];
		if (f->picture && (f->address == first || (interlaced && f->address == first2)) &&
		    (!F || (int32_t) (f->render - F->render) > 0)) {
			F = f;
		}
	}
	if (F && !dcBlanked(dc) && !dcFramebufferWrittenSince(dc, F->render)) {
		// the frame buffer's pixels from the render's: halved across, and a line every factor over 0x400
		int from[4] = { 0, 0, (int) (width * F->across) * s, (int) ((uint64_t) height * F->factor / 0x400) * s };
		from[2] = from[2] < F->picture->width ? from[2] : F->picture->width;
		from[3] = from[3] < F->picture->height ? from[3] : F->picture->height;
		F->used = ++G->frameClock;
		if (!G->threaded) {
			gfxBlitTexture(D, target, to, F->picture->texture->gfx, from, GFX_LINEAR);
			return true;
		}
		return (G->showLater ? showHeld : showPicture)(G, F->picture, target, to, from);
	}
	// the frame buffer as it is in video RAM, or the border's colour with the picture blanked
	G->held = NULL;
	uint32_t* p = pixels(G, (size_t) width * height);
	return p && dcFramebuffer(dc, p, &width, &height) && gpuPixels(G, target, p, width, height, width, to);
}

bool gpuPixels(struct Gpu* G, GfxTexture* target, const uint32_t* from, unsigned width, unsigned height, size_t pitch, const int to[4]) {
	GfxDevice* D = G->show;
	if (!width || !height) {
		return false;
	}
	if (!G->picture || G->pictureWidth < (int) width || G->pictureHeight < (int) height) {
		if (G->picture) {
			gfxDestroyTexture(D, G->picture);
		}
		G->pictureWidth = (int) width > G->pictureWidth ? (int) width : G->pictureWidth;
		G->pictureHeight = (int) height > G->pictureHeight ? (int) height : G->pictureHeight;
		G->picture = gfxCreateTexture(D, &(struct GfxTextureInfo) { G->pictureWidth, G->pictureHeight, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED, 1 });
		if (!G->picture) {
			return false;
		}
	}
	// (opaque: the frontend may mind the alpha; and as RGBA, since OpenGL's blit would swap BGRA's red and blue)
	uint32_t* p = malloc((size_t) width * height * sizeof(*p));
	if (!p) {
		return false;
	}
	for (unsigned y = 0; y < height; ++y) {
		for (unsigned x = 0; x < width; ++x) {
			uint32_t c = from[y * pitch + x];
			p[(size_t) y * width + x] = 0xFF000000 | (c & 0xFF) << 16 | (c & 0xFF00) | ((c >> 16) & 0xFF);
		}
	}
	gfxUploadTexture(D, G->picture, 0, 0, (int) width, (int) height, p, 0);
	free(p);
	gfxBlitTexture(D, target, to, G->picture, (int[4]) { 0, 0, (int) width, (int) height }, GFX_NEAREST);
	return true;
}

bool gpuOver(struct Gpu* G, GfxTexture* target, const uint32_t* from, unsigned width, unsigned height, const int to[4]) {
	GfxDevice* D = G->show;
	if (!width || !height) {
		return false;
	}
	if (!G->overProgram) {
		G->overProgram = gfxCreateProgram(D, &(struct GfxProgramInfo) { .vertex = GFX_CODE(over_vert), .fragment = GFX_CODE(over_frag),
		                                                                .bindings = { GFX_BIND_TEXTURE }, .constantBytes = 2 * sizeof(float), .name = "arqDC keyboard" });
	}
	if (!G->over || G->overWidth != (int) width || G->overHeight != (int) height) {
		if (G->over) {
			gfxDestroyTexture(D, G->over);
		}
		G->overWidth = (int) width;
		G->overHeight = (int) height;
		G->over = gfxCreateTexture(D, &(struct GfxTextureInfo) { (int) width, (int) height, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED, 1 });
	}
	if (!G->overProgram || !G->over) {
		return false;
	}
	gfxUploadTexture(D, G->over, 0, 0, (int) width, (int) height, from, 0);
	gfxBeginPass(D, &(struct GfxPass) { .colors[0] = { .texture = target, .load = GFX_LOAD } });
	gfxViewport(D, (float) to[0], (float) to[1], (float) to[2], (float) to[3]);
	gfxScissor(D, to[0], to[1], to[2], to[3]);
	static const struct GfxState state = { .blend = true, .colorSrc = GFX_ONE, .colorDst = GFX_ONE_MINUS_SRC_ALPHA, .alphaSrc = GFX_ZERO, .alphaDst = GFX_ONE };
	gfxUse(D, G->overProgram, &state);
	const float size[2] = { (float) width, (float) height };
	gfxConstants(D, size, sizeof(size));
	gfxBindTexture(D, 0, G->over, (struct GfxSampler) { 0 });
	gfxDraw(D, 3, 0);
	gfxEndPass(D);
	return true;
}
