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
	memcpy(&v, H->vram + hollyVram32(a & (HOLLY_VRAM_SIZE - 4)), 4);
	return v;
}

static inline void taWrite(struct Holly* H, uint32_t a, uint32_t v) {
	memcpy(H->vram + hollyVram32(a & (HOLLY_VRAM_SIZE - 4)), &v, 4);
}

static void hollyTaReset(struct Holly* H) {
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
	H->taList = TA_LIST_NONE;
	H->taHalf = false;
	H->taCount = 0;
	H->taTriangles = 0;
	H->taVolume[0] = -1;
	if (!carryOn) {
		HOLLY_PVR(H, PVR_TA_NEXT_OPB) = HOLLY_PVR(H, PVR_TA_NEXT_OPB_INIT);
		HOLLY_PVR(H, PVR_TA_ITP_CURRENT) = HOLLY_PVR(H, PVR_TA_ISP_BASE);
	}
}

// ---- The object lists

// The tiles across and down (TA_GLOB_TILE_CLIP: the last tile's x in bits 0-5, y in 16-19)
static void taTiles(const struct Holly* H, unsigned* across, unsigned* down) {
	uint32_t clip = HOLLY_PVR(H, PVR_TA_GLOB_TILE_CLIP);
	*across = (clip & 0x3F) + 1;
	*down = ((clip >> 16) & 0xF) + 1;
	*across = *across > 40 ? 40 : *across;
	*down = *down > 15 ? 15 : *down;
}

// A list's object pointer blocks in words (TA_ALLOC_CTRL: two bits a list, 0 for none, then 8, 16 or 32)
static unsigned taBlockWords(const struct Holly* H, unsigned list) {
	unsigned code = list <= TA_LIST_PUNCH_THROUGH ? (HOLLY_PVR(H, PVR_TA_ALLOC_CTRL) >> (4 * list)) & 3 : 0;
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
	uint32_t base = HOLLY_PVR(H, PVR_TA_OL_BASE) & 0xFFFFFC;
	for (unsigned t = 0; t < across * down; ++t) {
		H->taNext[t] = base + (before * across * down + size * t) * 4;
		H->taPrev[t] = HOLLY_TA_NONE;
		H->taSerial[t] = HOLLY_TA_NONE;
		H->taRoom[t] = size ? size - 1 : HOLLY_TA_FULL;
		HOLLY_PVR(H, PVR_TA_OL_POINTERS + 4 * t) = 0;
	}
}

// An entry in tile t's object list. A triangle or quad array right after the same tile's array of the
// polygon before it, with the same shadow and size, is counted into that array, up to 16 polygons.
// A block holds its size less one entries, the last word linking to the next block from TA_NEXT_OPB.
static void taEntry(struct Holly* H, unsigned t, uint32_t entry, bool array) {
	if (H->taRoom[t] == HOLLY_TA_FULL) {
		return;
	}
	if (array && H->taPrev[t] != HOLLY_TA_NONE && H->taSerial[t] + 1 == H->taPolygons) {
		uint32_t prev = taRead(H, H->taPrev[t]);
		if ((prev & 0xE1E00000) == (entry & 0xE1E00000) && (prev & 0x1E000000) != 0x1E000000) {
			taWrite(H, H->taPrev[t], prev + 0x02000000);
			H->taSerial[t] = H->taPolygons;
			return;
		}
	}
	if (H->taRoom[t] == 0) {
		// a new block: TA_NEXT_OPB moves up a block, or down with TA_ALLOC_CTRL's OPB_Mode (bit 20)
		uint32_t size = 4 * taBlockWords(H, H->taList), block = HOLLY_PVR(H, PVR_TA_NEXT_OPB) & 0xFFFFFC;
		uint32_t limit = HOLLY_PVR(H, PVR_TA_OL_LIMIT) & 0xFFFFFC;
		bool downward = HOLLY_PVR(H, PVR_TA_ALLOC_CTRL) & 0x100000;
		block = downward ? block - size : block;
		if (downward ? block < limit : block + size > limit) {
			taWrite(H, H->taNext[t], 0xF0000000);  // the tile's list ends there
			H->taRoom[t] = HOLLY_TA_FULL;
			hollyRaise(H, TA_ERROR_OL_LIMIT);
			return;
		}
		HOLLY_PVR(H, PVR_TA_NEXT_OPB) = downward ? block : block + size;
		taWrite(H, H->taNext[t], 0xE0000000 | block);
		H->taNext[t] = block;
		H->taRoom[t] = size / 4 - 1;
	}
	taWrite(H, H->taNext[t], entry);
	H->taPrev[t] = H->taNext[t];
	H->taNext[t] += 4;
	--H->taRoom[t];
	H->taSerial[t] = H->taPolygons;
	HOLLY_PVR(H, PVR_TA_OL_POINTERS + 4 * t) = 0x80000000 | (H->taNext[t] & 0xFFFFFC);
}

// The end of a list: an end in every tile's object list, and the list's interrupt.
static void taEndList(struct Holly* H) {
	static const uint16_t listEnd[5] = { HOLLY_INT_OPAQUE, HOLLY_INT_OPAQUE_MODIFIER, HOLLY_INT_TRANSLUCENT, HOLLY_INT_TRANSLUCENT_MODIFIER, HOLLY_INT_PUNCH_THROUGH };
	if (H->taList == TA_LIST_NONE) {
		return;
	}
	unsigned across, down;
	taTiles(H, &across, &down);
	for (unsigned t = 0; t < across * down; ++t) {
		if (H->taRoom[t] != HOLLY_TA_FULL) {
			taWrite(H, H->taNext[t], 0xF0000000);
		}
	}
	if (H->taList <= TA_LIST_PUNCH_THROUGH) {
		hollyRaise(H, listEnd[H->taList]);
	}
	H->taList = TA_LIST_NONE;
}

// The tile a pixel coordinate is in, its integer part taken (-1 left of or above the screen)
static int taTile(float v) {
	if (v != v || v <= -1.0f) {
		return -1;
	}
	return v >= 4096.0f ? 128 : (int) v >> 5;
}

// The tiles (x and y least, x and y most) the box around n points covers, in the global tile clip and
// in the user clip when that is inside; false for none.
static bool taBox(const struct Holly* H, const float* x, const float* y, unsigned n, int box[4]) {
	float x0 = x[0], x1 = x[0], y0 = y[0], y1 = y[0];
	for (unsigned i = 1; i < n; ++i) {
		x0 = x[i] < x0 ? x[i] : x0;
		x1 = x[i] > x1 ? x[i] : x1;
		y0 = y[i] < y0 ? y[i] : y0;
		y1 = y[i] > y1 ? y[i] : y1;
	}
	unsigned across, down;
	taTiles(H, &across, &down);
	box[0] = taTile(x0) < 0 ? 0 : taTile(x0);
	box[1] = taTile(y0) < 0 ? 0 : taTile(y0);
	box[2] = taTile(x1) >= (int) across ? (int) across - 1 : taTile(x1);
	box[3] = taTile(y1) >= (int) down ? (int) down - 1 : taTile(y1);
	if (H->taClipMode == 2) {
		box[0] = box[0] < H->taClip[0] ? H->taClip[0] : box[0];
		box[1] = box[1] < H->taClip[1] ? H->taClip[1] : box[1];
		box[2] = box[2] > H->taClip[2] ? H->taClip[2] : box[2];
		box[3] = box[3] > H->taClip[3] ? H->taClip[3] : box[3];
	}
	return box[0] <= box[2] && box[1] <= box[3];
}

// A tile the user clip leaves out when it is outside
static bool taClipped(const struct Holly* H, int x, int y) {
	return H->taClipMode == 3 && x >= H->taClip[0] && x <= H->taClip[2] && y >= H->taClip[1] && y <= H->taClip[3];
}

static void taBoxEntries(struct Holly* H, const int box[4], uint32_t entry, bool array) {
	unsigned across, down;
	taTiles(H, &across, &down);
	for (int y = box[1]; y <= box[3]; ++y) {
		for (int x = box[0]; x <= box[2]; ++x) {
			if (!taClipped(H, x, y)) {
				taEntry(H, y * across + x, entry, array);
			}
		}
	}
}

// ---- The parameters

// Stores a polygon's n words of parameters at TA_ITP_CURRENT: where they went, as an object list gives
// it (words from the megabyte TA_ISP_BASE is in, as PARAM_BASE gives it to the renderer), or
// HOLLY_TA_NONE when they would pass TA_ISP_LIMIT.
static uint32_t taStore(struct Holly* H, const uint32_t* words, unsigned n) {
	uint32_t at = HOLLY_PVR(H, PVR_TA_ITP_CURRENT) & 0xFFFFFC;
	if (at + 4 * n > (HOLLY_PVR(H, PVR_TA_ISP_LIMIT) & 0xFFFFFC)) {
		hollyRaise(H, TA_ERROR_ISP_LIMIT);
		return HOLLY_TA_NONE;
	}
	for (unsigned i = 0; i < n; ++i) {
		taWrite(H, at + 4 * i, words[i]);
	}
	HOLLY_PVR(H, PVR_TA_ITP_CURRENT) = at + 4 * n;
	++H->taPolygons;
	return ((at - (HOLLY_PVR(H, PVR_TA_ISP_BASE) & 0xF00000)) >> 2) & 0x1FFFFF;
}

// A colour's channel from a float: 0 to 1 as 0 to 255, the fraction dropped
static uint32_t taByte(float f) {
	return f > 0 ? f < 1 ? (uint32_t) (f * 255) : 255 : 0;
}

// Floating colour, alpha, red, green, blue, packed
static uint32_t taArgb(const uint32_t* c) {
	return taByte(taFloat(c[0])) << 24 | taByte(taFloat(c[1])) << 16 | taByte(taFloat(c[2])) << 8 | taByte(taFloat(c[3]));
}

// Intensity: the face colour's red, green and blue times the vertex's intensity, its alpha as it is
static uint32_t taIntensity(const uint32_t face[4], uint32_t intensity) {
	float i = taFloat(intensity);
	return taByte(taFloat(face[0])) << 24 | taByte(taFloat(face[1]) * i) << 16 | taByte(taFloat(face[2]) * i) << 8 | taByte(taFloat(face[3]) * i);
}

// A polygon's skip, its vertex's words beyond X, Y and Z for one volume (§3.7.8): the base colour, the
// UVs if textured (one word for 16-bit), the offset colour if textured with one.
static unsigned taSkip(uint32_t pcw) {
	return pcw & 8 ? (pcw & 1 ? 2 : 3) + ((pcw >> 2) & 1) : 1;
}

// A global parameter: what the vertices after it are.
static void taGlobal(struct Holly* H, const uint32_t* p) {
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
static bool taLong(const struct Holly* H, uint32_t pcw) {
	unsigned type = pcw >> 29, list = H->taList == TA_LIST_NONE ? (pcw >> 24) & 7 : H->taList;
	bool modifier = list == TA_LIST_OPAQUE_MODIFIER || list == TA_LIST_TRANSLUCENT_MODIFIER;
	if (type == 4 && !modifier) {
		unsigned colour = (pcw >> 4) & 3;
		return colour == 2 && ((pcw & 0x40) || (pcw & 0xC) == 0xC);
	}
	if (type == 7 && H->taList != TA_LIST_NONE) {
		if (H->taVertexKind != TA_VERTEX_POLYGON) {
			return true;
		}
		return (H->taPcw & 8) && (((H->taPcw >> 4) & 3) == 1 || (H->taPcw & 0x40));
	}
	return false;
}

// The strip's vertices taken so far, as one strip of at most six triangles: stored with the global
// parameters' three words (five with two volumes: the second's TSP and texture words), and entered in
// the object list of each tile one of its triangles is in, its mask saying which. A strip length of one
// makes single triangles, entered as triangle arrays; the odd ones' first two vertices swap so that each
// faces the way the strip's first does.
static void taStoreStrip(struct Holly* H) {
	unsigned n = H->taCount, triangles = n - 2;
	bool volumes = H->taPcw & 0x40;
	unsigned skip = taSkip(H->taPcw), vertexWords = 3 + skip * (volumes ? 2 : 1), header = volumes ? 5 : 3;
	int box[6][4], all[4] = { 64, 64, -1, -1 };
	bool on[6], any = false;
	for (unsigned k = 0; k < triangles; ++k) {
		on[k] = taBox(H, H->taX + k, H->taY + k, 3, box[k]);
		if (on[k]) {
			any = true;
			all[0] = box[k][0] < all[0] ? box[k][0] : all[0];
			all[1] = box[k][1] < all[1] ? box[k][1] : all[1];
			all[2] = box[k][2] > all[2] ? box[k][2] : all[2];
			all[3] = box[k][3] > all[3] ? box[k][3] : all[3];
		}
	}
	if (any) {
		uint32_t words[5 + 8 * 11];
		// the ISP's cache is passed by for a polygon in one tile
		words[0] = H->taIsp | (all[0] == all[2] && all[1] == all[3] ? 1u << 21 : 0);
		words[1] = H->taTsp[0];
		words[2] = H->taTcw[0];
		words[3] = H->taTsp[1];
		words[4] = H->taTcw[1];
		bool swap = H->taStripLength == 1 && (H->taTriangles & 1);
		for (unsigned i = 0; i < n; ++i) {
			unsigned from = swap && i < 2 ? i ^ 1 : i;
			memcpy(words + header + vertexWords * i, H->taVertex[from], 4 * vertexWords);
		}
		uint32_t at = taStore(H, words, header + vertexWords * n);
		if (at != HOLLY_TA_NONE) {
			uint32_t shadowSkip = (H->taPcw & 0x80) << 17 | skip << 21;
			if (H->taStripLength == 1) {
				taBoxEntries(H, box[0], 0x80000000 | shadowSkip | at, true);
			} else {
				unsigned across, down;
				taTiles(H, &across, &down);
				for (int y = all[1]; y <= all[3]; ++y) {
					for (int x = all[0]; x <= all[2]; ++x) {
						uint32_t mask = 0;
						for (unsigned k = 0; k < triangles; ++k) {
							if (on[k] && x >= box[k][0] && x <= box[k][2] && y >= box[k][1] && y <= box[k][3]) {
								mask |= 1u << (30 - k);
							}
						}
						if (mask && !taClipped(H, x, y)) {
							taEntry(H, y * across + x, mask | shadowSkip | at, false);
						}
					}
				}
			}
		}
	}
	H->taTriangles += triangles;
	// the next strip goes on from the last two vertices
	memmove(H->taVertex[0], H->taVertex[n - 2], sizeof(H->taVertex[0]) * 2);
	H->taX[0] = H->taX[n - 2];
	H->taX[1] = H->taX[n - 1];
	H->taY[0] = H->taY[n - 2];
	H->taY[1] = H->taY[n - 1];
	H->taCount = 2;
}

// A polygon's vertex (vertex types 0-14), into the strip as it goes into memory: X, Y and Z, then for
// each volume the UVs if textured, the base colour and the offset colour if textured with one.
static void taPolygonVertex(struct Holly* H, const uint32_t* p) {
	uint32_t pcw = H->taPcw, *v = H->taVertex[H->taCount];
	bool textured = pcw & 8, offset = textured && (pcw & 4), uv16 = pcw & 1, volumes = pcw & 0x40;
	unsigned colour = (pcw >> 4) & 3, w = 3;
	memcpy(v, p + 1, 12);
	H->taX[H->taCount] = taFloat(p[1]);
	H->taY[H->taCount] = taFloat(p[2]);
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
			base = colour == 0 ? p[4 + vol] : taIntensity(H->taFace[vol], p[4 + vol]);  // types 9 and 10
		} else if (colour == 1) {
			base = taArgb(textured ? p + 8 : p + 4);  // types 1, 5 and 6
			off = textured ? taArgb(p + 12) : 0;
		} else if (colour == 0) {
			base = p[textured ? at + 2 : 6];  // types 0, 3, 4, 11 and 12
			off = p[at + 3];
		} else {
			base = taIntensity(H->taFace[vol], p[textured ? at + 2 : 6]);  // types 2, 7, 8, 13 and 14
			off = taIntensity(H->taFaceOffset, p[at + 3]);
		}
		v[w++] = base;
		if (offset) {
			v[w++] = off;
		}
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
		taBoxEntries(H, box, 0xA0000000 | (H->taPcw & 0x80) << 17 | skip << 21 | at, true);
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
		taBoxEntries(H, box, 0x80000000 | at, true);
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
		hollyRaise(H, TA_ERROR_ILLEGAL);
	}
	switch (type) {
	case 0: taEndList(H); return;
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
		taBoxEntries(H, box, p[1], false);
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

// 32 bytes for the tile accelerator's area at address a: its FIFO (H'10000000-H'107FFFFF, and the copy
// at H'12000000), the YUV converter (H'10800000, not here yet), or the direct paths to texture memory
// (H'11000000 and H'13000000: SB_LMMODE0 and SB_LMMODE1 pick the 64-bit path or the 32-bit one).
static void hollyTaInput(struct Holly* H, uint32_t a, const uint32_t* block) {
	if (a & 0x01000000) {
		bool path32 = HOLLY_SB(H, (a & 0x02000000) ? SB_LMMODE1 : SB_LMMODE0) & 1;
		for (unsigned i = 0; i < 8; ++i) {
			uint32_t offset = (a + 4 * i) & (HOLLY_VRAM_SIZE - 1), at = path32 ? hollyVram32(offset) : offset;
			memcpy(H->vram + at, &block[i], 4);
			HOLLY_VRAM_WRITTEN(H, at);
		}
	} else if (!(a & 0x00800000)) {
		hollyTaParameter(H, block);
	}
}

// The CPU writing the area a word at a time: the FIFO and the YUV converter take 32 bytes together.
static void hollyTaWrite(struct Holly* H, uint32_t a, unsigned size, uint32_t v) {
	if (a & 0x01000000) {
		bool path32 = HOLLY_SB(H, (a & 0x02000000) ? SB_LMMODE1 : SB_LMMODE0) & 1;
		uint32_t offset = a & (HOLLY_VRAM_SIZE - 1), at = path32 ? hollyVram32(offset) : offset;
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
