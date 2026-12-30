/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The tile accelerator (part of holly.inc): the lists of parameters written to its FIFO at H'10000000,
// 32 bytes at a time, by the CPU or the ch2 DMA. From them it builds what the renderer (core.inc) reads
// in video RAM's 32-bit path: the polygons' ISP/TSP parameters from TA_ISP_BASE up, and each tile's
// object list, blocks of entries from TA_OL_BASE up linked into more blocks from TA_NEXT_OPB_INIT.
// Written from Sega's "Dreamcast/Dev.Box System Architecture" manual (§3.7, the TA registers in
// §8.4.3); docs/OPEN.md 19 has what it leaves open.
//
// A parameter's first word, the parameter control word: bits 29-31 its type (0 end of list, 1 user
// tile clip, 2 object list set, 4 polygon or modifier volume, 5 sprite, 7 vertex), bit 28 the end of a
// strip, bits 24-26 the list (0 opaque, 1 opaque modifier volumes, 2 translucent, 3 translucent modifier
// volumes, 4 punch-through), bit 23 Group_En (bits 18-19, the strip's length, are taken only with it),
// bits 16-17 the user clip (2 inside, 3 outside, else off); in a polygon's: bit 7 the shadow (the
// polygon minds modifier volumes), bit 6 two volumes, bits 4-5 the colour's type (0 packed, 1 floating,
// 2 intensity with the face colour, 3 intensity with the face colour before), bit 3 textured, bit 2 the
// offset colour, bit 1 Gouraud, bit 0 16-bit UVs. Bits 0-3 go into the ISP/TSP instruction word's bits
// 22-25.

enum { TA_LIST_OPAQUE, TA_LIST_OPAQUE_MODIFIER, TA_LIST_TRANSLUCENT, TA_LIST_TRANSLUCENT_MODIFIER, TA_LIST_PUNCH_THROUGH, TA_LIST_NONE = 7 };

// What the vertices are: a polygon's (a strip's), a sprite's four corners, a modifier volume's triangle
enum { TA_VERTEX_POLYGON, TA_VERTEX_SPRITE, TA_VERTEX_VOLUME };

// The tile accelerator's errors (SB_ISTERR): the parameters reached TA_ISP_LIMIT, the object lists
// TA_OL_LIMIT, a parameter other than a vertex came in a strip that hadn't ended
enum { TA_ERROR_ISP_LIMIT = 0x200 | 2, TA_ERROR_OL_LIMIT = 0x200 | 3, TA_ERROR_ILLEGAL = 0x200 | 4 };

static inline float taFloat(uint32_t v) {
	float f;
	memcpy(&f, &v, 4);
	return f;
}

// A word of video RAM by its 32-bit path offset
static inline uint32_t taRead(const struct Holly* H, uint32_t a) {
	uint32_t v;
	memcpy(&v, H->vram + hollyVram32(a & (H->vramMask & ~3u)), 4);
	return v;
}

// A word of the region array (at's bit 31: the NAOMI 2's second CLX2's, in its own video RAM)
static inline uint32_t taRegion(const struct Holly* H, uint32_t at) {
	if (at & 0x80000000) {
		uint32_t v;
		memcpy(&v, H->vramB + hollyVram32(at & (H->vramMask & ~3u)), 4);
		return v;
	}
	return taRead(H, at);
}

// After the region array's last entry: true, and *region the second CLX2's array, when this render
// takes it (C->second); that array is where the first's is, in its own video RAM
static inline bool taRegionMore(const struct Holly* H, const struct HollyCore* C, uint32_t* region) {
	if (!C->second || (*region & 0x80000000)) {
		return false;
	}
	*region = (HOLLY_TPVR(H, PVR_REGION_BASE) & 0xFFFFFC) | 0x80000000;
	return true;
}

// Whether the region array's entry at region (its control word control) is one the render leaves alone:
// the second CLX2's, for a tile the first's names. Each CLX2 writes the tiles it draws into its own video
// RAM, and the picture shows each tile from the one whose array names it, so what the second draws
// there (a game's first entry, a flush of nothing, say) isn't seen.
static inline bool taRegionOthers(const struct HollyCore* C, uint32_t region, uint32_t control) {
	return (region & 0x80000000) && (C->namedFirst[(control >> 8) & 63] >> ((control >> 2) & 63) & 1);
}

static inline void taWrite(struct Holly* H, uint32_t a, uint32_t v) {
	memcpy(H->vram + hollyVram32(a & (H->vramMask & ~3u)), &v, 4);
}

// ---- The runs (holly.h's struct HollyTaRuns), for a renderer on the GPU

// The run being taken, or NULL
static inline struct HollyTaRun* taRun(struct Holly* H) {
	struct HollyTaRuns* R = HOLLY_TA_RUNS(H);
	return R && R->current >= 0 ? &R->run[R->current] : NULL;
}

// Whether two spans of offsets (least and most; least above most for none) meet
static inline bool taMeet(uint32_t low0, uint32_t high0, uint32_t low1, uint32_t high1) {
	return low0 <= high1 && low1 <= high0;
}

// The span of the usable runs' lists again
static void taRunsSpan(struct HollyTaRuns* R) {
	R->low = R->madeLow = ~0u;
	R->high = R->madeHigh = 0;
	for (unsigned l = 0; l < 10; ++l) {
		const struct HollyTaRun* N = &R->run[l];
		if (N->madeOk) {
			R->madeLow = N->paramLow < R->madeLow ? N->paramLow : R->madeLow;
			R->madeHigh = N->paramHigh > R->madeHigh ? N->paramHigh : R->madeHigh;
		}
		if (N->usable) {
			uint32_t low = N->low < N->moreLow ? N->low : N->moreLow, high = N->high > N->moreHigh ? N->high : N->moreHigh;
			R->low = low < R->low ? low : R->low;
			R->high = high > R->high ? high : R->high;
		}
	}
}

// Whether a run's lists hold the 32-bit path offset a
static inline bool taRunHolds(const struct HollyTaRun* N, uint32_t a) {
	return (a >= N->low && a <= N->high) || (a >= N->moreLow && a <= N->moreHigh);
}

// Whether what run M wrote (its lists, its parameters) meets run L's parameters
static bool taRunMeetsParams(const struct HollyTaRun* M, const struct HollyTaRun* L) {
	return taMeet(M->low, M->high, L->paramLow, L->paramHigh) || taMeet(M->moreLow, M->moreHigh, L->paramLow, L->paramHigh) ||
	       taMeet(M->paramLow, M->paramHigh, L->paramLow, L->paramHigh);
}

// Whether what run M wrote (its lists, its parameters) meets run L's lists
static bool taRunMeets(const struct HollyTaRun* M, const struct HollyTaRun* L) {
	const uint32_t* m[3][2] = { { &M->low, &M->high }, { &M->moreLow, &M->moreHigh }, { &M->paramLow, &M->paramHigh } };
	for (unsigned i = 0; i < 3; ++i) {
		if (taMeet(*m[i][0], *m[i][1], L->low, L->high) || taMeet(*m[i][0], *m[i][1], L->moreLow, L->moreHigh)) {
			return true;
		}
	}
	return false;
}

// The run being taken stops; it is usable if its lists ended and its parameters weren't stored over
// them. What it wrote spoils the runs before it whose lists it wrote over.
static void taRunStop(struct Holly* H, bool ended) {
	struct HollyTaRuns* R = HOLLY_TA_RUNS(H);
	if (!R || R->current < 0) {
		return;
	}
	struct HollyTaRun* M = &R->run[R->current];
	for (unsigned l = 0; l < 10; ++l) {
		struct HollyTaRun* L = &R->run[l];
		if (L != M && L->usable && taRunMeets(M, L)) {
			L->usable = false;
			++R->why[HOLLY_WHY_LATER];
		}
		L->madeOk = L != M && L->madeOk && !taRunMeetsParams(M, L);
	}
	bool own = taMeet(M->paramLow, M->paramHigh, M->low, M->high) || taMeet(M->paramLow, M->paramHigh, M->moreLow, M->moreHigh);
	if (M->usable && !ended) {
		++R->why[HOLLY_WHY_STOPPED];
	} else if (M->usable && own) {
		++R->why[HOLLY_WHY_OWN];
	}
	M->usable = M->usable && ended && !own;
	M->open = false;
	R->ended = M->usable ? (unsigned) R->current + 1 : 0;
	R->current = -1;
	taRunsSpan(R);
}

// A list begins: its run, with each tile's list's start, its first block size bytes
static void taRunBegin(struct Holly* H, unsigned list, unsigned across, unsigned down, uint32_t size) {
	struct HollyTaRuns* R = HOLLY_TA_RUNS(H);
	if (!R) {
		return;
	}
	taRunStop(H, false);
	if (list > TA_LIST_PUNCH_THROUGH) {
		return;
	}
	// (the list's run before the last stays)
	R->newest[list] ^= 1;
	unsigned at = 2 * list + R->newest[list];
	struct HollyTaRun* M = &R->run[at];
	M->open = M->usable = true;
	M->madeOk = false;
	R->ended = 0;
	M->selection = !(HOLLY_TPVR(H, 0x074) & 0x100);  // FPU_SHAD_SCALE (core.inc)
	M->across = across;
	M->down = down;
	M->serial = ++R->serial;
	M->low = M->moreLow = M->paramLow = ~0u;
	M->high = M->moreHigh = M->paramHigh = 0;
	memcpy(M->start, H->taNext, across * down * sizeof(M->start[0]));
	if (size) {
		M->low = M->start[0] & (H->vramMask & ~3u);
		M->high = (M->start[across * down - 1] + size - 4) & (H->vramMask & ~3u);
		if (M->high < M->low) {
			M->low = 0;
			M->high = H->vramMask & ~3u;
		}
	}
	memset(M->words, 0, across * down * sizeof(M->words[0]));
	memset(M->ended, 0, across * down);
	M->count = 0;
	R->current = (int) at;
	taRunsSpan(R);
}

// A block of size bytes from TA_NEXT_OPB taken for the lists: the run's span takes it in, and the runs'
static inline void taRunBlock(struct Holly* H, struct HollyTaRun* M, uint32_t block, uint32_t size) {
	if (!M) {
		return;
	}
	uint32_t first = block & (H->vramMask & ~3u), last = (block + size - 4) & (H->vramMask & ~3u);
	if (last < first) {
		first = 0;
		last = H->vramMask & ~3u;
	}
	M->moreLow = first < M->moreLow ? first : M->moreLow;
	M->moreHigh = last > M->moreHigh ? last : M->moreHigh;
	if (M->usable) {
		struct HollyTaRuns* R = HOLLY_TA_RUNS(H);
		R->low = first < R->low ? first : R->low;
		R->high = last > R->high ? last : R->high;
	}
}

// The video RAM's byte at at (a 64-bit path offset) written but by the lists: a usable run whose lists'
// span it is in isn't any more
static inline void hollyTaRunsWritten(struct HollyTaRuns* R, uint32_t at) {
	uint32_t a = ((at >> 1) & 0x3FFFFC) | ((at & 4) << 20) | (at & 0x800000);  // its 32-bit path offset (hollyVram32())
	if ((a < R->low || a > R->high) && (a < R->madeLow || a > R->madeHigh)) {
		return;
	}
	for (unsigned l = 0; l < 10; ++l) {
		struct HollyTaRun* N = &R->run[l];
		N->madeOk = N->madeOk && (a < N->paramLow || a > N->paramHigh);
		if (N->usable && taRunHolds(N, a)) {
			N->usable = false;
			++R->why[HOLLY_WHY_WRITTEN];
		}
	}
	taRunsSpan(R);
}

// Whether words first to last (32-bit path offsets) can be written without a change to any run
static inline bool hollyTaRunsApart(struct HollyTaRuns* R, uint32_t first, uint32_t last) {
	if (!taMeet(first, last, R->low, R->high) && !taMeet(first, last, R->madeLow, R->madeHigh)) {
		return true;
	}
	for (unsigned l = 0; l < 10; ++l) {
		const struct HollyTaRun* N = &R->run[l];
		if ((N->madeOk && taMeet(first, last, N->paramLow, N->paramHigh)) || (N->usable && (taMeet(first, last, N->low, N->high) || taMeet(first, last, N->moreLow, N->moreHigh)))) {
			return false;
		}
	}
	return true;
}

// Every run let go: a state loaded, the machine reset
static inline void hollyTaRunsDrop(struct HollyTaRuns* R) {
	for (unsigned l = 0; l < 10; ++l) {
		R->run[l].open = R->run[l].usable = R->run[l].madeOk = false;
	}
	R->ended = 0;
	R->current = -1;
	taRunsSpan(R);
}

// Room for that many more polygons in the run: false when it isn't usable
static bool taRunRoom(struct Holly* H, struct HollyTaRun* M, uint32_t more) {
	if (!M || !M->usable) {
		return false;
	}
	if (M->count + more > M->capacity) {
		uint32_t capacity = M->capacity ? 2 * M->capacity : 4096;
		struct HollyTaPoly* polys = realloc(M->polys, capacity * sizeof(*polys));
		if (!polys) {
			M->usable = false;
			++HOLLY_TA_RUNS(H)->why[HOLLY_WHY_MEMORY];
			return false;
		}
		M->polys = polys;
		M->capacity = capacity;
	}
	return true;
}

// A polygon the run takes: its index in the run's, or -1 when the run isn't
// usable. Its tiles come with taRunTiles().
static int taRunPoly(struct Holly* H, uint32_t at, unsigned k, unsigned form, uint32_t entry) {
	struct HollyTaRun* M = taRun(H);
	if (!taRunRoom(H, M, 1)) {
		return -1;
	}
	struct HollyTaPoly* P = &M->polys[M->count];
	P->at = at;
	P->k = (uint8_t) k;
	P->form = (uint8_t) form;
	P->bits = (entry >> 21) & 15;
	P->spare = 0;
	P->tiles[0] = P->tiles[1] = 0xFF;
	P->tiles[2] = P->tiles[3] = 0;
	return (int) M->count++;
}

// The box of the tiles whose lists took the run's polygon item (x and y least, x and y most), kept
// as the tiles come and given here once: tiles[0] 0xFF for none
static inline void taRunTiles(struct HollyTaRun* M, int item, const uint8_t tiles[4]) {
	if (item >= 0 && M) {
		memcpy(M->polys[item].tiles, tiles, 4);
	}
}

// A tile at x and y into a box of tiles as taRunTiles() takes it
static inline void taTileInto(uint8_t tiles[4], int x, int y) {
	tiles[0] = x < tiles[0] ? (uint8_t) x : tiles[0];
	tiles[1] = y < tiles[1] ? (uint8_t) y : tiles[1];
	tiles[2] = x > tiles[2] ? (uint8_t) x : tiles[2];
	tiles[3] = y > tiles[3] ? (uint8_t) y : tiles[3];
}

// A polygon being stored: the run can't be used if the tiles changed, or the walk would read its
// parameters otherwise (but a modifier volume's): with two volumes where its entry's shadow and
// FPU_SHAD_SCALE don't say so, or with one where they do
static void taRunLayout(struct Holly* H, bool volumes, bool modifier) {
	struct HollyTaRun* M = taRun(H);
	if (M && M->usable) {
		unsigned across = (HOLLY_TPVR(H, PVR_TA_GLOB_TILE_CLIP) & 0x3F) + 1, down = ((HOLLY_TPVR(H, PVR_TA_GLOB_TILE_CLIP) >> 16) & 0xF) + 1;
		across = across > 40 ? 40 : across;
		down = down > 15 ? 15 : down;
		bool shadow = H->taPcw & 0x80;
		if ((!modifier && volumes != (shadow && M->selection)) || across != M->across || down != M->down) {
			M->usable = false;
			++HOLLY_TA_RUNS(H)->why[HOLLY_WHY_LAYOUT];
		}
	}
}

static void hollyTaReset(struct Holly* H) {
	taRunStop(H, false);
	H->taList = TA_LIST_NONE;
	H->taHalf = false;
	H->taFill = 0;
	H->taCount = 0;
	H->taTriangles = 0;
	H->taStripLength = 1;
	H->taClipMode = 0;
	H->taVolume[0] = -1;
}

// TA_LIST_INIT starts a scene's lists over (the object lists' and the parameters' pointers from their
// bases); TA_LIST_CONT carries on after a list ended, with the pointers where they are.
static void hollyTaInit(struct Holly* H, bool carryOn) {
	taRunStop(H, false);
	H->taList = TA_LIST_NONE;
	H->taHalf = false;
	H->taCount = 0;
	H->taTriangles = 0;
	H->taVolume[0] = -1;
	if (!carryOn) {
		HOLLY_TPVR(H, PVR_TA_NEXT_OPB) = HOLLY_TPVR(H, PVR_TA_NEXT_OPB_INIT);
		HOLLY_TPVR(H, PVR_TA_ITP_CURRENT) = HOLLY_TPVR(H, PVR_TA_ISP_BASE);
	}
}

// ---- The object lists

// The tiles across and down (TA_GLOB_TILE_CLIP: the last tile's x in bits 0-5, y in 16-19)
static inline void taTilesOf(uint32_t clip, unsigned* across, unsigned* down) {
	*across = (clip & 0x3F) + 1;
	*down = ((clip >> 16) & 0xF) + 1;
	*across = *across > 40 ? 40 : *across;
	*down = *down > 15 ? 15 : *down;
}

static void taTiles(const struct Holly* H, unsigned* across, unsigned* down) {
	taTilesOf(HOLLY_TPVR(H, PVR_TA_GLOB_TILE_CLIP), across, down);
}

// A list's object pointer blocks in words (TA_ALLOC_CTRL: two bits a list, 0 for none, then 8, 16 or 32)
static unsigned taBlockWords(const struct Holly* H, unsigned list) {
	unsigned code = list <= TA_LIST_PUNCH_THROUGH ? (HOLLY_TPVR(H, PVR_TA_ALLOC_CTRL) >> (4 * list)) & 3 : 0;
	return code ? 4u << code : 0;
}

// A list's first parameter: each tile's object list starts in its block of the list's area. The lists'
// areas follow each other from TA_OL_BASE, a block a tile, in the lists' order (§3.7.4).
static void taBeginList(struct Holly* H, unsigned list) {
	H->taList = list;
	H->taPolygons = 0;
	H->taVolume[0] = -1;
	unsigned across, down, size = taBlockWords(H, list);
	taTiles(H, &across, &down);
	uint32_t before = 0;
	for (unsigned l = 0; l < list && l <= TA_LIST_PUNCH_THROUGH; ++l) {
		before += taBlockWords(H, l);
	}
	uint32_t base = HOLLY_TPVR(H, PVR_TA_OL_BASE) & 0xFFFFFC;
	for (unsigned t = 0; t < across * down; ++t) {
		H->taNext[t] = base + (before * across * down + size * t) * 4;
		H->taPrev[t] = HOLLY_TA_NONE;
		H->taSerial[t] = HOLLY_TA_NONE;
		H->taRoom[t] = size ? size - 1 : HOLLY_TA_FULL;
		HOLLY_TPVR(H, PVR_TA_OL_POINTERS + 4 * t) = 0;
	}
	taRunBegin(H, list, across, down, 4 * size);
}

// An entry in tile t's object list. A triangle or quad array right after the same tile's array of the
// polygon before it, with the same shadow and size, is counted into that array, up to 16 polygons.
// A block holds its size less one entries, the last word linking to the next block from TA_NEXT_OPB.
// Whether the tile's list took it. M is the run being taken (taRun()).
static bool taEntry(struct Holly* H, struct HollyTaRun* M, unsigned t, uint32_t entry, bool array) {
	if (H->taRoom[t] == HOLLY_TA_FULL) {
		return false;
	}
	if (array && H->taPrev[t] != HOLLY_TA_NONE && H->taSerial[t] + 1 == H->taPolygons) {
		uint32_t prev = taRead(H, H->taPrev[t]);
		if ((prev & 0xE1E00000) == (entry & 0xE1E00000) && (prev & 0x1E000000) != 0x1E000000) {
			taWrite(H, H->taPrev[t], prev + 0x02000000);
			H->taSerial[t] = H->taPolygons;
			return true;
		}
	}
	if (H->taRoom[t] == 0) {
		// a new block: TA_NEXT_OPB moves up a block, or down with TA_ALLOC_CTRL's OPB_Mode (bit 20)
		uint32_t size = 4 * taBlockWords(H, H->taList), block = HOLLY_TPVR(H, PVR_TA_NEXT_OPB) & 0xFFFFFC;
		uint32_t limit = HOLLY_TPVR(H, PVR_TA_OL_LIMIT) & 0xFFFFFC;
		bool downward = HOLLY_TPVR(H, PVR_TA_ALLOC_CTRL) & 0x100000;
		block = downward ? block - size : block;
		if (downward ? block < limit : block + size > limit) {
			taWrite(H, H->taNext[t], 0xF0000000);  // the tile's list ends there
			H->taRoom[t] = HOLLY_TA_FULL;
			if (M) {
				M->ended[t] = 1;
			}
			HOLLY_TA_RAISE(H, TA_ERROR_OL_LIMIT);
			return false;
		}
		HOLLY_TPVR(H, PVR_TA_NEXT_OPB) = downward ? block : block + size;
		taRunBlock(H, M, block, size);
		taWrite(H, H->taNext[t], 0xE0000000 | block);
		H->taNext[t] = block;
		H->taRoom[t] = size / 4 - 1;
		if (M) {
			++M->words[t];
		}
	}
	taWrite(H, H->taNext[t], entry);
	if (M) {
		++M->words[t];
	}
	H->taPrev[t] = H->taNext[t];
	H->taNext[t] += 4;
	--H->taRoom[t];
	H->taSerial[t] = H->taPolygons;
	HOLLY_TPVR(H, PVR_TA_OL_POINTERS + 4 * t) = 0x80000000 | (H->taNext[t] & 0xFFFFFC);
	return true;
}

static const uint16_t taListEnd[5] = { HOLLY_INT_OPAQUE, HOLLY_INT_OPAQUE_MODIFIER, HOLLY_INT_TRANSLUCENT, HOLLY_INT_TRANSLUCENT_MODIFIER, HOLLY_INT_PUNCH_THROUGH };

// The end of a list: an end in every tile's object list, and the list's interrupt. An end with no list
// open ends an empty list: its own control word names the list, as a first polygon's would, and the
// list's interrupt comes all the same, with nothing written (a movie player sends an empty opaque list
// each frame and waits for its interrupt before it frees the frame's buffer).
static void taEndList(struct Holly* H, uint32_t pcw) {
	if (H->taList == TA_LIST_NONE) {
		if (((pcw >> 24) & 7) <= TA_LIST_PUNCH_THROUGH) {
			HOLLY_TA_RAISE(H, taListEnd[(pcw >> 24) & 7]);
		}
		return;
	}
	unsigned across, down;
	taTiles(H, &across, &down);
	struct HollyTaRun* M = taRun(H);
	for (unsigned t = 0; t < across * down; ++t) {
		if (H->taRoom[t] != HOLLY_TA_FULL) {
			taWrite(H, H->taNext[t], 0xF0000000);
			if (M) {
				M->ended[t] = 1;
			}
		}
	}
	taRunStop(H, true);
	if (H->taList <= TA_LIST_PUNCH_THROUGH) {
		HOLLY_TA_RAISE(H, taListEnd[H->taList]);
	}
	H->taList = TA_LIST_NONE;
}

// Four at once, written as vectors: as loops or a channel at a time some compilers make them branches, which
// the predictor can't guess
typedef float TaFloats __attribute__((vector_size(16)));
typedef int32_t TaInts __attribute__((vector_size(16)));
typedef uint32_t TaWords __attribute__((vector_size(16)));
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

// The tile a pixel coordinate is in, its integer part taken (-1 left of or above the screen)
static int taTile(float v) {
	if (v != v || v <= -1.0f) {
		return -1;
	}
	return v >= 4096.0f ? 128 : (int) v >> 5;
}

// The tiles (x and y least, x and y most) the box around n points covers, in the global tile clip (as
// TA_GLOB_TILE_CLIP has it) and in the user clip when its mode is inside; false for none.
static bool taBoxIn(uint32_t global, unsigned mode, const uint8_t clip[4], const float* x, const float* y, unsigned n, int box[4]) {
	float x0 = x[0], x1 = x[0], y0 = y[0], y1 = y[0];
	for (unsigned i = 1; i < n; ++i) {
		x0 = x[i] < x0 ? x[i] : x0;
		x1 = x[i] > x1 ? x[i] : x1;
		y0 = y[i] < y0 ? y[i] : y0;
		y1 = y[i] > y1 ? y[i] : y1;
	}
	unsigned across, down;
	taTilesOf(global, &across, &down);
	box[0] = taTile(x0) < 0 ? 0 : taTile(x0);
	box[1] = taTile(y0) < 0 ? 0 : taTile(y0);
	box[2] = taTile(x1) >= (int) across ? (int) across - 1 : taTile(x1);
	box[3] = taTile(y1) >= (int) down ? (int) down - 1 : taTile(y1);
	if (mode == 2) {
		box[0] = box[0] < clip[0] ? clip[0] : box[0];
		box[1] = box[1] < clip[1] ? clip[1] : box[1];
		box[2] = box[2] > clip[2] ? clip[2] : box[2];
		box[3] = box[3] > clip[3] ? clip[3] : box[3];
	}
	return box[0] <= box[2] && box[1] <= box[3];
}

static bool taBox(const struct Holly* H, const float* x, const float* y, unsigned n, int box[4]) {
	return taBoxIn(HOLLY_TPVR(H, PVR_TA_GLOB_TILE_CLIP), H->taClipMode, H->taClip, x, y, n, box);
}

// taBox() for each of a strip's triangles, their boxes' sides apart: a bit each for those in some tile.
// A vertex's tile is worked out once, not for each of its triangles, and always for the most there can be
// (so that the compiler can do several at once).
struct TaStripBox {
	int x0[6], y0[6], x1[6], y1[6];
};
// (taTile() of four, but for a NaN: which are)
static inline TaInts taTiles4(const float* v, int* tiles) {
	static const TaFloats least = { -1, -1, -1, -1 }, most = { 4096, 4096, 4096, 4096 };
	TaFloats f;
	memcpy(&f, v, sizeof(f));
	TaInts nan = f != f, over = f > least;
	f = (TaFloats) (((TaInts) f & over) | ((TaInts) least & ~over));
	TaInts under = f < most;
	f = (TaFloats) (((TaInts) f & under) | ((TaInts) most & ~under));
	TaInts t = __builtin_convertvector(f, TaInts) >> 5;
	memcpy(tiles, &t, sizeof(t));
	return nan;
}
static unsigned taStripBox(const struct Holly* H, unsigned triangles, struct TaStripBox* B) {
	int x[8], y[8];
	TaInts odd = taTiles4(H->taX, x) | taTiles4(H->taX + 4, x + 4) | taTiles4(H->taY, y) | taTiles4(H->taY + 4, y + 4);
	unsigned on = 0;
	if (odd[0] | odd[1] | odd[2] | odd[3]) {
		// a NaN, whose place in the triangle matters to taBox()
		for (unsigned k = 0; k < triangles; ++k) {
			int box[4];
			on |= (unsigned) taBox(H, H->taX + k, H->taY + k, 3, box) << k;
			B->x0[k] = box[0];
			B->y0[k] = box[1];
			B->x1[k] = box[2];
			B->y1[k] = box[3];
		}
		return on;
	}
	unsigned across, down;
	taTiles(H, &across, &down);
	int low[2] = { 0, 0 }, high[2] = { (int) across - 1, (int) down - 1 };
	if (H->taClipMode == 2) {
		low[0] = H->taClip[0];
		low[1] = H->taClip[1];
		high[0] = high[0] < H->taClip[2] ? high[0] : H->taClip[2];
		high[1] = high[1] < H->taClip[3] ? high[1] : H->taClip[3];
	}
	int in[6];
	for (unsigned k = 0; k < 6; ++k) {
		int x0 = x[k] < x[k + 1] ? x[k] : x[k + 1], x1 = x[k] > x[k + 1] ? x[k] : x[k + 1];
		int y0 = y[k] < y[k + 1] ? y[k] : y[k + 1], y1 = y[k] > y[k + 1] ? y[k] : y[k + 1];
		x0 = x0 < x[k + 2] ? x0 : x[k + 2];
		x1 = x1 > x[k + 2] ? x1 : x[k + 2];
		y0 = y0 < y[k + 2] ? y0 : y[k + 2];
		y1 = y1 > y[k + 2] ? y1 : y[k + 2];
		x0 = x0 > low[0] ? x0 : low[0];
		y0 = y0 > low[1] ? y0 : low[1];
		x1 = x1 < high[0] ? x1 : high[0];
		y1 = y1 < high[1] ? y1 : high[1];
		B->x0[k] = x0;
		B->y0[k] = y0;
		B->x1[k] = x1;
		B->y1[k] = y1;
		in[k] = (x0 <= x1) & (y0 <= y1);
	}
	for (unsigned k = 0; k < triangles; ++k) {
		on |= (unsigned) in[k] << k;
	}
	return on;
}

// A tile the user clip leaves out when it is outside
static bool taClipped(const struct Holly* H, int x, int y) {
	return H->taClipMode == 3 && x >= H->taClip[0] && x <= H->taClip[2] && y >= H->taClip[1] && y <= H->taClip[3];
}

// The entry into the lists of the box's tiles (but those the user clip leaves out), for the run's
// polygon item
static void taBoxEntries(struct Holly* H, const int box[4], uint32_t entry, bool array, int item) {
	unsigned across, down;
	taTiles(H, &across, &down);
	struct HollyTaRun* M = taRun(H);
	uint8_t tiles[4] = { 0xFF, 0xFF, 0, 0 };
	for (int y = box[1]; y <= box[3]; ++y) {
		for (int x = box[0]; x <= box[2]; ++x) {
			if (!taClipped(H, x, y) && taEntry(H, M, y * across + x, entry, array)) {
				taTileInto(tiles, x, y);
			}
		}
	}
	taRunTiles(M, item, tiles);
}

// ---- The parameters

// Stores a polygon's n words of parameters at TA_ITP_CURRENT: where they went, as an object list gives
// it (words from the megabyte TA_ISP_BASE is in, as PARAM_BASE gives it to the renderer), or
// HOLLY_TA_NONE when they would pass TA_ISP_LIMIT.
static uint32_t taStoreAt(struct Holly* H, unsigned n) {
	uint32_t at = HOLLY_TPVR(H, PVR_TA_ITP_CURRENT) & 0xFFFFFC;
	if (at + 4 * n > (HOLLY_TPVR(H, PVR_TA_ISP_LIMIT) & 0xFFFFFC)) {
		HOLLY_TA_RAISE(H, TA_ERROR_ISP_LIMIT);
		return HOLLY_TA_NONE;
	}
	struct HollyTaRun* M = taRun(H);
	if (M) {
		uint32_t first = at & (H->vramMask & ~3u), last = (at + 4 * (n - 1)) & (H->vramMask & ~3u);
		if (last < first) {
			first = 0;
			last = H->vramMask & ~3u;
		}
		M->paramLow = first < M->paramLow ? first : M->paramLow;
		M->paramHigh = last > M->paramHigh ? last : M->paramHigh;
	}
	HOLLY_TPVR(H, PVR_TA_ITP_CURRENT) = at + 4 * n;
	++H->taPolygons;
	return ((at - (HOLLY_TPVR(H, PVR_TA_ISP_BASE) & 0xF00000)) >> 2) & 0x1FFFFF;
}

static void taStoreWords(struct Holly* H, uint32_t at, const uint32_t* words, unsigned n) {
	uint32_t in = at & 0x3FFFFC;
	if (in + 4 * n <= 0x400000) {
		// (all in one of the two halves of the 32-bit path: each word 8 bytes on from the last)
		uint8_t* p = H->vram + hollyVram32(at & (H->vramMask & ~3u));
		for (unsigned i = 0; i < n; ++i) {
			memcpy(p + 8 * i, &words[i], 4);
		}
	} else {
		for (unsigned i = 0; i < n; ++i) {
			taWrite(H, at + 4 * i, words[i]);
		}
	}
}

static uint32_t taStore(struct Holly* H, const uint32_t* words, unsigned n) {
	uint32_t at = HOLLY_TPVR(H, PVR_TA_ITP_CURRENT) & 0xFFFFFC, named = taStoreAt(H, n);
	if (named != HOLLY_TA_NONE) {
		taStoreWords(H, at, words, n);
	}
	return named;
}

// ---- The vertices' words, later

// The tile accelerator's thread (ta-thread.inc) puts off what nothing in the registers or the object lists
// goes by, the vertices' words made and stored, until it has done the rest for all the blocks it was given:
// a strip's vertices are named by their blocks in its queue, one after another from first, and stored from
// the 32-bit path offset at on. global: the global parameter's words they go with. from: the blocks of the
// strip being taken's vertices, TA_READY for those in taVertex.
enum { TA_READY = 0xFFFFFFFF };
struct TaLaterStrip {
	uint32_t at, first;
	uint16_t global;
	uint8_t count;
	bool swap, one;
};
struct TaLater {
	const uint32_t (*blocks)[8];
	uint32_t mask, from[8];
	// may: the parameters can't go over the object lists, by the registers when due was last seen
	bool due, may, globalDue;
	uint32_t next, count, globals, capacity;
	struct TaLaterStrip* strips;
	struct TaLaterGlobal {
		uint32_t pcw, words[5], face[3][4];
	}* global;
};
#ifndef HOLLY_TA_LATER
#define HOLLY_TA_LATER(H) ((struct TaLater*) NULL)
#endif

// A colour from its channels' floats, alpha, red, green and blue: 0 to 1 as 0 to 255, the fraction dropped,
// clamped first (a NaN to 0)
static inline uint32_t taColour(TaFloats f) {
#if defined(__aarch64__) && defined(__ARM_NEON) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	// (the same in a shorter chain, each step of which waits for the last: the conversion makes what is
	// below 0, or a NaN, 0)
	uint32x4_t c = vcvtq_u32_f32(vmulq_n_f32(vminq_f32((float32x4_t) f, vdupq_n_f32(1)), 255));
	uint8x8_t bytes = vmovn_u16(vcombine_u16(vmovn_u32(c), vdup_n_u16(0)));
	return vget_lane_u32(vreinterpret_u32_u8(vrev32_u8(bytes)), 0);
#else
	static const TaFloats one = { 1, 1, 1, 1 };
	static const TaWords place = { 24, 16, 8, 0 };
	f = (TaFloats) ((TaInts) f & (f > 0));
	TaInts under = f < one;
	f = (TaFloats) (((TaInts) f & under) | ((TaInts) one & ~under));
	TaWords c = (TaWords) __builtin_convertvector(f * 255, TaInts) << place;
	return c[0] | c[1] | c[2] | c[3];
#endif
}

// Floating colour, alpha, red, green, blue, packed
static uint32_t taArgb(const uint32_t* c) {
	TaFloats f;
	memcpy(&f, c, sizeof(f));
	return taColour(f);
}

// Intensity: the face colour's red, green and blue times the vertex's intensity, its alpha as it is
static uint32_t taIntensity(const uint32_t face[4], uint32_t intensity) {
	float by = taFloat(intensity);
	TaFloats f;
	memcpy(&f, face, sizeof(f));
	TaFloats lit = f * (TaFloats) { by, by, by, by };
	lit[0] = f[0];
	return taColour(lit);
}

// A polygon's skip, its vertex's words beyond X, Y and Z for one volume (§3.7.8): the base colour, the
// UVs if textured (one word for 16-bit), the offset colour if textured with one.
static unsigned taSkip(uint32_t pcw) {
	return pcw & 8 ? (pcw & 1 ? 2 : 3) + ((pcw >> 2) & 1) : 1;
}

// A global parameter: what the vertices after it are.
static void taGlobal(struct Holly* H, const uint32_t* p) {
	if (HOLLY_TA_LATER(H)) {
		HOLLY_TA_LATER(H)->globalDue = true;
	}
	static const uint8_t stripLength[4] = { 1, 2, 4, 6 };
	uint32_t pcw = p[0];
	if (pcw & 0x00800000) {
		H->taStripLength = stripLength[(pcw >> 18) & 3];
	}
	H->taClipMode = (pcw >> 16) & 3;  // Group_En doesn't hold the user clip (the manual's §9 errata)
	H->taPcw = pcw;
	if (H->taList == TA_LIST_OPAQUE_MODIFIER || H->taList == TA_LIST_TRANSLUCENT_MODIFIER) {
		H->taIsp = p[1];  // the volume's instruction in bits 29-31, the culling in 27-28
		H->taVertexKind = TA_VERTEX_VOLUME;
		return;
	}
	H->taIsp = (p[1] & ~0x03E00000u) | (pcw & 0xF) << 22;
	H->taTsp[0] = p[2];
	H->taTcw[0] = p[3];
	bool textured = pcw & 8, offset = pcw & 4, volumes = pcw & 0x40;
	if (pcw >> 29 == 5) {
		// a sprite: its UVs are 16-bit, its colours in the global parameter
		H->taIsp |= textured ? 1u << 22 : 0;
		H->taSpriteBase = p[4];
		H->taSpriteOffset = p[5];
		H->taVertexKind = TA_VERTEX_SPRITE;
		return;
	}
	H->taVertexKind = TA_VERTEX_POLYGON;
	unsigned colour = (pcw >> 4) & 3;
	if (volumes) {
		// polygon types 3 and 4: the second volume's TSP and texture words; with intensity, the two
		// volumes' face colours
		H->taTsp[1] = p[4];
		H->taTcw[1] = p[5];
		if (colour == 2) {
			memcpy(H->taFace[0], p + 8, 16);
			memcpy(H->taFace[1], p + 12, 16);
		}
	} else if (colour == 2) {
		// polygon types 1 and 2: the face colour, and with an offset colour the face offset colour
		if (textured && offset) {
			memcpy(H->taFace[0], p + 8, 16);
			memcpy(H->taFaceOffset, p + 12, 16);
		} else {
			memcpy(H->taFace[0], p + 4, 16);
		}
	}
}

// Whether a parameter takes 64 bytes: polygon types 2 and 4 (intensity with an offset colour or two
// volumes); vertices with floating colour and textured (types 5 and 6), textured with two volumes
// (11-14), a sprite's, a modifier volume's.
static inline bool taLongOf(unsigned open, unsigned kind, uint32_t global, uint32_t pcw) {
	unsigned type = pcw >> 29, list = open == TA_LIST_NONE ? (pcw >> 24) & 7 : open;
	bool modifier = list == TA_LIST_OPAQUE_MODIFIER || list == TA_LIST_TRANSLUCENT_MODIFIER;
	if (type == 4 && !modifier) {
		unsigned colour = (pcw >> 4) & 3;
		return colour == 2 && ((pcw & 0x40) || (pcw & 0xC) == 0xC);
	}
	if (type == 7 && open != TA_LIST_NONE) {
		if (kind != TA_VERTEX_POLYGON) {
			return true;
		}
		return (global & 8) && (((global >> 4) & 3) == 1 || (global & 0x40));
	}
	return false;
}

static inline bool taLong(const struct Holly* H, uint32_t pcw) {
	return taLongOf(H->taList, H->taVertexKind, H->taPcw, pcw);
}

// A polygon's vertex (vertex types 0-14) as it goes into memory: X, Y and Z, then for each volume the UVs
// if textured, the base colour and the offset colour if textured with one. face: the volumes' face colours
// and the face offset colour.
static inline void taVertexWords(uint32_t pcw, const uint32_t face[3][4], const uint32_t* p, uint32_t v[11]) {
	bool textured = pcw & 8, offset = textured && (pcw & 4), uv16 = pcw & 1, volumes = pcw & 0x40;
	unsigned colour = (pcw >> 4) & 3, w = 3;
	memcpy(v, p + 1, 12);
	for (unsigned vol = 0; vol <= (unsigned) volumes; ++vol) {
		unsigned at = 4 + 4 * vol;  // the volume's first word
		if (textured) {
			v[w++] = p[at];
			if (!uv16) {
				v[w++] = p[at + 1];
			}
		}
		uint32_t base, off = 0;
		if (volumes && !textured) {
			base = colour == 0 ? p[4 + vol] : taIntensity(face[vol], p[4 + vol]);  // types 9 and 10
		} else if (colour == 1) {
			base = taArgb(textured ? p + 8 : p + 4);  // types 1, 5 and 6
			off = textured ? taArgb(p + 12) : 0;
		} else if (colour == 0) {
			base = p[textured ? at + 2 : 6];  // types 0, 3, 4, 11 and 12
			off = p[at + 3];
		} else {
			base = taIntensity(face[vol], p[textured ? at + 2 : 6]);  // types 2, 7, 8, 13 and 14
			off = taIntensity(face[2], p[at + 3]);
		}
		v[w++] = base;
		if (offset) {
			v[w++] = off;
		}
	}
}

// The face colours as taVertexWords() takes them: taFace's two and taFaceOffset
static inline const uint32_t (*taFaces(const struct Holly* H))[4] {
	_Static_assert(offsetof(struct Holly, taFaceOffset) == offsetof(struct Holly, taFace) + 32, "one after another");
	return (const uint32_t(*)[4]) (const void*) H->taFace;
}

// The strip being taken's vertices into taVertex, their blocks no longer needed
static void taLaterReady(struct Holly* H, struct TaLater* L) {
	for (unsigned i = 0; i < H->taCount; ++i) {
		if (L->from[i] != TA_READY) {
			taVertexWords(H->taPcw, taFaces(H), L->blocks[L->from[i]], H->taVertex[i]);
			L->from[i] = TA_READY;
		}
	}
}

// Up to most of the strips put off stored: whether none are left
static bool taLaterStore(struct Holly* H, struct TaLater* L, uint32_t most) {
	uint32_t to = L->count - L->next > most ? L->next + most : L->count;
	for (; L->next < to; ++L->next) {
		const struct TaLaterStrip* S = &L->strips[L->next];
		if (L->next + 4 < to) {
			// (a strip's place soon to be written: some four to six cache lines, few of them there)
			const uint8_t* soon = H->vram + hollyVram32(S[4].at & (H->vramMask & ~3u));
			for (unsigned line = 0; line < 384; line += 64) {
				__builtin_prefetch(soon + line, 1);
			}
		}
		const struct TaLaterGlobal* G = &L->global[S->global];
		uint32_t pcw = G->pcw;
		unsigned header = pcw & 0x40 ? 5 : 3, vertexWords = 3 + taSkip(pcw) * (pcw & 0x40 ? 2 : 1);
		uint8_t* p = H->vram + hollyVram32(S->at & (H->vramMask & ~3u));
		uint32_t isp = G->words[0] | (S->one ? 1u << 21 : 0);
		memcpy(p, &isp, 4);
		for (unsigned i = 1; i < header; ++i) {
			memcpy(p + 8 * i, &G->words[i], 4);
		}
		p += 8 * header;
		for (unsigned i = 0; i < S->count; ++i) {
			uint32_t v[11];
			taVertexWords(pcw, (const uint32_t(*)[4]) G->face, L->blocks[(S->first + (S->swap && i < 2 ? i ^ 1 : i)) & L->mask], v);
			for (unsigned w = 0; w < vertexWords; ++w) {
				memcpy(p + 8 * w, &v[w], 4);
			}
			p += 8 * vertexWords;
		}
	}
	if (L->next < L->count) {
		return false;
	}
	L->next = L->count = L->globals = 0;
	L->globalDue = true;
	taLaterReady(H, L);
	for (unsigned i = 0; i < 8; ++i) {
		L->from[i] = TA_READY;  // (a state loaded may have more of them)
	}
	return true;
}

// Whether the parameters' place meets the object lists', where the order they are written in would matter
static bool taLaterMay(const struct Holly* H) {
	uint32_t words = 0, base = HOLLY_TPVR(H, PVR_TA_OL_BASE) & 0xFFFFFC, limit = HOLLY_TPVR(H, PVR_TA_OL_LIMIT) & 0xFFFFFC;
	uint32_t next = HOLLY_TPVR(H, PVR_TA_NEXT_OPB) & 0xFFFFFC, itp = HOLLY_TPVR(H, PVR_TA_ITP_CURRENT) & 0xFFFFFC;
	for (unsigned l = 0; l <= TA_LIST_PUNCH_THROUGH; ++l) {
		words += taBlockWords(H, l);
	}
	uint32_t last = base + 4 * words * HOLLY_TILES, low = base < next ? base : next, high = last > next ? last : next;
	low = limit < low ? limit : low;
	high = (limit > high ? limit : high) + 128;
	uint32_t end = HOLLY_TPVR(H, PVR_TA_ISP_LIMIT) & 0xFFFFFC;
	return high <= H->vramMask && end <= H->vramMask && (end <= low || itp >= high);
}

// The strip put off, if it can be: its n vertices' blocks follow each other, and its words are in one of
// the 32-bit path's halves
static bool taLaterPut(struct Holly* H, struct TaLater* L, uint32_t at, unsigned n, unsigned words, bool one, bool swap) {
	bool may = L->from[0] != TA_READY && L->count < L->capacity && (at & 0x3FFFFC) + 4 * words <= 0x400000;
	for (unsigned i = 1; i < n; ++i) {
		may &= L->from[i] == ((L->from[0] + i) & L->mask);
	}
	if (L->due) {
		L->may = taLaterMay(H);
		L->due = false;
	}
	if (!may || !L->may || (L->globalDue && L->globals == L->capacity)) {
		taLaterReady(H, L);
		return false;
	}
	if (L->globalDue) {
		struct TaLaterGlobal* G = &L->global[L->globals++];
		G->pcw = H->taPcw;
		G->words[0] = H->taIsp;
		G->words[1] = H->taTsp[0];
		G->words[2] = H->taTcw[0];
		G->words[3] = H->taTsp[1];
		G->words[4] = H->taTcw[1];
		memcpy(G->face, taFaces(H), sizeof(G->face));
		L->globalDue = false;
	}
	L->strips[L->count++] = (struct TaLaterStrip) { at, L->from[0], (uint16_t) (L->globals - 1), (uint8_t) n, swap, one };
	return true;
}

// The strip's vertices taken so far, as one strip of at most six triangles: stored with the global
// parameters' three words (five with two volumes: the second's TSP and texture words), and entered in
// the object list of each tile one of its triangles is in, its mask saying which. A strip length of one
// makes single triangles, entered as triangle arrays; the odd ones' first two vertices swap so that each
// faces the way the strip's first does.
// A strip's triangles (a bit each of on) into the run, each with its box of tiles: the first's item, the
// others' following, or -1
static int taRunStrip(struct Holly* H, struct HollyTaRun* M, uint32_t at, unsigned on, uint32_t entry, const struct TaStripBox* B) {
	if (!taRunRoom(H, M, 6)) {
		return -1;
	}
	struct HollyTaPoly* P = &M->polys[M->count];
	int first = (int) M->count;
	for (; on; on &= on - 1, ++P) {
		unsigned k = (unsigned) __builtin_ctz(on);
		*P = (struct HollyTaPoly) { .at = at, .k = (uint8_t) k, .bits = (entry >> 21) & 15,
			.tiles = { (uint8_t) B->x0[k], (uint8_t) B->y0[k], (uint8_t) B->x1[k], (uint8_t) B->y1[k] } };
	}
	M->count = (uint32_t) (P - M->polys);
	return first;
}

static void taStoreStrip(struct Holly* H) {
	unsigned n = H->taCount, triangles = n - 2;
	bool volumes = H->taPcw & 0x40;
	unsigned skip = taSkip(H->taPcw), vertexWords = 3 + skip * (volumes ? 2 : 1), header = volumes ? 5 : 3;
	struct TaLater* L = HOLLY_TA_LATER(H);
	int all[4] = { 64, 64, -1, -1 };
	struct TaStripBox B;
	unsigned on = taStripBox(H, triangles, &B);
	for (unsigned k = 0; k < triangles; ++k) {
		if (on & (1u << k)) {
			all[0] = B.x0[k] < all[0] ? B.x0[k] : all[0];
			all[1] = B.y0[k] < all[1] ? B.y0[k] : all[1];
			all[2] = B.x1[k] > all[2] ? B.x1[k] : all[2];
			all[3] = B.y1[k] > all[3] ? B.y1[k] : all[3];
		}
	}
	if (on) {
		// the ISP's cache is passed by for a polygon in one tile
		bool only = all[0] == all[2] && all[1] == all[3], swap = H->taStripLength == 1 && (H->taTriangles & 1);
		uint32_t to = HOLLY_TPVR(H, PVR_TA_ITP_CURRENT) & 0xFFFFFC, at = taStoreAt(H, header + vertexWords * n);
		if (at != HOLLY_TA_NONE && !(L && taLaterPut(H, L, to, n, header + vertexWords * n, only, swap))) {
			uint32_t words[5 + 8 * 11] = { H->taIsp | (only ? 1u << 21 : 0), H->taTsp[0], H->taTcw[0], H->taTsp[1], H->taTcw[1] };
			for (unsigned i = 0; i < n; ++i) {
				unsigned from = swap && i < 2 ? i ^ 1 : i;
				// (a whole one's place whatever its words, a copy of a size known: the next goes over the rest)
				memcpy(words + header + vertexWords * i, H->taVertex[from], sizeof(H->taVertex[from]));
			}
			taStoreWords(H, to, words, header + vertexWords * n);
		}
		if (at != HOLLY_TA_NONE) {
			uint32_t shadowSkip = (H->taPcw & 0x80) << 17 | skip << 21;
			taRunLayout(H, volumes, false);
			if (H->taStripLength == 1) {
				uint32_t entry = 0x80000000 | shadowSkip | at;
				taBoxEntries(H, all, entry, true, taRunPoly(H, at, 0, 1, entry));
			} else {
				unsigned across, down;
				taTiles(H, &across, &down);
				struct HollyTaRun* M = taRun(H);
				// each column's and row's triangles, so that a tile's are those of both; and the tiles that took them
				uint32_t columns[40], rows[15];
				uint64_t took[15];
				bool refused = false;
				int item = taRunStrip(H, M, at, on, shadowSkip, &B);
				memset(columns + all[0], 0, sizeof(columns[0]) * (size_t) (all[2] - all[0] + 1));
				memset(rows + all[1], 0, sizeof(rows[0]) * (size_t) (all[3] - all[1] + 1));
				for (unsigned left = on; left; left &= left - 1) {
					unsigned k = (unsigned) __builtin_ctz(left);
					for (int x = B.x0[k]; x <= B.x1[k]; ++x) {
						columns[x] |= 1u << (30 - k);
					}
					for (int y = B.y0[k]; y <= B.y1[k]; ++y) {
						rows[y] |= 1u << (30 - k);
					}
				}
				for (int y = all[1]; y <= all[3]; ++y) {
					took[y] = 0;
					for (int x = all[0]; x <= all[2]; ++x) {
						uint32_t mask = columns[x] & rows[y];
						if (!mask) {
							continue;
						}
						if (!taClipped(H, x, y) && taEntry(H, M, y * across + x, mask | shadowSkip | at, false)) {
							took[y] |= 1ull << x;
						} else {
							refused = true;
						}
					}
				}
				for (unsigned left = refused && item >= 0 ? on : 0; left; left &= left - 1, ++item) {
					// (not in every tile of its box)
					uint32_t bit = 1u << (30 - __builtin_ctz(left));
					uint8_t tiles[4] = { 0xFF, 0xFF, 0, 0 };
					for (int y = all[1]; y <= all[3]; ++y) {
						for (int x = all[0]; x <= all[2]; ++x) {
							if ((columns[x] & rows[y] & bit) && (took[y] >> x & 1)) {
								taTileInto(tiles, x, y);
							}
						}
					}
					taRunTiles(M, item, tiles);
				}
			}
		}
	}
	H->taTriangles += triangles;
	// the next strip goes on from the last two vertices
	if (!L || L->from[n - 2] == TA_READY || L->from[n - 1] == TA_READY) {
		memmove(H->taVertex[0], H->taVertex[n - 2], sizeof(H->taVertex[0]) * 2);
	}
	if (L) {
		L->from[0] = L->from[n - 2];
		L->from[1] = L->from[n - 1];
	}
	H->taX[0] = H->taX[n - 2];
	H->taX[1] = H->taX[n - 1];
	H->taY[0] = H->taY[n - 2];
	H->taY[1] = H->taY[n - 1];
	H->taCount = 2;
}

// A polygon's vertex into the strip
static void taPolygonVertex(struct Holly* H, const uint32_t* p) {
	struct TaLater* L = HOLLY_TA_LATER(H);
	H->taX[H->taCount] = taFloat(p[1]);
	H->taY[H->taCount] = taFloat(p[2]);
	if (L && p != H->taParam) {
		L->from[H->taCount] = (uint32_t) (p - L->blocks[0]) / 8;
	} else {
		if (L) {
			L->from[H->taCount] = TA_READY;
		}
		taVertexWords(H->taPcw, taFaces(H), p, H->taVertex[H->taCount]);
	}
	++H->taCount;
	bool end = p[0] & 0x10000000;
	if (H->taCount == H->taStripLength + 2 || end) {
		if (H->taCount >= 3) {
			taStoreStrip(H);
		}
		if (end) {
			H->taCount = 0;
			H->taTriangles = 0;
		}
	}
}

// A sprite's four corners: a quad, A, B and C with X, Y, Z and UVs, D with X and Y (the renderer makes
// the rest of D from the others' plane); each with the sprite's colours.
static void taSprite(struct Holly* H, const uint32_t* p) {
	bool textured = H->taPcw & 8, offset = textured && (H->taPcw & 4);
	unsigned skip = textured ? 2 + offset : 1, vertexWords = 3 + skip;
	uint32_t words[3 + 4 * 6] = { H->taIsp, H->taTsp[0], H->taTcw[0] };
	float x[4], y[4];
	for (unsigned c = 0; c < 4; ++c) {
		uint32_t* v = words + 3 + vertexWords * c;
		if (c < 3) {
			memcpy(v, p + 1 + 3 * c, 12);
		} else {
			v[0] = p[10];
			v[1] = p[11];
			v[2] = 0;
		}
		x[c] = taFloat(v[0]);
		y[c] = taFloat(v[1]);
		unsigned w = 3;
		if (textured) {
			v[w++] = c < 3 ? p[13 + c] : 0;
		}
		v[w++] = H->taSpriteBase;
		if (offset) {
			v[w++] = H->taSpriteOffset;
		}
	}
	int box[4];
	if (!taBox(H, x, y, 4, box)) {
		return;
	}
	words[0] |= box[0] == box[2] && box[1] == box[3] ? 1u << 21 : 0;
	uint32_t at = taStore(H, words, 3 + 4 * vertexWords);
	if (at != HOLLY_TA_NONE) {
		uint32_t entry = 0xA0000000 | (H->taPcw & 0x80) << 17 | skip << 21 | at;
		taRunLayout(H, false, false);
		taBoxEntries(H, box, entry, true, taRunPoly(H, at, 0, 2, entry));
	}
}

// A modifier volume's triangle: stored as the instruction word, two words unused and the three corners,
// entered as a triangle array in the tiles it covers. The volume's last (its instruction in bits 29-31:
// 1 inside, 2 outside) goes into every tile the volume covers, so that each closes the volume.
static void taVolumeTriangle(struct Holly* H, const uint32_t* p) {
	uint32_t words[12] = { H->taIsp, 0, 0 };
	memcpy(words + 3, p + 1, 36);
	float x[3] = { taFloat(p[1]), taFloat(p[4]), taFloat(p[7]) }, y[3] = { taFloat(p[2]), taFloat(p[5]), taFloat(p[8]) };
	int box[4];
	bool on = taBox(H, x, y, 3, box);
	if (on) {
		if (H->taVolume[0] < 0) {
			for (unsigned i = 0; i < 4; ++i) {
				H->taVolume[i] = box[i];
			}
		} else {
			H->taVolume[0] = box[0] < H->taVolume[0] ? box[0] : H->taVolume[0];
			H->taVolume[1] = box[1] < H->taVolume[1] ? box[1] : H->taVolume[1];
			H->taVolume[2] = box[2] > H->taVolume[2] ? box[2] : H->taVolume[2];
			H->taVolume[3] = box[3] > H->taVolume[3] ? box[3] : H->taVolume[3];
		}
	}
	if (H->taIsp >> 29) {
		on = H->taVolume[0] >= 0;
		for (unsigned i = 0; i < 4; ++i) {
			box[i] = H->taVolume[i];
		}
		H->taVolume[0] = -1;
	}
	if (!on) {
		return;
	}
	uint32_t at = taStore(H, words, 12);
	if (at != HOLLY_TA_NONE) {
		taRunLayout(H, false, true);
		taBoxEntries(H, box, 0x80000000 | at, true, taRunPoly(H, at, 0, 1, 0x80000000));
	}
}

static void hollyTaParameter(struct Holly* H, const uint32_t* block) {
	const uint32_t* p = block;
	if (H->taHalf) {
		memcpy(H->taParam + 8, block, 32);
		H->taHalf = false;
		p = H->taParam;
	} else if (taLong(H, block[0])) {
		memcpy(H->taParam, block, 32);
		H->taHalf = true;
		return;
	}
	uint32_t pcw = p[0];
	unsigned type = pcw >> 29;
	if (type != 7 && H->taCount) {
		// a strip that didn't end: dropped, and the illegal parameter error
		H->taCount = 0;
		H->taTriangles = 0;
		HOLLY_TA_RAISE(H, TA_ERROR_ILLEGAL);
	}
	switch (type) {
	case 0: taEndList(H, pcw); return;
	case 1:
		// the user tile clip: the tiles, x and y least and most
		H->taClip[0] = p[4] & 0x3F;
		H->taClip[1] = p[5] & 0xF;
		H->taClip[2] = p[6] & 0x3F;
		H->taClip[3] = p[7] & 0xF;
		return;
	case 2: {
		// an object list set: an entry the CPU made, put into the tiles of the box it gives
		if (H->taList == TA_LIST_NONE) {
			taBeginList(H, (pcw >> 24) & 7);
		}
		unsigned across, down;
		taTiles(H, &across, &down);
		int box[4] = { p[4] & 0x3F, p[5] & 0xF, p[6] & 0x3F, p[7] & 0xF };
		box[2] = box[2] >= (int) across ? (int) across - 1 : box[2];
		box[3] = box[3] >= (int) down ? (int) down - 1 : box[3];
		++H->taPolygons;
		struct HollyTaRun* M = taRun(H);
		if (M && M->usable) {
			M->usable = false;  // (an entry the walk would take as it finds it)
			++HOLLY_TA_RUNS(H)->why[HOLLY_WHY_SET];
		}
		taBoxEntries(H, box, p[1], false, -1);
		return;
	}
	case 4:
	case 5:
		if (H->taList == TA_LIST_NONE) {
			taBeginList(H, (pcw >> 24) & 7);  // the list's first polygon picks it
		}
		taGlobal(H, p);
		return;
	case 7:
		if (H->taList == TA_LIST_NONE) {
			return;
		}
		switch (H->taVertexKind) {
		case TA_VERTEX_POLYGON: taPolygonVertex(H, p); break;
		case TA_VERTEX_SPRITE: taSprite(H, p); break;
		case TA_VERTEX_VOLUME: taVolumeTriangle(H, p); break;
		}
		return;
	}
	// 3 and 6 aren't parameters: the manual names no error for them (docs/OPEN.md 19)
}

// ---- Where the parameters go, ahead of all of it

// TA_ITP_CURRENT only goes by which polygons are in some tile and by their sizes. The tile accelerator's
// thread (ta-thread.inc) works it out for the blocks it has been given before it does the rest of their
// work: games read it at each list's end, and would wait for all of that. What it takes, as struct Holly
// keeps it, and the registers' copies; itp what TA_ITP_CURRENT will be.
struct TaPlace {
	uint32_t itp, base, limit, global;  // (TA_ISP_BASE, TA_ISP_LIMIT and TA_GLOB_TILE_CLIP)
	uint32_t pcw, isp;
	uint8_t list, kind, stripLength, clipMode, clip[4], count;
	bool half;
	int8_t volume[4];
	// The strip's vertices, and a bit for each: those in a tile, and those that are a NaN; the edges, in
	// pixels, a vertex is in some tile between
	unsigned in, odd;
	float x[8], y[8], low[2], high[2];
	uint32_t param[16];
};

static void taPlaceEdges(struct TaPlace* P) {
	unsigned across, down;
	taTilesOf(P->global, &across, &down);
	unsigned low[2] = { 0, 0 }, high[2] = { across, down };
	if (P->clipMode == 2) {
		for (unsigned i = 0; i < 2; ++i) {
			low[i] = P->clip[i];
			high[i] = high[i] < P->clip[2 + i] + 1u ? high[i] : P->clip[2 + i] + 1u;
		}
	}
	for (unsigned i = 0; i < 2; ++i) {
		P->low[i] = 32 * low[i];
		P->high[i] = 32 * high[i];
	}
}

// As the accelerator is, all it was given done
static void taPlaceFrom(struct TaPlace* P, const struct Holly* H) {
	P->itp = HOLLY_TPVR(H, PVR_TA_ITP_CURRENT);
	P->base = HOLLY_TPVR(H, PVR_TA_ISP_BASE);
	P->limit = HOLLY_TPVR(H, PVR_TA_ISP_LIMIT);
	P->global = HOLLY_TPVR(H, PVR_TA_GLOB_TILE_CLIP);
	P->pcw = H->taPcw;
	P->isp = H->taIsp;
	P->list = H->taList;
	P->kind = H->taVertexKind;
	P->stripLength = H->taStripLength;
	P->clipMode = H->taClipMode;
	memcpy(P->clip, H->taClip, sizeof(P->clip));
	P->count = H->taCount;
	P->half = H->taHalf;
	memcpy(P->volume, H->taVolume, sizeof(P->volume));
	memcpy(P->x, H->taX, sizeof(P->x));
	memcpy(P->y, H->taY, sizeof(P->y));
	memcpy(P->param, H->taParam, 32);
	P->in = P->odd = 0;
	for (unsigned i = 0; i < P->count; ++i) {
		P->odd |= (unsigned) (P->x[i] != P->x[i] || P->y[i] != P->y[i]) << i;
	}
	taPlaceEdges(P);
}

static void taPlaceRegister(struct TaPlace* P, uint32_t r, uint32_t v) {
	switch (r) {
	case PVR_TA_ISP_BASE: P->base = v; break;
	case PVR_TA_ISP_LIMIT: P->limit = v; break;
	case PVR_TA_GLOB_TILE_CLIP:
		P->global = v;
		P->in = 0;  // (the strip's vertices so far are looked at again)
		taPlaceEdges(P);
		break;
	}
}

static void taPlaceStrobe(struct TaPlace* P, uint32_t r) {
	P->list = TA_LIST_NONE;
	P->half = false;
	P->count = 0;
	P->in = P->odd = 0;
	P->volume[0] = -1;
	if (r == PVR_SOFTRESET) {
		P->stripLength = 1;
		P->clipMode = 0;
		taPlaceEdges(P);
	} else if (r != PVR_TA_LIST_CONT) {
		P->itp = P->base;
	}
}

static inline void taPlaceStore(struct TaPlace* P, unsigned n) {
	uint32_t at = P->itp & 0xFFFFFC;
	P->itp = at + 4 * n > (P->limit & 0xFFFFFC) ? P->itp : at + 4 * n;
}

static void taPlaceVertex(struct TaPlace* P, const uint32_t* p) {
	unsigned c = P->count++;
	float x = taFloat(p[1]), y = taFloat(p[2]);
	P->x[c] = x;
	P->y[c] = y;
	P->in |= (unsigned) ((x >= P->low[0]) & (x < P->high[0]) & (y >= P->low[1]) & (y < P->high[1])) << c;
	P->odd |= (unsigned) ((x != x) | (y != y)) << c;
	bool end = p[0] & 0x10000000;
	unsigned n = P->count;
	if (n != P->stripLength + 2u && !end) {
		return;
	}
	if (n >= 3) {
		// (a vertex in a tile puts its triangles in it, but for a NaN among them)
		bool on = P->in && !P->odd;
		int box[4];
		for (unsigned k = 0; k < n - 2 && !on; ++k) {
			on = taBoxIn(P->global, P->clipMode, P->clip, P->x + k, P->y + k, 3, box);
		}
		if (on) {
			bool volumes = P->pcw & 0x40;
			taPlaceStore(P, (volumes ? 5 : 3) + (3 + taSkip(P->pcw) * (volumes ? 2 : 1)) * n);
		}
		P->x[0] = P->x[n - 2];
		P->x[1] = P->x[n - 1];
		P->y[0] = P->y[n - 2];
		P->y[1] = P->y[n - 1];
		P->in = P->in >> (n - 2);
		P->odd = P->odd >> (n - 2);
		P->count = 2;
	}
	if (end) {
		P->count = 0;
		P->in = P->odd = 0;
	}
}

// taSprite()'s and taVolumeTriangle()'s
static void taPlaceSprite(struct TaPlace* P, const uint32_t* p) {
	float x[4] = { taFloat(p[1]), taFloat(p[4]), taFloat(p[7]), taFloat(p[10]) };
	float y[4] = { taFloat(p[2]), taFloat(p[5]), taFloat(p[8]), taFloat(p[11]) };
	bool textured = P->pcw & 8, offset = textured && (P->pcw & 4);
	int box[4];
	if (taBoxIn(P->global, P->clipMode, P->clip, x, y, 4, box)) {
		taPlaceStore(P, 3 + 4 * (3 + (textured ? 2 + offset : 1)));
	}
}

static void taPlaceVolume(struct TaPlace* P, const uint32_t* p) {
	float x[3] = { taFloat(p[1]), taFloat(p[4]), taFloat(p[7]) }, y[3] = { taFloat(p[2]), taFloat(p[5]), taFloat(p[8]) };
	int box[4];
	bool on = taBoxIn(P->global, P->clipMode, P->clip, x, y, 3, box);
	// (of the volume's box only whether there is one matters)
	P->volume[0] = on ? 0 : P->volume[0];
	if (P->isp >> 29) {
		on = P->volume[0] >= 0;
		P->volume[0] = -1;
	}
	if (on) {
		taPlaceStore(P, 12);
	}
}

// hollyTaParameter() as far as TA_ITP_CURRENT goes
static inline void taPlaceParameter(struct TaPlace* P, const uint32_t* block) {
	const uint32_t* p = block;
	if (P->half) {
		memcpy(P->param + 8, block, 32);
		P->half = false;
		p = P->param;
	} else if (taLongOf(P->list, P->kind, P->pcw, block[0])) {
		memcpy(P->param, block, 32);
		P->half = true;
		return;
	}
	uint32_t pcw = p[0];
	unsigned type = pcw >> 29;
	if (type == 7) {
		if (P->list != TA_LIST_NONE) {
			switch (P->kind) {
			case TA_VERTEX_POLYGON: taPlaceVertex(P, p); break;
			case TA_VERTEX_SPRITE: taPlaceSprite(P, p); break;
			case TA_VERTEX_VOLUME: taPlaceVolume(P, p); break;
			}
		}
		return;
	}
	P->count = 0;
	P->in = P->odd = 0;
	if (type == 0) {
		P->list = TA_LIST_NONE;
	} else if (type == 1) {
		P->clip[0] = p[4] & 0x3F;
		P->clip[1] = p[5] & 0xF;
		P->clip[2] = p[6] & 0x3F;
		P->clip[3] = p[7] & 0xF;
		taPlaceEdges(P);
	} else if (type == 2 || type == 4 || type == 5) {
		if (P->list == TA_LIST_NONE) {
			P->list = (pcw >> 24) & 7;
			P->volume[0] = -1;
		}
		if (type == 2) {
			return;
		}
		static const uint8_t stripLength[4] = { 1, 2, 4, 6 };
		if (pcw & 0x00800000) {
			P->stripLength = stripLength[(pcw >> 18) & 3];
		}
		P->clipMode = (pcw >> 16) & 3;
		P->pcw = pcw;
		P->isp = p[1];
		P->kind = P->list == TA_LIST_OPAQUE_MODIFIER || P->list == TA_LIST_TRANSLUCENT_MODIFIER ? TA_VERTEX_VOLUME
		          : type == 5 ? TA_VERTEX_SPRITE : TA_VERTEX_POLYGON;
		taPlaceEdges(P);
	}
}

// ---- The YUV converter
//
// A movie's pictures come to H'10800000 a macroblock of 16 by 16 pixels at a time and go into texture
// memory as YUV422 texels (each pair of pixels U and its first Y, then V and its second Y), from
// TA_YUV_TEX_BASE (a 64-bit path offset). TA_YUV_TEX_CTRL: bits 0-5 the macroblocks across less one,
// bits 8-13 those down less one, bit 16 each macroblock a 16 by 16 texture of its own (one after another)
// rather than one picture of them all, bit 24 the macroblocks YUV422 (512 bytes: U and V 8 by 16, then
// four 8 by 8 blocks of Y, left to right and top to bottom) rather than YUV420 (384 bytes: U and V 8 by
// 8, then the Y). TA_YUV_TEX_CNT counts the macroblocks done, and the last of the picture raises the
// interrupt; another macroblock then begins a picture again, as writing TA_YUV_TEX_BASE or
// TA_YUV_TEX_CTRL does.

static void taYuvStart(struct Holly* H) {
	H->yuvFill = 0;
	HOLLY_PVR(H, PVR_TA_YUV_TEX_CNT) = 0;
}

static void taYuvMacroblock(struct Holly* H) {
	uint32_t ctrl = HOLLY_PVR(H, PVR_TA_YUV_TEX_CTRL), across = (ctrl & 63) + 1, down = ((ctrl >> 8) & 63) + 1;
	uint32_t n = HOLLY_PVR(H, PVR_TA_YUV_TEX_CNT);
	if (n >= across * down) {
		n = 0;
	}
	bool own = ctrl & 0x10000, full = ctrl & 0x1000000;
	// where its top left goes, and the bytes from one line to the next
	uint32_t width = own ? 16 : 16 * across;
	uint32_t at = HOLLY_PVR(H, PVR_TA_YUV_TEX_BASE) + (own ? 512 * n : 2 * (16 * width * (n / across) + 16 * (n % across)));
	const uint8_t* b = H->yuvBlock;
	unsigned chroma = full ? 128 : 64, luma = 2 * chroma;
	for (unsigned y = 0; y < 16; ++y) {
		uint32_t line = at + 2 * width * y;
		for (unsigned x = 0; x < 16; ++x) {
			unsigned c = (full ? y : y / 2) * 8 + x / 2;
			uint8_t lum = b[luma + ((y / 8) * 2 + x / 8) * 64 + (y % 8) * 8 + x % 8];
			uint32_t to = (line + 2 * x) & H->vramMask;
			H->vram[to] = b[(x & 1 ? chroma : 0) + c];
			H->vram[to + 1] = lum;
		}
		HOLLY_VRAM_WRITTEN(H, line & H->vramMask);
		HOLLY_VRAM_WRITTEN(H, (line + 31) & H->vramMask);
	}
	HOLLY_PVR(H, PVR_TA_YUV_TEX_CNT) = ++n;
	if (n == across * down) {
		hollyRaise(H, HOLLY_INT_YUV);
	}
}

static void taYuvInput(struct Holly* H, const uint32_t* block) {
	unsigned size = HOLLY_PVR(H, PVR_TA_YUV_TEX_CTRL) & 0x1000000 ? 512 : 384;
	memcpy(H->yuvBlock + H->yuvFill, block, 32);
	H->yuvFill += 32;
	if (H->yuvFill >= size) {
		H->yuvFill = 0;
		taYuvMacroblock(H);
	}
}

// 32 bytes for the tile accelerator's area at address a: its FIFO (H'10000000-H'107FFFFF, and the copy
// at H'12000000), the YUV converter (H'10800000), or the direct paths to texture memory
// (H'11000000 and H'13000000: SB_LMMODE0 and SB_LMMODE1 pick the 64-bit path or the 32-bit one).
static void hollyTaInput(struct Holly* H, uint32_t a, const uint32_t* block) {
	if (a & 0x01000000) {
		bool path32 = HOLLY_SB(H, (a & 0x02000000) ? SB_LMMODE1 : SB_LMMODE0) & 1;
		for (unsigned i = 0; i < 8; ++i) {
			uint32_t offset = (a + 4 * i) & H->vramMask, at = path32 ? hollyVram32(offset) : offset;
			memcpy(H->vram + at, &block[i], 4);
			HOLLY_VRAM_WRITTEN(H, at);
		}
	} else if (a & 0x00800000) {
		taYuvInput(H, block);
	} else if (!HOLLY_TA_FEED(H, block)) {
		hollyTaParameter(H, block);
	}
}

// The CPU writing the area a word at a time: the FIFO and the YUV converter take 32 bytes together.
static void hollyTaWrite(struct Holly* H, uint32_t a, unsigned size, uint32_t v) {
	if (a & 0x01000000) {
		bool path32 = HOLLY_SB(H, (a & 0x02000000) ? SB_LMMODE1 : SB_LMMODE0) & 1;
		uint32_t offset = a & H->vramMask, at = path32 ? hollyVram32(offset) : offset;
		memcpy(H->vram + at, &v, size);
		HOLLY_VRAM_WRITTEN(H, at);
		return;
	}
	H->taBlock[H->taFill++] = v;
	if (H->taFill == 8) {
		H->taFill = 0;
		hollyTaInput(H, a & ~31u, H->taBlock);
	}
}
