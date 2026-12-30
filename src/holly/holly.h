/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Holly, the Dreamcast's system chip: its system block (the registers at H'005F6800-H'005F7FFF: the
// interrupt controller, the DMA engines and the G1 and G2 buses' settings), and the PowerVR2 core's
// registers (H'005F8000-H'005F9FFF) with the sync pulse generator (SPG) that times the video, and the
// video RAM. Its state is here; holly.inc is the code, which the machine includes.
//
// The PowerVR2's registers, the tile accelerator and the renderer follow Sega's "Dreamcast/Dev.Box
// System Architecture" manual (segaretro.org has it), and so do the system block's registers and their
// fields (§8.4.1), with KallistiOS's drivers (BSD-3-Clause: dc/asic.h, hardware/asic.c,
// dc/pvr/pvr_regs.h, hardware/video.c, dc/fifo.h, hardware/g2dma.c, dc/maple.h) for how they are used
// and Flycast and MAME read as places to look (docs/notes/flycast.md); docs/OPEN.md says where they
// disagree.

#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The video RAM: 8 MB, a NAOMI's 16 (vramMask)
enum { HOLLY_VRAM_SIZE = 8 << 20, HOLLY_VRAM_MAX = 16 << 20 };

// The tile accelerator's tiles: at most 40 across and 15 down (TA_GLOB_TILE_CLIP), 32 pixels square.
enum { HOLLY_TILES = 40 * 15, HOLLY_TA_FULL = 0xFF };
#define HOLLY_TA_NONE 0xFFFFFFFFu

// The interrupt sources: the status register in bits 8-9 (0 SB_ISTNRM, 1 SB_ISTEXT, 2 SB_ISTERR) and
// the bit in it below, as KallistiOS's asic.h numbers them.
enum {
	HOLLY_INT_RENDER_VIDEO = 0,
	HOLLY_INT_RENDER_ISP = 1,
	HOLLY_INT_RENDER_TSP = 2,
	HOLLY_INT_VBLANK_IN = 3,
	HOLLY_INT_VBLANK_OUT = 4,
	HOLLY_INT_HBLANK_IN = 5,
	HOLLY_INT_YUV = 6,
	HOLLY_INT_OPAQUE = 7,
	HOLLY_INT_OPAQUE_MODIFIER = 8,
	HOLLY_INT_TRANSLUCENT = 9,
	HOLLY_INT_TRANSLUCENT_MODIFIER = 10,
	HOLLY_INT_PVR_DMA = 11,
	HOLLY_INT_MAPLE_DMA = 12,
	HOLLY_INT_MAPLE_VBLANK_OVER = 13,
	HOLLY_INT_GD_DMA = 14,
	HOLLY_INT_AICA_DMA = 15,
	HOLLY_INT_EXT1_DMA = 16,
	HOLLY_INT_EXT2_DMA = 17,
	HOLLY_INT_DEV_DMA = 18,
	HOLLY_INT_CH2_DMA = 19,
	HOLLY_INT_SORT_DMA = 20,
	HOLLY_INT_PUNCH_THROUGH = 21,
	HOLLY_INT_GDROM = 0x100,
	HOLLY_INT_AICA = 0x101,
	HOLLY_INT_MODEM = 0x102,
	HOLLY_INT_EXTERNAL = 0x103,
	// errors (SB_ISTERR): the GD-DMA's start address outside where it may go, and its transfer running
	// out of it
	HOLLY_INT_GD_DMA_ILLEGAL = 0x20C,
	HOLLY_INT_GD_DMA_OVERRUN = 0x20D,
};

// What Holly does at a time of its own: the end of a DMA transfer or of a render.
enum { HOLLY_EVENT_CH2_DMA, HOLLY_EVENT_MAPLE_DMA, HOLLY_EVENT_RENDER, HOLLY_EVENT_PVR_DMA, HOLLY_EVENT_SORT_DMA, HOLLY_EVENT_G2_DMA, HOLLY_EVENT_COUNT = HOLLY_EVENT_G2_DMA + 4 };

struct Holly {
	// The system block's registers, a word each from H'005F6800 (sb[0]) to H'005F7FFF; the PowerVR2's,
	// from H'005F8000 (pvr[0]) to H'005F9FFF, the fog table and the palette among them. What a register
	// does when it is read or written is in holly.inc; the rest just keep what was written.
	uint32_t sb[0x600];
	uint32_t pvr[0x800];

	// The SPG. Clocks here are the CPU's (200 MHz) times 27, so that a line of the video clock (27 MHz,
	// or 13.5 MHz with FB_R_CTRL.vclk_div clear) is a whole number of them. The line that began at
	// lineStart (that clock, times 27) and its number in the field; the field (interlaced, 0 or 1).
	uint64_t lineStart;
	uint32_t line;
	uint8_t field;
	uint64_t fields;  // fields begun since power-on

	// When each of those comes (HOLLY_NEVER for none), and the earliest thing Holly has to do.
	uint64_t eventAt[HOLLY_EVENT_COUNT];
	uint64_t nextEvent;

	// The GD-DMA under way: the length it took from SB_GDLEN at its start (SB_GDSTARD and SB_GDLEND
	// count its progress)
	uint32_t gdLength;

	// The light gun's latch, armed by the machine while a gun has the Maple line and its trigger is
	// pulled on the screen: bit 31 set, the line it sees the beam on in bits 16-25 and the place in the
	// line in bits 0-9, which go into SPG_TRIGGER_POS when that line comes (holly.inc's hollyLine)
	uint32_t gunLatch;

	// The tile accelerator (ta.inc). The list it is taking (TA_LIST_NONE between lists); the words the
	// CPU has written into its FIFO toward the next 32 bytes; a 64-byte parameter's first half while its
	// second comes (taHalf).
	uint8_t taList;
	bool taHalf;
	uint8_t taFill;
	uint32_t taBlock[8];
	// The YUV converter (ta.inc): the macroblock coming in and how many of its bytes have come
	uint16_t yuvFill;
	uint8_t yuvBlock[512];
	uint32_t taParam[16];
	// The global parameters in force: the parameter control word, the ISP/TSP instruction word as it goes
	// into memory, the TSP instruction and texture control words of each volume, the face colours of each
	// volume and the face offset colour (floats' bits: alpha, red, green, blue), a sprite's base and offset
	// colours; what the vertices are (TA_VERTEX_*); the strip's length in triangles; the user clip's mode
	// and its tiles (x and y least, x and y most).
	uint32_t taPcw, taIsp, taTsp[2], taTcw[2];
	uint32_t taFace[2][4], taFaceOffset[4];
	uint32_t taSpriteBase, taSpriteOffset;
	uint8_t taVertexKind, taStripLength, taClipMode;
	uint8_t taClip[4];
	// The strip being taken: its vertices as they go into memory, their x and y, how many; how many of
	// the strip's triangles went before them. A modifier volume's tiles so far (x and y least, most).
	uint32_t taVertex[8][11];
	float taX[8], taY[8];
	uint8_t taCount, taTriangles;
	int8_t taVolume[4];
	// Each tile's object list in the list being taken: where its next entry goes (a 32-bit path offset),
	// the entry written last (HOLLY_TA_NONE before one), the polygon that entry was last for, and how many
	// more entries its block holds (HOLLY_TA_FULL when the lists' memory ran out). The polygons stored
	// since the list began.
	uint32_t taNext[HOLLY_TILES], taPrev[HOLLY_TILES], taSerial[HOLLY_TILES];
	uint8_t taRoom[HOLLY_TILES];
	uint32_t taPolygons;

	// The NAOMI 2's second CLX2 (naomi2 set): its own SB_ISTNRM and normal interrupts' masks (levels 6,
	// 4, 2), and its own video RAM (vramB, as vram is kept; H'06000000 and H'07000000; the DC's, saved
	// with it, so the pointer is put back after a state's taken). The rest of it is the first's: it
	// draws the same lists, the tiles its own region array names (the ones the first's doesn't).
	uint8_t naomi2;
	uint8_t spareB[3];
	uint32_t nrmB, imlB[3];
	uint8_t* vramB;

	// The video RAM, kept as the 64-bit path (H'04000000) sees it: vramMask + 1 bytes of it (8 MB, a
	// NAOMI's 16), which is what's saved. It stays last.
	uint32_t vramMask;
	uint8_t vram[HOLLY_VRAM_MAX];
};

// The renderer's scratch (core.inc), which isn't the machine's state: what a render works with. The
// tile's buffers: depth, the polygon each pixel shows (its tag), the primary and secondary
// accumulation buffers (ARGB), the pixels the tile's lists changed, the modifier volumes' area 1 and
// a volume's inside so far; the translucent layers' sort, the layer drawn last and the one being found;
// the polygons set up for the tile; the screen for the scaler (allocated when it is first needed) and
// how much of it the render drew; how much more the render may read (a region array or object list
// that never ends stops there). The machine frees polys and screen.
struct HollyCorePoly;
struct HollyCore {
	float depth[1024];
	uint32_t tag[1024];
	uint32_t colour[2][1024];
	uint8_t dirty[1024], area[1024], inside[1024];
	float lastZ[1024], layerZ[1024];
	uint32_t lastPoly[1024], layerPoly[1024];
	struct CoreFound* found;  // coreAutoSort()'s rows
	uint32_t foundRoom;
	struct HollyCorePoly* polys;
	uint32_t count, capacity;
	uint32_t* screen;
	unsigned screenWidth, screenHeight;
	uint32_t budget;
	// For the tiles drawn on threads (core-thread.inc), each with a struct HollyCore of its own: watch, whether
	// tied is to be set when a tile isn't on its own (it reads video RAM that the render's tiles write, or
	// shows what the tile before it left); watched, where they write, first and last plus 1, as 32-bit path
	// offsets and as 64-bit ones
	bool watch, tied;
	uint32_t watched[2][2];
	// The NAOMI 2's two region arrays, for this render (holly.inc's hollyRegions()): whether the walks
	// go on into the second CLX2's, and the tiles the first's names (a bit for each, by row), which the
	// second's entries leave alone
	bool second;
	uint64_t namedFirst[64];
	// For a renderer on the GPU, which keeps textures made from video RAM: renders counts the renders
	// begun, and written[] has, for each 4 KB of video RAM (by its 64-bit path offset), the count when it
	// was last written. What was made from video RAM during render n is still good while none of its
	// pages has a count of n or more.
	uint32_t renders;
	uint32_t written[HOLLY_VRAM_MAX >> 12];
};

// A render as a renderer on the GPU takes it (core.inc's hollyScene): the polygons of every tile's
// lists, each once, set up as the CPU's renderer sets them up (those it culls left out), in their
// lists' order. A polygon is a triangle, or a quad drawn as ABC and ACD. Its corners have their place,
// Z (1/w), and each volume's U and V and base and offset colours (ARGB) as the CPU's planes give them
// there; a flat-shaded polygon has vertex C's colours at every corner. tiles is the box of tiles that
// listed it (x and y least, most), which is where it may draw; key is where its parameters are, which
// orders it in its list.
enum {
	HOLLY_SCENE_BACKGROUND, HOLLY_SCENE_OPAQUE, HOLLY_SCENE_PUNCH_THROUGH, HOLLY_SCENE_OPAQUE_MODIFIER,
	HOLLY_SCENE_TRANSLUCENT, HOLLY_SCENE_TRANSLUCENT_MODIFIER, HOLLY_SCENE_LISTS,
};
struct HollyScenePoly {
	uint32_t isp, tsp[2], tcw[2];
	uint8_t list, shadow, volumes, corners;
	uint8_t tiles[4];
	uint32_t key;
	uint32_t out;    // HOLLY_SCENE_OUT_*: where a corner is past its tiles
	uint32_t at[4];  // its corners in the scene's vertices
};
// (left of them or above; right of half a pixel inside their right edge, or of a sixteenth of one inside
// it; below the same of their bottom)
enum { HOLLY_SCENE_OUT_BEFORE = 1, HOLLY_SCENE_OUT_RIGHT = 2, HOLLY_SCENE_OUT_BELOW = 4, HOLLY_SCENE_OUT_RIGHT_FAR = 8, HOLLY_SCENE_OUT_BELOW_FAR = 16 };
// A corner, laid out as gpu.c's vertices: triangles of a strip have the ones they share once. words: its
// polygon's ISP/TSP, volume 0's TSP and TCW, volume 1's, and HOLLY_SCENE_F_* for its list and volumes.
struct HollySceneVertex {
	float x, y, z;
	float uv[4];          // volume 0's U and V, then volume 1's
	uint32_t colours[4];  // volume 0's base and offset colours, then volume 1's
	uint32_t words[6];
};
enum { HOLLY_SCENE_F_PUNCH_THROUGH = 1, HOLLY_SCENE_F_SHADOW = 2, HOLLY_SCENE_F_VOLUMES = 4, HOLLY_SCENE_F_BACKGROUND = 8 };
// The lists' polygons one after another, the background first (a quad over the whole render, there when
// a tile clears the depth): first[] says where each list starts, and first[HOLLY_SCENE_LISTS] where they
// end. backgroundDepth is the depth that clear sets. preSort: the translucent list is drawn as it came,
// else sorted. width and height: the tiles' extent in pixels. seen, seenSize and seenCount are the walk's
// own (a table of the polygons a list has given so far), and order and spare the sort's (sortCapacity
// polygons' worth). strip and stripKey are the last strip's corners made so far (HOLLY_TA_NONE for not yet)
// and which strip that is. The machine frees polys, vertices, seen, order and spare.
struct HollyScene {
	struct HollyScenePoly* polys;
	uint32_t count, capacity;
	struct HollySceneVertex* vertices;
	uint32_t vertexCount, vertexCapacity;
	uint32_t stripKey, strip[8];
	uint32_t first[HOLLY_SCENE_LISTS + 1];
	float backgroundDepth;
	bool preSort;
	unsigned width, height;
	uint32_t* seen;
	uint32_t seenSize, seenCount;
	uint64_t* order;
	struct HollyScenePoly* spare;
	uint32_t sortCapacity;
};

// from's polygons to to, which gives it its own room for the next ones
static inline void hollySceneMove(struct HollyScene* to, struct HollyScene* from) {
	struct HollyScene room = *to;
	*to = (struct HollyScene) { .polys = from->polys, .count = from->count, .capacity = from->capacity, .vertices = from->vertices,
	                            .vertexCount = from->vertexCount, .vertexCapacity = from->vertexCapacity, .backgroundDepth = from->backgroundDepth,
	                            .preSort = from->preSort, .width = from->width, .height = from->height };
	for (unsigned i = 0; i <= HOLLY_SCENE_LISTS; ++i) {
		to->first[i] = from->first[i];
	}
	from->polys = room.polys;
	from->capacity = room.capacity;
	from->vertices = room.vertices;
	from->vertexCapacity = room.vertexCapacity;
	from->count = from->vertexCount = 0;
}

// Where the CPU's side wrote among what may be parameters, for the polygons made ahead of a render: the
// tile accelerator's thread's count of blocks at the write, and the 32-bit path offsets, of the last
// writes; dropped: the count of the last one before those
enum { HOLLY_TA_WRITES = 8 };
struct HollyTaWrites {
	uint64_t at[HOLLY_TA_WRITES], dropped;
	uint32_t low[HOLLY_TA_WRITES], high[HOLLY_TA_WRITES];
	unsigned last;
};

// What the tile accelerator's lists gave, for hollyScene() to take their polygons without walking the
// object lists, when it can tell the walk would find the same. Not the machine's state: the machine keeps
// it beside that and lets it go when a state is loaded or the machine resets.
//
// A run is a list from its first polygon to its end; the last two of each list (TA_LIST_*) are kept,
// for a render of the lists before while the TA takes the next ones. Its polygons are kept in the
// order they were stored, each as the walk finds it: at, its parameters' offset in words (an object
// list entry's bits 0-20); k, the triangle in its strip (0 else); form, 0 a strip's triangle, 1 a
// triangle array's, 2 a quad array's; bits, the entry's bits 21-24 (the skip and the shadow); tiles,
// the box of the tiles whose lists took it (tiles[0] 0xFF for none).
struct HollyTaPoly {
	uint32_t at;
	uint8_t k, form, bits, spare;
	uint8_t tiles[4];
};
// open: being taken. usable: its polygons are as the walk would find them in its lists, which nothing
// has written since (it ended, every polygon's parameters are where the walk would look, and no object
// list set came). selection: FPU_SHAD_SCALE's two volumes when it began. serial: the runs begun before
// it. The 32-bit path offsets it may have written between (low above high for none): low and high its
// tiles' first blocks (from TA_OL_BASE), moreLow and moreHigh the blocks it took from TA_NEXT_OPB, its
// lists being nowhere else; paramLow and paramHigh its parameters. For each tile: where its list starts, how
// many words of it the walk reads (entries and links), whether its end was written.
struct HollyTaRun {
	bool open, usable;
	bool selection;
	unsigned across, down;
	uint32_t serial;
	uint32_t low, high, moreLow, moreHigh, paramLow, paramHigh;
	uint32_t start[HOLLY_TILES], words[HOLLY_TILES];
	uint8_t ended[HOLLY_TILES];
	struct HollyTaPoly* polys;
	uint32_t count, capacity;
	// Its polygons as a scene has them, made ahead of the render from when it ended (core.inc's
	// hollyTaRunMake()): from its second, as a render's first list may take the whole of it, its background
	// then the first. madeOk: none of what they are made from has changed; madeNext, the next of polys to
	// make, and madeAll, that none is left. The PARAM_BASE and FPU_CULL_VAL they are made with, and the tile
	// accelerator's thread's count of blocks before the run (ta-thread.inc).
	bool madeOk, madeAll;
	uint32_t madeBase, madeCull, madeNext;
	uint64_t madeSince;
	struct HollyScene made;
};
// The runs, list l's in run[2 * l] and run[2 * l + 1], newest[l] saying which of them began last; the
// one being taken (-1 for none); low and high take in every usable run's lists, for a write to the
// video RAM to be checked against quickly, and madeLow and madeHigh the parameters of the runs with
// polygons made. ended: the run that ended last, plus 1, until the thread has looked at it. written:
// the CPU's side's writes, for the scene being made; made counts the lists taken as they were made ahead. walk: hollyScene() walks every list; check: it walks those
// it takes from a run as well, and compares. taken and walked count the lists it took
// from a run and walked, checked and differed those it compared and found different, and the first
// that differed is described by diff: its list, the polygons the walk found and the run gave, the first
// that differs.
struct HollyTaRuns {
	struct HollyTaRun run[10];
	uint8_t newest[5];
	uint32_t serial;
	int current;
	uint32_t low, high, madeLow, madeHigh;
	unsigned ended;
	struct HollyTaWrites written;
	uint64_t made;
	bool walk, check;
	uint64_t taken[5], walked[5], checked, differed;
	// (with check, TA_ITP_CURRENT as the thread works it out ahead: compared, and found different)
	uint64_t placed, misplaced;
	uint32_t diff[4];
	// why lists were walked (HOLLY_WHY_*), and why runs were spoiled
	uint64_t why[16];
};
enum {
	HOLLY_WHY_SPOILED, HOLLY_WHY_OPEN, HOLLY_WHY_SELECTION, HOLLY_WHY_BEING_TAKEN, HOLLY_WHY_TILE, HOLLY_WHY_POINTER,
	HOLLY_WHY_UNENDED, HOLLY_WHY_LONG, HOLLY_WHY_UNNAMED,
	HOLLY_WHY_WRITTEN, HOLLY_WHY_LATER, HOLLY_WHY_OWN, HOLLY_WHY_STOPPED, HOLLY_WHY_LAYOUT, HOLLY_WHY_SET, HOLLY_WHY_MEMORY,
};
