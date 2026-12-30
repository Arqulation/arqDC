/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The PowerVR2's CORE (part of holly.inc): the renderer, on the CPU. A render, at STARTRENDER, walks the
// region array the CPU made at REGION_BASE, a tile of 32 by 32 pixels an entry. For each tile its ISP
// finds the polygon each pixel shows from the opaque and punch-through lists and the areas their
// modifier volumes make, its TSP textures and shades those pixels into the tile's accumulation buffer,
// the translucent list is drawn over them (sorted back to front for each pixel, or as it came), and the
// tile goes out to the frame buffer through the scaler. Written from Sega's "Dreamcast/Dev.Box System
// Architecture" manual (§3.4-§3.7, the registers in §8.4.2 and §8.4.3); docs/OPEN.md 19 has what it
// leaves open and what is chosen here.
//
// Everything is worked out in doubles and in integers, with nothing from the C library's maths, so
// that every machine draws the same pixels.

// A plane through three vertices' values, taken from vertex A: value = c + a (x - xA) + b (y - yA)
struct CorePlane {
	double a, b, c;
};

// A polygon (a triangle, or a quad: ABC and ACD) set up for the tile: its words; its list, whether it
// minds modifier volumes, whether it has two volumes' parameters; which of its triangles cover
// anything; vertex A, where its planes start; its triangles' edges, each a start and a direction,
// turned so that inside is to the left, and whether each is a top or left edge (a sample on it is
// inside); the box around it; Z's plane; for each volume the planes of Z times U, V and the base and
// offset colours' alpha, red, green and blue; vertex C's colours for each volume, which flat shading,
// bump maps and the fog by vertex use.
struct HollyCorePoly {
	uint32_t isp, tsp[2], tcw[2];
	uint8_t list, shadow, volumes, corners, cover;
	double x0, y0;
	double edge[6][4];
	bool topLeft[6];
	double box[4];
	struct CorePlane z;
	struct CorePlane attr[2][10];
	uint32_t base[2], offset[2];
};

// A tile's size; the screen the scaler works from, as much as the tile accelerator's 40 by 15 tiles
// twice over down
enum { CORE_TILE = 32, CORE_PIXELS = CORE_TILE * CORE_TILE, CORE_SCREEN_WIDTH = 1280, CORE_SCREEN_HEIGHT = 1024 };

// The other PowerVR2 registers the renderer reads
enum {
	PVR_FPU_SHAD_SCALE = 0x074, PVR_FPU_CULL_VAL = 0x078, PVR_FPU_PARAM_CFG = 0x07C, PVR_HALF_OFFSET = 0x080,
	PVR_FPU_PERP_VAL = 0x084, PVR_ISP_BACKGND_D = 0x088, PVR_ISP_BACKGND_T = 0x08C, PVR_ISP_FEED_CFG = 0x098,
	PVR_FOG_COL_RAM = 0x0B0, PVR_FOG_COL_VERT = 0x0B4, PVR_FOG_DENSITY = 0x0B8, PVR_FOG_CLAMP_MAX = 0x0BC,
	PVR_FOG_CLAMP_MIN = 0x0C0,
};

// ---- Arithmetic

static inline double coreAbs(double v) {
	return v < 0 ? -v : v;
}

// a times b over 255, rounded: 255 is 1.0
static inline uint32_t coreMul(uint32_t a, uint32_t b) {
	return (a * b + 127) / 255;
}

static inline uint32_t coreChannel(uint32_t c, unsigned shift) {
	return (c >> shift) & 0xFF;
}

static inline uint32_t coreArgb(uint32_t a, uint32_t r, uint32_t g, uint32_t b) {
	return a << 24 | r << 16 | g << 8 | b;
}

// A value from 0 to 255 for a double, rounded and held in range
static inline uint32_t coreByte(double v) {
	return v > 0 ? v < 255 ? (uint32_t) (v + 0.5) : 255 : 0;
}

// The power of two at or below a positive double (its exponent) and what is left over (its mantissa's
// fraction, 0 to 1)
static int coreLog2(double v, double* fraction) {
	uint64_t bits;
	memcpy(&bits, &v, 8);
	int e = (int) ((bits >> 52) & 0x7FF) - 1023;
	uint64_t m = (bits & 0xFFFFFFFFFFFFFull) | 0x3FF0000000000000ull;
	double f;
	memcpy(&f, &m, 8);
	*fraction = f - 1;
	return e;
}

// sin(x), for any x: brought into -pi to pi, then its series
static double coreSin(double x) {
	const double pi = 3.14159265358979323846, turn = 2 * pi;
	while (x > pi) {
		x -= turn;
	}
	while (x < -pi) {
		x += turn;
	}
	double term = x, sum = x;
	for (int n = 1; n < 12; ++n) {
		term *= -x * x / ((2 * n) * (2 * n + 1));
		sum += term;
	}
	return sum;
}

static inline double corePlaneAt(const struct CorePlane* P, double dx, double dy) {
	return P->c + P->a * dx + P->b * dy;
}

static struct CorePlane corePlaneOf(const double* x, const double* y, double det, double v0, double v1, double v2) {
	struct CorePlane P;
	P.a = ((v1 - v0) * (y[2] - y[0]) - (v2 - v0) * (y[1] - y[0])) / det;
	P.b = ((v2 - v0) * (x[1] - x[0]) - (v1 - v0) * (x[2] - x[0])) / det;
	P.c = v0;
	return P;
}

// ---- Setting polygons up

static struct HollyCorePoly* coreNew(struct HollyCore* C) {
	if (C->count == C->capacity) {
		uint32_t capacity = C->capacity ? 2 * C->capacity : 256;
		struct HollyCorePoly* polys = realloc(C->polys, capacity * sizeof(*polys));
		if (!polys) {
			return NULL;
		}
		C->polys = polys;
		C->capacity = capacity;
	}
	return &C->polys[C->count];
}

// A triangle's edges (vertices a, b and c), turned so that inside is to their left
static void coreEdges(struct HollyCorePoly* P, unsigned at, const double* x, const double* y, unsigned a, unsigned b, unsigned c) {
	double det = (x[b] - x[a]) * (y[c] - y[a]) - (x[c] - x[a]) * (y[b] - y[a]);
	unsigned v[3] = { a, det < 0 ? c : b, det < 0 ? b : c };
	for (unsigned i = 0; i < 3; ++i) {
		unsigned s = v[i], e = v[(i + 1) % 3];
		double dx = x[e] - x[s], dy = y[e] - y[s];
		P->edge[at + i][0] = x[s];
		P->edge[at + i][1] = y[s];
		P->edge[at + i][2] = dx;
		P->edge[at + i][3] = dy;
		P->topLeft[at + i] = dy < 0 || (dy == 0 && dx > 0);
	}
	if (det != 0 && det == det) {
		P->cover |= 1u << (at / 3);
	}
}

// Whether the ISP leaves a polygon out: degenerate (det, the cross product of its first corners' edges,
// zero or not a number), or culled: mode 1 the small, 2 those facing away (counter-clockwise on the
// screen) and the small, 3 those facing toward and the small; small is below FPU_CULL_VAL. reverse: an
// odd triangle of a strip, which faces the other way. The background isn't culled.
static bool coreCulled(const struct Holly* H, uint32_t isp, double det, bool reverse, bool background) {
	if (!(det != 0) || det != det) {
		return true;
	}
	if (background) {
		return false;
	}
	unsigned mode = (isp >> 27) & 3;
	double facing = reverse ? -det : det;
	if (mode && coreAbs(det) < coreAbs(taFloat(HOLLY_TPVR(H, PVR_FPU_CULL_VAL)))) {
		return true;
	}
	return (mode == 2 && facing < 0) || (mode == 3 && facing > 0);
}

// Sets up a polygon from its parameters at p (a 32-bit path offset): header words before its vertices,
// each vertex vertexWords long, corners of them (3, or 4 for a quad) at index. reverse: an odd triangle
// of a strip, which faces the other way. Culled and degenerate polygons aren't set up. The polygon's
// place in C->polys, or -1.
static void hollyTextureSpan(const struct Holly* H, uint32_t tcw, uint32_t tsp, uint32_t* first, uint32_t* end);

// With the tiles on threads (hollyRenderTiles()): whether a tile reads video RAM from first to before end (a
// 32-bit path offset; wide: a 64-bit one) that the render's tiles write
static inline void coreWatch(struct HollyCore* C, uint32_t first, uint32_t end, bool wide) {
	const uint32_t* written = C->watched[wide];
	C->tied = C->tied || (first < written[1] && end > written[0]);
}

static int coreSetup(struct Holly* H, struct HollyCore* C, uint32_t p, unsigned header, unsigned vertexWords, const unsigned* index, unsigned corners, bool reverse, bool shadow, bool volumes, unsigned list, bool background) {
	struct HollyCorePoly* P = coreNew(C);
	if (!P) {
		return -1;
	}
	P->isp = taRead(H, p);
	P->tsp[0] = taRead(H, p + 4);
	P->tcw[0] = taRead(H, p + 8);
	P->tsp[1] = volumes ? taRead(H, p + 12) : P->tsp[0];
	P->tcw[1] = volumes ? taRead(H, p + 16) : P->tcw[0];
	P->list = list;
	P->shadow = shadow;
	P->volumes = volumes;
	P->corners = corners;
	P->cover = 0;
	if (C->watch) {
		coreWatch(C, p, p + 4 * (header + vertexWords * (index[corners - 1] + 1)), false);
		// (the secondary accumulation buffer is kept from tile to tile)
		C->tied = C->tied || ((P->tsp[0] | P->tsp[1]) & 0x03000000);
		for (unsigned vol = 0; vol <= (unsigned) volumes && (P->isp & (1u << 25)); ++vol) {
			uint32_t first, end;
			hollyTextureSpan(H, P->tcw[vol], P->tsp[vol], &first, &end);
			coreWatch(C, first, end, true);
		}
	}
	double x[4], y[4], z[3];
	for (unsigned i = 0; i < corners; ++i) {
		uint32_t v = p + 4 * (header + vertexWords * index[i]);
		x[i] = taFloat(taRead(H, v));
		y[i] = taFloat(taRead(H, v + 4));
		if (i < 3) {
			z[i] = taFloat(taRead(H, v + 8));
		}
	}
	double det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
	if (coreCulled(H, P->isp, det, reverse, background)) {
		return -1;
	}
	coreEdges(P, 0, x, y, 0, 1, 2);
	if (corners == 4) {
		coreEdges(P, 3, x, y, 0, 2, 3);
	}
	P->x0 = x[0];
	P->y0 = y[0];
	P->box[0] = P->box[2] = x[0];
	P->box[1] = P->box[3] = y[0];
	for (unsigned i = 1; i < corners; ++i) {
		P->box[0] = x[i] < P->box[0] ? x[i] : P->box[0];
		P->box[1] = y[i] < P->box[1] ? y[i] : P->box[1];
		P->box[2] = x[i] > P->box[2] ? x[i] : P->box[2];
		P->box[3] = y[i] > P->box[3] ? y[i] : P->box[3];
	}
	P->z = corePlaneOf(x, y, det, z[0], z[1], z[2]);
	if (list == TA_LIST_OPAQUE_MODIFIER || list == TA_LIST_TRANSLUCENT_MODIFIER) {
		++C->count;
		return C->count - 1;
	}
	// each volume's U, V and colours at A, B and C: the planes of each times Z, for the perspective
	bool textured = P->isp & (1u << 25), offset = textured && (P->isp & (1u << 24)), uv16 = P->isp & (1u << 22);
	unsigned skip = (vertexWords - 3) / (volumes ? 2 : 1);
	for (unsigned vol = 0; vol <= (unsigned) volumes; ++vol) {
		double value[10][3];
		for (unsigned i = 0; i < 3; ++i) {
			uint32_t v = p + 4 * (header + vertexWords * index[i] + 3 + skip * vol);
			double u = 0, t = 0;
			if (textured) {
				uint32_t w = taRead(H, v);
				if (uv16) {
					u = taFloat(w & 0xFFFF0000);
					t = taFloat(w << 16);
					v += 4;
				} else {
					u = taFloat(w);
					t = taFloat(taRead(H, v + 4));
					v += 8;
				}
			}
			uint32_t base = taRead(H, v), off = offset ? taRead(H, v + 4) : 0;
			if (i == 2) {
				P->base[vol] = base;
				P->offset[vol] = off;
			}
			value[0][i] = u * z[i];
			value[1][i] = t * z[i];
			for (unsigned c = 0; c < 4; ++c) {
				value[2 + c][i] = (double) coreChannel(base, 24 - 8 * c) * z[i];
				value[6 + c][i] = (double) coreChannel(off, 24 - 8 * c) * z[i];
			}
		}
		for (unsigned a = 0; a < 10; ++a) {
			P->attr[vol][a] = corePlaneOf(x, y, det, value[a][0], value[a][1], value[a][2]);
		}
	}
	++C->count;
	return C->count - 1;
}

// Whether a sample is in the polygon: inside all of one of its triangles' edges, or on one that is a
// top or left edge
static bool coreCovers(const struct HollyCorePoly* P, double px, double py) {
	for (unsigned t = 0; t < 2; ++t) {
		if (!(P->cover & (1u << t))) {
			continue;
		}
		bool in = true;
		for (unsigned i = 3 * t; i < 3 * t + 3 && in; ++i) {
			const double* e = P->edge[i];
			double side = e[2] * (py - e[1]) - e[3] * (px - e[0]);
			in = side > 0 || (side == 0 && P->topLeft[i]);
		}
		if (in) {
			return true;
		}
	}
	return false;
}

// The pixels of the tile at (tx, ty) the polygon's box takes in: first and last, x then y, within
// the tile; false for none. off: where in the pixel the ISP samples.
static bool coreSpan(const struct HollyCorePoly* P, unsigned tx, unsigned ty, double off, int span[4]) {
	double x0 = tx * CORE_TILE, y0 = ty * CORE_TILE;
	double lo[2] = { P->box[0] - off - x0, P->box[1] - off - y0 }, hi[2] = { P->box[2] - off - x0, P->box[3] - off - y0 };
	for (unsigned i = 0; i < 2; ++i) {
		if (!(hi[i] >= 0) || !(lo[i] <= CORE_TILE - 1)) {
			return false;
		}
		int first = lo[i] <= 0 ? 0 : (int) lo[i] + ((double) (int) lo[i] < lo[i]);
		int last = hi[i] >= CORE_TILE - 1 ? CORE_TILE - 1 : (int) hi[i];
		span[i] = first;
		span[2 + i] = last;
	}
	return span[0] <= span[2] && span[1] <= span[3];
}

// One of the tile's lists, from its object list at pointer (bit 31: empty): each polygon it gives, set
// up into C->polys in its order.
static void coreList(struct Holly* H, struct HollyCore* C, uint32_t pointer, unsigned list) {
	if (pointer & 0x80000000) {
		return;
	}
	uint32_t a = pointer & 0xFFFFFC, params = HOLLY_PVR(H, PVR_PARAM_BASE) & 0xF00000;
	bool modifier = list == TA_LIST_OPAQUE_MODIFIER || list == TA_LIST_TRANSLUCENT_MODIFIER;
	bool selection = !(HOLLY_PVR(H, PVR_FPU_SHAD_SCALE) & 0x100);
	for (; C->budget; --C->budget) {
		uint32_t e = taRead(H, a);
		unsigned kind = e >> 29;
		if (C->watch) {
			coreWatch(C, a, a + 4, false);
		}
		if (kind == 7) {
			// a link to the next block, or the list's end
			if (e & 0x10000000) {
				return;
			}
			a = e & 0xFFFFFC;
			continue;
		}
		a += 4;
		bool shadow = !modifier && ((e >> 24) & 1), volumes = shadow && selection;
		unsigned skip = (e >> 21) & 7, vertexWords = 3 + skip * (volumes ? 2 : 1), header = volumes ? 5 : 3;
		uint32_t p = params + (e & 0x1FFFFF) * 4;
		if (!(e & 0x80000000)) {
			// a strip: the triangles its mask has, bit 30 the first
			for (unsigned k = 0; k < 6; ++k) {
				if (e & (1u << (30 - k))) {
					unsigned index[3] = { k, k + 1, k + 2 };
					coreSetup(H, C, p, header, vertexWords, index, 3, k & 1, shadow, volumes, list, false);
				}
			}
		} else if (kind == 4 || kind == 5) {
			// a triangle or quad array: that many polygons one after another
			unsigned corners = kind == 4 ? 3 : 4, n = ((e >> 25) & 15) + 1;
			static const unsigned index[4] = { 0, 1, 2, 3 };
			for (unsigned i = 0; i < n; ++i) {
				coreSetup(H, C, p, header, vertexWords, index, corners, false, shadow, volumes, list, false);
				p += 4 * (header + corners * vertexWords);
			}
		}
	}
}

// ---- Textures

// A texel's place in a twiddled texture w by h (powers of two): u's and v's bits taken in turn, v's
// first, as far as the smaller goes; the larger's bits above that.
static uint32_t coreTwiddle(uint32_t u, uint32_t v, unsigned w, unsigned h) {
	unsigned small = w < h ? w : h, bits = 0;
	uint32_t at = 0;
	for (; (1u << bits) < small; ++bits) {
		at |= ((v >> bits) & 1) << (2 * bits) | ((u >> bits) & 1) << (2 * bits + 1);
	}
	return at | ((w > h ? u : v) >> bits) << (2 * bits);
}

// A 16-bit texel's colour as ARGB: 0 1555, 1 565, 2 4444, 4 bump (S and R, given back as they are),
// 7 1555. A twiddled texture's channels fill their low bits from their high ones; a scanned texture's
// with zeros (§3.6.3).
static uint32_t coreColour16(uint32_t t, unsigned format, bool twiddled) {
	uint32_t a, r, g, b;
	switch (format) {
	case 1:
		a = 255;
		r = (t >> 11) & 31;
		g = (t >> 5) & 63;
		b = t & 31;
		return twiddled ? coreArgb(a, r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2) : coreArgb(a, r << 3, g << 2, b << 3);
	case 2:
		a = (t >> 12) & 15;
		r = (t >> 8) & 15;
		g = (t >> 4) & 15;
		b = t & 15;
		return twiddled ? coreArgb(a * 17, r * 17, g * 17, b * 17) : coreArgb(a << 4, r << 4, g << 4, b << 4);
	case 4: return t;
	default:
		a = t & 0x8000 ? 255 : 0;
		r = (t >> 10) & 31;
		g = (t >> 5) & 31;
		b = t & 31;
		return twiddled ? coreArgb(a, r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2) : coreArgb(a, r << 3, g << 3, b << 3);
	}
}

// A palette entry (PAL_RAM_CTRL: 0 1555, 1 565, 2 4444, 3 8888)
static uint32_t corePalette(const struct Holly* H, uint32_t index) {
	uint32_t e = HOLLY_PVR(H, PVR_PALETTE + 4 * (index & 1023));
	switch (HOLLY_PVR(H, PVR_PAL_RAM_CTRL) & 3) {
	case 0: return coreColour16(e & 0xFFFF, 0, true);
	case 1: return coreColour16(e & 0xFFFF, 1, true);
	case 2: return coreColour16(e & 0xFFFF, 2, true);
	default: return e;
	}
}

// Where each mipmap level starts, by its size's power of two (1 to 1024): 16-bit texels in bytes,
// palette texels in texels (bytes for 8 bits, half-bytes for 4), a VQ texture's indices in bytes
static const uint32_t coreMip16[11] = { 0x6, 0x8, 0x10, 0x30, 0xB0, 0x2B0, 0xAB0, 0x2AB0, 0xAAB0, 0x2AAB0, 0xAAAB0 };
static const uint32_t coreMipPalette[11] = { 0x3, 0x4, 0x8, 0x18, 0x58, 0x158, 0x558, 0x1558, 0x5558, 0x15558, 0x55558 };
static const uint32_t coreMipVq[11] = { 0x0, 0x1, 0x2, 0x6, 0x16, 0x56, 0x156, 0x556, 0x1556, 0x5556, 0x15556 };

static inline uint32_t coreVram16(const struct Holly* H, uint32_t a) {
	a &= H->vramMask & ~1u;
	return H->vram[a] | (uint32_t) H->vram[a + 1] << 8;
}

// coreByte() of a value given in 32nds
static inline uint32_t coreByte32(int32_t v) {
	return v > 0 ? v < 255 * 32 ? (uint32_t) (v + 16) >> 5 : 255 : 0;
}

// Y, U and V (U in bits 0-7 of uv, V in 8-15) to red, green and blue (§3.6.3): Y + 11/8 V,
// Y - 11/32 U - 11/16 V and Y + 55/32 U, worked in 32nds, where every one is a whole number
static inline uint32_t coreYuv(uint32_t y, uint32_t uv) {
	int32_t y32 = (int32_t) y * 32, cb = (int32_t) (uv & 255) - 128, cr = (int32_t) ((uv >> 8) & 255) - 128;
	return coreArgb(255, coreByte32(y32 + 44 * cr), coreByte32(y32 - 11 * cb - 22 * cr), coreByte32(y32 + 55 * cb));
}

// A row of YUV422 texels from its words (Y0 and U, then Y1 and V), n of them (n even), as coreYuv()
// works each: written for the compiler to do several at once, coreByte32() as a clamp of the same sum
static void coreYuvRow(const uint16_t* restrict words, unsigned n, uint32_t* restrict out) {
	for (unsigned u = 0; u < n; u += 2) {
		int32_t first = words[u], second = words[u + 1];
		int32_t cb = (first & 255) - 128, cr = (second & 255) - 128;
		int32_t red = 44 * cr + 16, green = -11 * cb - 22 * cr + 16, blue = 55 * cb + 16;
		for (int k = 0; k < 2; ++k) {
			int32_t y32 = (k ? second : first) >> 8 << 5;
			int32_t r = (y32 + red) >> 5, g = (y32 + green) >> 5, b = (y32 + blue) >> 5;
			r = r < 0 ? 0 : r > 255 ? 255 : r;
			g = g < 0 ? 0 : g > 255 ? 255 : g;
			b = b < 0 ? 0 : b > 255 ? 255 : b;
			out[u + k] = 0xFF000000u | (uint32_t) r << 16 | (uint32_t) g << 8 | (uint32_t) b;
		}
	}
}

// A texture as the TSP reads it: its words, its size, the mipmap level picked (0 the largest)
struct CoreTexture {
	uint32_t tcw, tsp;
	unsigned w, h, level;
	uint32_t bump;  // K1, K2, K3 and Q, for a bump map
};

// The texel at (u, v), whole numbers inside the level, as it is stored: a palette texture's index into
// the palette (with its bank), a bump map's S and R (bits 8-15 and 0-7), the others' colour as ARGB
static uint32_t coreTexelStored(const struct Holly* H, const struct CoreTexture* T, uint32_t u, uint32_t v) {
	uint32_t tcw = T->tcw, base = (tcw & 0x1FFFFF) << 3;
	unsigned format = (tcw >> 27) & 7, w = T->w >> T->level, h = T->h >> T->level;
	bool mip = (tcw & 0x80000000) && (format >= 5 || !(tcw & 0x04000000));
	unsigned size = 0;
	while ((1u << size) < w) {
		++size;
	}
	w = w ? w : 1;
	h = h ? h : 1;
	if (format == 5 || format == 6) {
		// palette textures, always twiddled: bits 21-26 (4 bits) or 25-26 (8 bits) pick the palette
		uint32_t at = coreTwiddle(u, v, w, h) + (mip ? coreMipPalette[size] : 0);
		uint32_t index;
		if (tcw & 0x40000000) {
			// VQ: each index byte gives 2 by 4 texels (8 bits) or 4 by 4 (4 bits) from the code book
			index = 0;  // not here yet (docs/OPEN.md 19)
		} else if (format == 5) {
			uint8_t pair = H->vram[(base + at / 2) & H->vramMask];
			index = (at & 1 ? pair >> 4 : pair & 15) | ((tcw >> 21) & 63) << 4;
		} else {
			index = H->vram[(base + at) & H->vramMask] | ((tcw >> 25) & 3) << 8;
		}
		return index;
	}
	uint32_t t;
	bool twiddled = !(tcw & 0x04000000) || (tcw & 0x40000000);
	if (tcw & 0x40000000) {
		// VQ: a byte for each 2 by 2 texels, twiddled, after the 2 KB code book of four texels each
		uint32_t index;
		unsigned sub;
		if (w == 1) {
			index = H->vram[(base + 0x800 + (mip ? coreMipVq[0] : 0)) & H->vramMask];
			sub = 3;
		} else {
			index = H->vram[(base + 0x800 + (mip ? coreMipVq[size] : 0) + coreTwiddle(u / 2, v / 2, w / 2, h / 2)) & H->vramMask];
			sub = (v & 1) | (u & 1) << 1;
		}
		t = coreVram16(H, base + index * 8 + sub * 2);
	} else if (!twiddled) {
		// scanned: a row after another, w across or TEXT_CONTROL's stride (in 32 texels)
		uint32_t stride = tcw & 0x02000000 ? (HOLLY_PVR(H, PVR_TEXT_CONTROL) & 31) * 32 : w;
		if (format == 3) {
			// YUV422: two texels in a word, Y0 and U, then Y1 and V
			uint32_t pair = base + (v * stride + (u & ~1u)) * 2;
			uint32_t first = coreVram16(H, pair), second = coreVram16(H, pair + 2);
			t = (u & 1 ? second : first) >> 8 | (first & 0xFF) << 8 | (second & 0xFF) << 16;
			goto yuv;
		}
		t = coreVram16(H, base + (v * stride + u) * 2);
	} else {
		uint32_t at = base + (mip ? coreMip16[size] : 0);
		if (format == 3) {
			uint32_t first = coreVram16(H, at + coreTwiddle(u & ~1u, v, w, h) * 2), second = coreVram16(H, at + coreTwiddle(u | 1, v, w, h) * 2);
			t = (u & 1 ? second : first) >> 8 | (first & 0xFF) << 8 | (second & 0xFF) << 16;
			goto yuv;
		}
		t = coreVram16(H, at + coreTwiddle(u, v, w, h) * 2);
	}
	return coreColour16(t, format, twiddled);  // (a bump map's as it is)
yuv:
	return coreYuv(t & 255, (t >> 8) & 0xFFFF);
}

// The texel at (u, v) as ARGB: a palette texture's from the palette, a bump map's alpha from its S (bits
// 8-15) and R (0-7) with the polygon's K1, K2, K3 and Q
static uint32_t coreTexel(const struct Holly* H, const struct CoreTexture* T, uint32_t u, uint32_t v) {
	uint32_t t = coreTexelStored(H, T, u, v);
	unsigned format = (T->tcw >> 27) & 7;
	if (format == 5 || format == 6) {
		return corePalette(H, t);
	}
	if (format == 4) {
		const double pi = 3.14159265358979323846;
		uint32_t s = (t >> 8) & 255, r = t & 255, q = T->bump & 255;
		double k1 = coreChannel(T->bump, 24), k2 = coreChannel(T->bump, 16), k3 = coreChannel(T->bump, 8);
		double sAngle = pi / 2 * (s == 255 ? 256 : s) / 256;
		double rAngle = 2 * pi * (r == 255 ? 256 : r) / 256, qAngle = 2 * pi * (q == 255 ? 256 : q) / 256;
		double alpha = k1 + k2 * coreSin(sAngle) + k3 * coreSin(sAngle + pi / 2) * coreSin(rAngle - qAngle + pi / 2);
		return coreArgb(coreByte(alpha), 255, 255, 255);
	}
	return t;
}

// A texel coordinate brought inside n texels: clamped, flipped (mirrored every other time) or repeated
static uint32_t coreWrap(int64_t i, uint32_t n, bool clamp, bool flip) {
	if (clamp) {
		return i < 0 ? 0 : i >= n ? n - 1 : (uint32_t) i;
	}
	uint32_t m = (uint32_t) (i & (2 * n - 1));
	if (flip) {
		return m >= n ? 2 * n - 1 - m : m;
	}
	return m & (n - 1);
}

// The texture's colour at (u, v), 0 to 1 across it, from the level picked: point sampled, or bilinear
// from the four texels around (centred on the texels with HALF_OFFSET's texel bit)
static uint32_t coreFilter(const struct Holly* H, const struct CoreTexture* T, double u, double v, bool bilinear) {
	uint32_t w = T->w >> T->level, h = T->h >> T->level;
	w = w ? w : 1;
	h = h ? h : 1;
	bool clampU = T->tsp & (1u << 16), clampV = T->tsp & (1u << 15), flipU = T->tsp & (1u << 18), flipV = T->tsp & (1u << 17);
	double fu = u * w, fv = v * h;
	fu = fu > 1e9 ? 1e9 : fu < -1e9 ? -1e9 : fu == fu ? fu : 0;
	fv = fv > 1e9 ? 1e9 : fv < -1e9 ? -1e9 : fv == fv ? fv : 0;
	if (!bilinear) {
		int64_t iu = (int64_t) fu - (fu < (double) (int64_t) fu), iv = (int64_t) fv - (fv < (double) (int64_t) fv);
		return coreTexel(H, T, coreWrap(iu, w, clampU, flipU), coreWrap(iv, h, clampV, flipV));
	}
	if (HOLLY_PVR(H, PVR_HALF_OFFSET) & 4) {
		fu -= 0.5;
		fv -= 0.5;
	}
	int64_t iu = (int64_t) fu - (fu < (double) (int64_t) fu), iv = (int64_t) fv - (fv < (double) (int64_t) fv);
	uint32_t wu = (uint32_t) ((fu - (double) iu) * 256), wv = (uint32_t) ((fv - (double) iv) * 256);
	uint32_t u0 = coreWrap(iu, w, clampU, flipU), u1 = coreWrap(iu + 1, w, clampU, flipU);
	uint32_t v0 = coreWrap(iv, h, clampV, flipV), v1 = coreWrap(iv + 1, h, clampV, flipV);
	uint32_t t[4] = { coreTexel(H, T, u0, v0), coreTexel(H, T, u1, v0), coreTexel(H, T, u0, v1), coreTexel(H, T, u1, v1) };
	uint32_t weight[4] = { (256 - wu) * (256 - wv), wu * (256 - wv), (256 - wu) * wv, wu * wv };
	uint32_t out = 0;
	for (unsigned c = 0; c < 32; c += 8) {
		uint32_t sum = 0;
		for (unsigned i = 0; i < 4; ++i) {
			sum += coreChannel(t[i], c) * weight[i];
		}
		out |= ((sum + 32768) >> 16) << c;
	}
	return out;
}

// ---- Shading

// The fog table's coefficient for a pixel's Z: Z times FOG_DENSITY (its mantissa in bits 8-15, bit 15
// 1.0, its exponent in 0-7), held to 1 to 255.9999, picks an entry by its exponent's low three bits and
// its mantissa's top four; each entry has its coefficient in bits 8-15 and the next's in 0-7, the
// mantissa's next four bits going between them.
static uint32_t coreFogTable(const struct Holly* H, double z) {
	uint32_t density = HOLLY_PVR(H, PVR_FOG_DENSITY);
	int exponent = (int8_t) (density & 0xFF);
	double scale = ((density >> 8) & 0xFF) / 128.0;
	for (; exponent > 0; --exponent) {
		scale *= 2;
	}
	for (; exponent < 0; ++exponent) {
		scale /= 2;
	}
	double v = z * scale;
	v = v >= 1 ? v < 255.9999 ? v : 255.9999 : 1;
	float f = (float) v;
	uint32_t bits;
	memcpy(&bits, &f, 4);
	unsigned index = (((bits >> 23) & 7) << 4) | ((bits >> 19) & 15), between = (bits >> 15) & 15;
	uint32_t entry = HOLLY_PVR(H, PVR_FOG_TABLE + 4 * index);
	int here = (entry >> 8) & 255, next = entry & 255;
	return (uint32_t) (here + (next - here) * (int) between / 16);
}

// A pixel of a polygon, textured and shaded: ARGB. (sx, sy) is where the TSP samples; area: the
// modifier volumes put the pixel in area 1.
static uint32_t coreShade(const struct Holly* H, const struct HollyCorePoly* P, double sx, double sy, bool area) {
	unsigned vol = area && P->volumes;
	uint32_t isp = P->isp, tsp = P->tsp[vol];
	bool textured = isp & (1u << 25), offset = textured && (isp & (1u << 24)), gouraud = isp & (1u << 23);
	double dx = sx - P->x0, dy = sy - P->y0, z = corePlaneAt(&P->z, dx, dy);
	const struct CorePlane* A = P->attr[vol];
	uint32_t base, off;
	if (gouraud) {
		base = coreArgb(coreByte(corePlaneAt(&A[2], dx, dy) / z), coreByte(corePlaneAt(&A[3], dx, dy) / z), coreByte(corePlaneAt(&A[4], dx, dy) / z), coreByte(corePlaneAt(&A[5], dx, dy) / z));
		off = offset ? coreArgb(coreByte(corePlaneAt(&A[6], dx, dy) / z), coreByte(corePlaneAt(&A[7], dx, dy) / z), coreByte(corePlaneAt(&A[8], dx, dy) / z), coreByte(corePlaneAt(&A[9], dx, dy) / z)) : 0;
	} else {
		base = P->base[vol];
		off = offset ? P->offset[vol] : 0;
	}
	if (!(tsp & (1u << 20))) {
		base |= 0xFF000000;  // Use Alpha clear: opaque
	}
	if (area && P->shadow && !P->volumes) {
		// intensity volume mode: area 1's colours times FPU_SHAD_SCALE's scale over 256
		uint32_t scale = HOLLY_PVR(H, PVR_FPU_SHAD_SCALE) & 0xFF;
		for (unsigned c = 0; c < 24; c += 8) {
			base = (base & ~(0xFFu << c)) | ((coreChannel(base, c) * scale) >> 8) << c;
			off = (off & ~(0xFFu << c)) | ((coreChannel(off, c) * scale) >> 8) << c;
		}
	}
	uint32_t colour = base;
	if (textured) {
		double u = corePlaneAt(&A[0], dx, dy) / z, v = corePlaneAt(&A[1], dx, dy) / z;
		struct CoreTexture T = { P->tcw[vol], tsp, 8u << ((tsp >> 3) & 7), 8u << (tsp & 7), 0, P->offset[vol] };
		unsigned filter = (tsp >> 13) & 3;
		uint32_t tcw = T.tcw, format = (tcw >> 27) & 7;
		bool mip = (tcw & 0x80000000) && (format >= 5 || !(tcw & 0x04000000));
		double fraction = 0;
		if (mip) {
			// the level from how far U and V move a pixel across and down, in texels, times the D
			// adjust (bits 8-11, two bits of fraction)
			double zx = corePlaneAt(&P->z, dx + 1, dy), zy = corePlaneAt(&P->z, dx, dy + 1);
			double ux = corePlaneAt(&A[0], dx + 1, dy) / zx - u, vx = corePlaneAt(&A[1], dx + 1, dy) / zx - v;
			double uy = corePlaneAt(&A[0], dx, dy + 1) / zy - u, vy = corePlaneAt(&A[1], dx, dy + 1) / zy - v;
			double d = coreAbs(ux) * T.w;
			d = coreAbs(vx) * T.h > d ? coreAbs(vx) * T.h : d;
			d = coreAbs(uy) * T.w > d ? coreAbs(uy) * T.w : d;
			d = coreAbs(vy) * T.h > d ? coreAbs(vy) * T.h : d;
			d *= ((tsp >> 8) & 15) / 4.0;
			if (d > 1) {
				int level = coreLog2(d, &fraction);
				unsigned most = 0;
				while ((1u << most) < T.w) {
					++most;
				}
				T.level = (unsigned) level > most ? most : (unsigned) level;
				fraction = (unsigned) level >= most ? 0 : fraction;
			}
		}
		uint32_t texel;
		if (filter >= 2 && mip) {
			// tri-linear: pass A this level's bilinear times 1 less the fraction, pass B the next
			// level's times the fraction
			if (filter == 3 && T.level < 10) {
				++T.level;
			}
			texel = coreFilter(H, &T, u, v, true);
			uint32_t f = (uint32_t) ((filter == 2 ? 1 - fraction : fraction) * 255 + 0.5);
			for (unsigned c = 0; c < 32; c += 8) {
				texel = (texel & ~(0xFFu << c)) | coreMul(coreChannel(texel, c), f) << c;
			}
		} else {
			texel = coreFilter(H, &T, u, v, filter != 0);
		}
		if (tsp & (1u << 19)) {
			texel |= 0xFF000000;  // Ignore Texture Alpha
		}
		uint32_t ta = texel >> 24, ba = base >> 24, rgb[3];
		for (unsigned c = 0; c < 3; ++c) {
			uint32_t t = coreChannel(texel, 8 * c), b = coreChannel(base, 8 * c), o = coreChannel(off, 8 * c);
			switch ((tsp >> 6) & 3) {
			case 0: rgb[c] = t + o; break;                                          // decal
			case 2: rgb[c] = coreMul(t, ta) + coreMul(b, 255 - ta) + o; break;     // decal alpha
			default: rgb[c] = coreMul(b, t) + o; break;                             // modulate (alpha)
			}
			rgb[c] = rgb[c] > 255 ? 255 : rgb[c];
		}
		static const uint8_t alphaFrom[4] = { 0, 0, 1, 2 };
		uint32_t a = alphaFrom[(tsp >> 6) & 3] == 0 ? ta : alphaFrom[(tsp >> 6) & 3] == 1 ? ba : coreMul(ba, ta);
		colour = coreArgb(a, rgb[2], rgb[1], rgb[0]);
	}
	if (tsp & (1u << 21)) {
		// colour clamp, before the fog: each channel between FOG_CLAMP_MIN's and FOG_CLAMP_MAX's
		uint32_t lo = HOLLY_PVR(H, PVR_FOG_CLAMP_MIN), hi = HOLLY_PVR(H, PVR_FOG_CLAMP_MAX), out = 0;
		for (unsigned c = 0; c < 32; c += 8) {
			uint32_t v = coreChannel(colour, c);
			v = v < coreChannel(lo, c) ? coreChannel(lo, c) : v;
			v = v > coreChannel(hi, c) ? coreChannel(hi, c) : v;
			out |= v << c;
		}
		colour = out;
	}
	unsigned fog = (tsp >> 22) & 3;
	if (fog == 0 || (fog == 1 && offset) || fog == 3) {
		// the fog: by the table, by the vertex's offset alpha, or the table's coefficient as the alpha
		// with the fog's colour
		uint32_t f = fog == 1 ? off >> 24 : coreFogTable(H, corePlaneAt(&P->z, dx, dy));
		uint32_t fc = HOLLY_PVR(H, fog == 1 ? PVR_FOG_COL_VERT : PVR_FOG_COL_RAM);
		if (fog == 3) {
			colour = coreArgb(f, coreChannel(fc, 16), coreChannel(fc, 8), coreChannel(fc, 0));
		} else {
			uint32_t out = colour & 0xFF000000;
			for (unsigned c = 0; c < 24; c += 8) {
				out |= (coreMul(coreChannel(colour, c), 255 - f) + coreMul(coreChannel(fc, c), f)) << c;
			}
			colour = out;
		}
	}
	return colour;
}

// The blend into the accumulation buffers: DST := SRC times the SRC instruction's coefficient plus DST
// times the DST instruction's (bits 29-31 and 26-28: 0 zero, 1 one, 2 the other's colour, 3 one less
// it, 4 SRC's alpha, 5 one less it, 6 DST's alpha, 7 one less it), each channel held to 255. Bit 25
// takes SRC from the secondary buffer, bit 24 DST (and writes it there).
static void coreBlend(struct HollyCore* C, unsigned pixel, uint32_t tsp, uint32_t colour) {
	uint32_t src = tsp & (1u << 25) ? C->colour[1][pixel] : colour;
	uint32_t* dst = &C->colour[tsp & (1u << 24) ? 1 : 0][pixel];
	uint32_t d = *dst, out = 0;
	unsigned si = tsp >> 29, di = (tsp >> 26) & 7;
	for (unsigned c = 0; c < 32; c += 8) {
		uint32_t s = coreChannel(src, c), t = coreChannel(d, c), sa = src >> 24, da = d >> 24;
		uint32_t fs[8] = { 0, 255, t, 255 - t, sa, 255 - sa, da, 255 - da }, fd[8] = { 0, 255, s, 255 - s, sa, 255 - sa, da, 255 - da };
		uint32_t v = coreMul(s, fs[si]) + coreMul(t, fd[di]);
		out |= (v > 255 ? 255 : v) << c;
	}
	*dst = out;
}

// ---- The tile

static bool coreCompare(unsigned mode, float z, float depth) {
	switch (mode) {
	case 0: return false;
	case 1: return z < depth;
	case 2: return z == depth;
	case 3: return z <= depth;
	case 4: return z > depth;
	case 5: return z != depth;
	case 6: return z >= depth;
	default: return true;
	}
}

// The tile's samples, where the ISP takes them and where the TSP does (HALF_OFFSET bits 0 and 1)
struct CoreTile {
	unsigned tx, ty;
	double isp, tsp;
};

// The modifier volumes' triangles first to last in C->polys: each pixel's insides counted (a triangle
// in front of the depth in z turns it over), and at each volume's last triangle the area set from them
// (1, inclusion: in area 1 inside; 2, exclusion: out of it inside).
static void coreVolumes(struct HollyCore* C, const struct CoreTile* T, uint32_t first, uint32_t last, const float* z) {
	memset(C->inside, 0, sizeof(C->inside));
	for (uint32_t i = first; i < last; ++i) {
		const struct HollyCorePoly* P = &C->polys[i];
		int span[4];
		if (coreSpan(P, T->tx, T->ty, T->isp, span)) {
			for (int y = span[1]; y <= span[3]; ++y) {
				double py = T->ty * CORE_TILE + y + T->isp;
				for (int x = span[0]; x <= span[2]; ++x) {
					double px = T->tx * CORE_TILE + x + T->isp;
					unsigned pixel = y * CORE_TILE + x;
					if (coreCovers(P, px, py) && (float) corePlaneAt(&P->z, px - P->x0, py - P->y0) >= z[pixel]) {
						C->inside[pixel] ^= 1;
					}
				}
			}
		}
		unsigned instruction = P->isp >> 29;
		if (instruction == 1 || instruction == 2) {
			for (unsigned pixel = 0; pixel < CORE_PIXELS; ++pixel) {
				C->area[pixel] = instruction == 1 ? C->area[pixel] | C->inside[pixel] : C->area[pixel] & !C->inside[pixel];
			}
			memset(C->inside, 0, sizeof(C->inside));
		}
	}
}

// The opaque or punch-through list's polygons, first to last, into the depth and tag buffers: each
// pixel takes a polygon that passes its depth compare (punch-through: greater or equal, and only where
// its alpha is at least PT_ALPHA_REF's).
static void coreDepth(struct Holly* H, struct HollyCore* C, const struct CoreTile* T, uint32_t first, uint32_t last, bool punchThrough) {
	uint32_t reference = HOLLY_PVR(H, PVR_PT_ALPHA_REF) & 0xFF;
	for (uint32_t i = first; i < last; ++i) {
		const struct HollyCorePoly* P = &C->polys[i];
		unsigned mode = punchThrough ? 6 : P->isp >> 29;
		bool write = !(P->isp & (1u << 26));
		int span[4];
		if (!coreSpan(P, T->tx, T->ty, T->isp, span)) {
			continue;
		}
		for (int y = span[1]; y <= span[3]; ++y) {
			double py = T->ty * CORE_TILE + y + T->isp;
			for (int x = span[0]; x <= span[2]; ++x) {
				double px = T->tx * CORE_TILE + x + T->isp;
				unsigned pixel = y * CORE_TILE + x;
				if (!coreCovers(P, px, py)) {
					continue;
				}
				float z = (float) corePlaneAt(&P->z, px - P->x0, py - P->y0);
				if (!coreCompare(mode, z, C->depth[pixel])) {
					continue;
				}
				if (punchThrough) {
					double sx = T->tx * CORE_TILE + x + T->tsp, sy = T->ty * CORE_TILE + y + T->tsp;
					if (coreShade(H, P, sx, sy, false) >> 24 < reference) {
						continue;
					}
				}
				if (write) {
					C->depth[pixel] = z;
				}
				C->tag[pixel] = i;
				C->dirty[pixel] = 1;
			}
		}
	}
}

// The translucent list sorted for each pixel: chunks of ISP_FEED_CFG's cache size (in vertices, three
// a triangle and four a quad), each drawn in layers from the back: a layer takes, in each pixel, the
// farthest polygon (lowest Z; of two the same, the one that came first) behind none drawn yet and not
// behind the depth buffer.
static void coreAutoSort(struct Holly* H, struct HollyCore* C, const struct CoreTile* T, uint32_t first, uint32_t last, uint32_t volumesFirst, uint32_t volumesLast) {
	unsigned cache = (HOLLY_PVR(H, PVR_ISP_FEED_CFG) >> 14) & 0x3FF;
	cache = cache < 32 ? 32 : cache;
	for (uint32_t start = first; start < last;) {
		uint32_t end = start;
		for (unsigned vertices = 0; end < last;) {
			unsigned n = C->polys[end].corners;
			if (vertices + n > cache && end > start) {
				break;
			}
			vertices += n;
			++end;
		}
		for (unsigned pixel = 0; pixel < CORE_PIXELS; ++pixel) {
			C->lastZ[pixel] = -1.0f / 0.0f;
			C->lastPoly[pixel] = 0;
		}
		for (;;) {
			bool any = false;
			for (unsigned pixel = 0; pixel < CORE_PIXELS; ++pixel) {
				C->layerPoly[pixel] = HOLLY_TA_NONE;
			}
			for (uint32_t i = start; i < end; ++i) {
				const struct HollyCorePoly* P = &C->polys[i];
				int span[4];
				if (!coreSpan(P, T->tx, T->ty, T->isp, span)) {
					continue;
				}
				for (int y = span[1]; y <= span[3]; ++y) {
					double py = T->ty * CORE_TILE + y + T->isp;
					for (int x = span[0]; x <= span[2]; ++x) {
						double px = T->tx * CORE_TILE + x + T->isp;
						unsigned pixel = y * CORE_TILE + x;
						if (!coreCovers(P, px, py)) {
							continue;
						}
						float z = (float) corePlaneAt(&P->z, px - P->x0, py - P->y0);
						if (!(z >= C->depth[pixel])) {
							continue;
						}
						// after the last layer's, and before this layer's so far
						bool after = z > C->lastZ[pixel] || (z == C->lastZ[pixel] && i > C->lastPoly[pixel]);
						bool before = C->layerPoly[pixel] == HOLLY_TA_NONE || z < C->layerZ[pixel];
						if (after && before) {
							C->layerZ[pixel] = z;
							C->layerPoly[pixel] = i;
							any = true;
						}
					}
				}
			}
			if (!any) {
				break;
			}
			if (volumesFirst < volumesLast) {
				memset(C->area, 0, sizeof(C->area));
				coreVolumes(C, T, volumesFirst, volumesLast, C->layerZ);
			}
			for (unsigned pixel = 0; pixel < CORE_PIXELS; ++pixel) {
				uint32_t i = C->layerPoly[pixel];
				if (i == HOLLY_TA_NONE) {
					continue;
				}
				const struct HollyCorePoly* P = &C->polys[i];
				double sx = T->tx * CORE_TILE + pixel % CORE_TILE + T->tsp, sy = T->ty * CORE_TILE + pixel / CORE_TILE + T->tsp;
				bool area = P->shadow && C->area[pixel] && volumesFirst < volumesLast;
				coreBlend(C, pixel, P->tsp[area && P->volumes], coreShade(H, P, sx, sy, area));
				C->lastZ[pixel] = C->layerZ[pixel];
				C->lastPoly[pixel] = i;
			}
		}
		start = end;
	}
}

// The translucent list as it came: each polygon drawn where it passes its depth compare
static void corePreSort(struct Holly* H, struct HollyCore* C, const struct CoreTile* T, uint32_t first, uint32_t last) {
	for (uint32_t i = first; i < last; ++i) {
		const struct HollyCorePoly* P = &C->polys[i];
		unsigned mode = P->isp >> 29;
		bool write = !(P->isp & (1u << 26));
		int span[4];
		if (!coreSpan(P, T->tx, T->ty, T->isp, span)) {
			continue;
		}
		for (int y = span[1]; y <= span[3]; ++y) {
			double py = T->ty * CORE_TILE + y + T->isp;
			for (int x = span[0]; x <= span[2]; ++x) {
				double px = T->tx * CORE_TILE + x + T->isp;
				unsigned pixel = y * CORE_TILE + x;
				if (!coreCovers(P, px, py)) {
					continue;
				}
				float z = (float) corePlaneAt(&P->z, px - P->x0, py - P->y0);
				if (!coreCompare(mode, z, C->depth[pixel])) {
					continue;
				}
				if (write) {
					C->depth[pixel] = z;
				}
				double sx = T->tx * CORE_TILE + x + T->tsp, sy = T->ty * CORE_TILE + y + T->tsp;
				coreBlend(C, pixel, P->tsp[0], coreShade(H, P, sx, sy, false));
			}
		}
	}
}

// ---- The frame buffer

// A pixel packed as FB_W_CTRL's pack mode (bits 0-2) has it, written at a (a 32-bit path offset, or a
// 64-bit one with bit 24 of the start address set): 0 0555 with K (FB_W_CTRL bits 8-15) bit 7 at the
// top, 1 565, 2 4444, 3 1555 (alpha 1 at the threshold, bits 16-23, or over), 4 888 in three bytes,
// 5 0888 with K at the top, 6 8888. The fractions are dropped: no dither yet.
static void coreWritePixel(struct Holly* H, uint32_t a, bool path64, uint32_t control, uint32_t c) {
	uint32_t r = coreChannel(c, 16), g = coreChannel(c, 8), b = coreChannel(c, 0), alpha = c >> 24, k = coreChannel(control, 8), v;
	unsigned bytes = 2;
	switch (control & 7) {
	case 0: v = (k >> 7) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3; break;
	case 1: v = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3; break;
	case 2: v = (alpha >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4; break;
	case 3: v = (alpha >= coreChannel(control, 16)) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3; break;
	case 4: v = c & 0xFFFFFF; bytes = 3; break;
	case 5: v = k << 24 | (c & 0xFFFFFF); bytes = 4; break;
	default: v = c; bytes = 4; break;
	}
	for (unsigned i = 0; i < bytes; ++i) {
		uint32_t at = (a + i) & H->vramMask;
		at = path64 ? at : hollyVram32(at);
		H->vram[at] = (uint8_t) (v >> (8 * i));
		HOLLY_VRAM_WRITTEN(H, at);
	}
}

// A line of pixels out to the frame buffer, line y of the field: halved across with SCALER_CTL bit 16
// (each two averaged), clipped to FB_X_CLIP and FB_Y_CLIP, from FB_W_SOF1 (FB_W_SOF2 for the second
// field with SCALER_CTL's interlace).
static void coreWriteLine(struct Holly* H, unsigned y, unsigned x0, const uint32_t* line, unsigned n) {
	uint32_t scaler = HOLLY_PVR(H, PVR_SCALER_CTL), control = HOLLY_PVR(H, PVR_FB_W_CTRL);
	uint32_t xclip = HOLLY_PVR(H, PVR_FB_X_CLIP), yclip = HOLLY_PVR(H, PVR_FB_Y_CLIP);
	if (y < (yclip & 0x3FF) || y > ((yclip >> 16) & 0x3FF)) {
		return;
	}
	uint32_t start = HOLLY_PVR(H, (scaler & 0x60000) == 0x60000 ? PVR_FB_W_SOF2 : PVR_FB_W_SOF1);
	bool path64 = start & 0x01000000, half = scaler & 0x10000;
	static const uint8_t size[8] = { 2, 2, 2, 2, 3, 4, 4, 4 };
	uint32_t stride = (HOLLY_PVR(H, PVR_FB_W_LINESTRIDE) & 0x1FF) * 8, bytes = size[control & 7];
	for (unsigned i = 0; i < n; i += half ? 2 : 1) {
		unsigned x = half ? (x0 + i) / 2 : x0 + i;
		if (x < (xclip & 0x7FF) || x > ((xclip >> 16) & 0x7FF)) {
			continue;
		}
		uint32_t c = line[i];
		if (half) {
			uint32_t d = line[i + 1];
			c = 0;
			for (unsigned s = 0; s < 32; s += 8) {
				c |= ((coreChannel(line[i], s) + coreChannel(d, s) + 1) / 2) << s;
			}
		}
		coreWritePixel(H, (start & 0xFFFFFF) + y * stride + x * bytes, path64, control, c);
	}
}

// The scaler's picture (SCALER_CTL bits 0-15, 0x400 for 1): the screen as drawn, filtered down three
// lines at a time (Y_COEFF: bits 0-7 the lines either side, 8-15 the middle, 0x80 a half) when it
// shrinks, a line taken every factor over 0x400 lines; with the interlace bit, the field's lines only.
static void coreScale(struct Holly* H, struct HollyCore* C) {
	uint32_t scaler = HOLLY_PVR(H, PVR_SCALER_CTL), factor = scaler & 0xFFFF, coeff = HOLLY_PVR(H, PVR_Y_COEFF);
	bool interlace = scaler & 0x20000, field = scaler & 0x40000, filter = factor > 0x400;
	unsigned width = C->screenWidth, height = C->screenHeight;
	uint32_t line[CORE_SCREEN_WIDTH];
	factor = factor ? factor : 0x400;
	for (unsigned j = 0;; ++j) {
		uint64_t s = interlace ? ((uint64_t) (2 * j + field) * factor) >> 11 : ((uint64_t) j * factor) >> 10;
		if (s >= height || j >= 1024) {
			break;
		}
		const uint32_t* mid = C->screen + s * CORE_SCREEN_WIDTH;
		if (!filter) {
			coreWriteLine(H, j, 0, mid, width);
			continue;
		}
		const uint32_t* up = s ? mid - CORE_SCREEN_WIDTH : mid;
		const uint32_t* down = s + 1 < height ? mid + CORE_SCREEN_WIDTH : mid;
		uint32_t outer = coeff & 0xFF, middle = (coeff >> 8) & 0xFF;
		for (unsigned x = 0; x < width; ++x) {
			uint32_t c = 0;
			for (unsigned k = 0; k < 32; k += 8) {
				uint32_t v = (coreChannel(up[x], k) * outer + coreChannel(mid[x], k) * middle + coreChannel(down[x], k) * outer) >> 8;
				c |= (v > 255 ? 255 : v) << k;
			}
			line[x] = c;
		}
		coreWriteLine(H, j, 0, line, width);
	}
}

// The tile's accumulation buffer out: straight to the frame buffer at the scale of 1, else onto the
// screen for the scaler at the end
static void coreFlush(struct Holly* H, struct HollyCore* C, const struct CoreTile* T, bool scaled) {
	unsigned x0 = T->tx * CORE_TILE, y0 = T->ty * CORE_TILE;
	if (!scaled) {
		for (unsigned y = 0; y < CORE_TILE; ++y) {
			coreWriteLine(H, y0 + y, x0, C->colour[0] + y * CORE_TILE, CORE_TILE);
		}
		return;
	}
	if (!C->screen || x0 + CORE_TILE > CORE_SCREEN_WIDTH || y0 + CORE_TILE > CORE_SCREEN_HEIGHT) {
		return;
	}
	for (unsigned y = 0; y < CORE_TILE; ++y) {
		memcpy(C->screen + (y0 + y) * CORE_SCREEN_WIDTH + x0, C->colour[0] + y * CORE_TILE, 4 * CORE_TILE);
	}
	C->screenWidth = x0 + CORE_TILE > C->screenWidth ? x0 + CORE_TILE : C->screenWidth;
	C->screenHeight = y0 + CORE_TILE > C->screenHeight ? y0 + CORE_TILE : C->screenHeight;
}

// ---- The render

// The background, which a tile's depth clear puts in every pixel: a quad's three vertices at
// ISP_BACKGND_T (bits 3-23 the parameters' address in words from PARAM_BASE, 0-2 the first vertex,
// 24-26 the skip, 27 the shadow), at ISP_BACKGND_D's depth (its low four bits dropped).
static int coreBackground(struct Holly* H, struct HollyCore* C) {
	uint32_t tag = HOLLY_TPVR(H, PVR_ISP_BACKGND_T), params = HOLLY_TPVR(H, PVR_PARAM_BASE) & 0xF00000;
	bool shadow = (tag >> 27) & 1, volumes = shadow && !(HOLLY_TPVR(H, PVR_FPU_SHAD_SCALE) & 0x100);
	unsigned skip = (tag >> 24) & 7, vertexWords = 3 + skip * (volumes ? 2 : 1), first = tag & 7;
	unsigned index[3] = { first, first + 1, first + 2 };
	return coreSetup(H, C, params + ((tag >> 3) & 0x1FFFFF) * 4, volumes ? 5 : 3, vertexWords, index, 3, false, shadow, volumes, TA_LIST_OPAQUE, true);
}

// The NAOMI 2's two region arrays for a render (C->second, C->namedFirst): the tiles the first CLX2's
// names, and whether the second's (where the first's is, in its own video RAM) is walked after it. The
// BIOS and games split the tiles between the two like a chessboard's squares; when the first's names
// every tile within its extent, the second's has none to add (as many entries as video RAM holds, as
// the walks take).
static void hollyRegions(const struct Holly* H, struct HollyCore* C) {
	memset(C->namedFirst, 0, sizeof(C->namedFirst));
	C->second = false;
	if (!H->vramB) {
		return;
	}
	uint32_t region = HOLLY_TPVR(H, PVR_REGION_BASE) & 0xFFFFFC;
	unsigned step = HOLLY_TPVR(H, PVR_FPU_PARAM_CFG) & (1u << 21) ? 24 : 20, most[2] = { 0, 0 }, count = 0;
	for (unsigned budget = (H->vramMask + 1) / 4 / CORE_PIXELS; budget; --budget) {
		uint32_t control = taRegion(H, region);
		unsigned tx = (control >> 2) & 63, ty = (control >> 8) & 63;
		count += !(C->namedFirst[ty] >> tx & 1);
		C->namedFirst[ty] |= 1ull << tx;
		most[0] = tx > most[0] ? tx : most[0];
		most[1] = ty > most[1] ? ty : most[1];
		region += step;
		if (control & 0x80000000) {
			C->second = count < (most[0] + 1) * (most[1] + 1);
			return;
		}
	}
}

// What the walk of the region array gives for a tile: its entry's control word (its bits 28 and 30 set for one
// the render leaves alone) and its five lists' pointers
struct CoreEntry {
	uint32_t control, list[5];
};

// The next entry, at *region: false when the render may read no more
static bool coreEntryNext(const struct Holly* H, struct HollyCore* C, uint32_t* region, struct CoreEntry* E) {
	if (C->budget < CORE_PIXELS) {
		return false;
	}
	C->budget -= CORE_PIXELS;
	bool type2 = HOLLY_PVR(H, PVR_FPU_PARAM_CFG) & (1u << 21);
	E->control = taRegion(H, *region);
	bool others = taRegionOthers(C, *region, E->control);
	for (unsigned i = 0; i < 5; ++i) {
		E->list[i] = !others && (i < 4 || type2) ? taRegion(H, *region + 4 + 4 * i) : 0x80000000;
	}
	E->control |= others ? 0x50000000 : 0;  // (no depth clear, no flush)
	*region += type2 ? 24 : 20;
	return true;
}

static struct CoreTile coreTileOf(const struct Holly* H, const struct CoreEntry* E) {
	uint32_t half = HOLLY_PVR(H, PVR_HALF_OFFSET);
	return (struct CoreTile) { (E->control >> 2) & 63, (E->control >> 8) & 63, half & 1 ? 0.5 : 0, half & 2 ? 0.5 : 0 };
}

// A tile drawn into the accumulation buffer
static void coreTileDraw(struct Holly* H, struct HollyCore* C, const struct CoreEntry* E) {
	const struct CoreTile T = coreTileOf(H, E);
	uint32_t control = E->control;
	const uint32_t* list = E->list;
	bool type2 = HOLLY_PVR(H, PVR_FPU_PARAM_CFG) & (1u << 21), clears = !(control & 0x40000000);
	C->count = 0;
	memset(C->dirty, 0, sizeof(C->dirty));
	if (clears) {
		// the depth clear: the background everywhere
		int background = coreBackground(H, C);
		float z = taFloat(HOLLY_PVR(H, PVR_ISP_BACKGND_D) & ~15u);
		for (unsigned pixel = 0; pixel < CORE_PIXELS; ++pixel) {
			C->depth[pixel] = z;
			C->tag[pixel] = background < 0 ? HOLLY_TA_NONE : (uint32_t) background;
			C->dirty[pixel] = 1;
		}
	}
	// the opaque polygons, then the punch-through ones, then their modifier volumes' areas, then
	// what they show shaded
	uint32_t opaque = C->count;
	coreList(H, C, list[0], TA_LIST_OPAQUE);
	uint32_t punchThrough = C->count;
	coreList(H, C, list[4], TA_LIST_PUNCH_THROUGH);
	uint32_t volumes = C->count;
	coreList(H, C, list[1], TA_LIST_OPAQUE_MODIFIER);
	uint32_t end = C->count;
	coreDepth(H, C, &T, opaque, punchThrough, false);
	coreDepth(H, C, &T, punchThrough, volumes, true);
	memset(C->area, 0, sizeof(C->area));
	if (volumes < end) {
		coreVolumes(C, &T, volumes, end, C->depth);
	}
	for (unsigned pixel = 0; pixel < CORE_PIXELS; ++pixel) {
		if (!C->dirty[pixel] || C->tag[pixel] == HOLLY_TA_NONE) {
			C->tied = C->tied || clears;  // (it shows what the tile before left there)
			continue;
		}
		const struct HollyCorePoly* P = &C->polys[C->tag[pixel]];
		bool area = P->shadow && C->area[pixel];
		double sx = T.tx * CORE_TILE + pixel % CORE_TILE + T.tsp, sy = T.ty * CORE_TILE + pixel / CORE_TILE + T.tsp;
		uint32_t colour = coreShade(H, P, sx, sy, area), tsp = P->tsp[area && P->volumes];
		if (P->list == TA_LIST_PUNCH_THROUGH) {
			colour |= 0xFF000000;  // drawn with an alpha of 1
		}
		if (C->watch && clears && tsp >> 26 != (1u << 3) && !(tsp >> 26 == (4u << 3 | 5) && colour >> 24 == 255)) {
			C->tied = true;  // (blended with what the tile before left)
		}
		coreBlend(C, pixel, tsp, colour);
	}
	// the translucent polygons: pre-sorted (the region's bit 29 with type 2 entries, else
	// ISP_FEED_CFG bit 0), or sorted here with their modifier volumes
	bool preSort = type2 ? control & 0x20000000 : HOLLY_PVR(H, PVR_ISP_FEED_CFG) & 1;
	uint32_t translucent = C->count;
	coreList(H, C, list[2], TA_LIST_TRANSLUCENT);
	uint32_t translucentVolumes = C->count;
	if (!preSort) {
		coreList(H, C, list[3], TA_LIST_TRANSLUCENT_MODIFIER);
	}
	if (preSort) {
		corePreSort(H, C, &T, translucent, translucentVolumes);
	} else {
		coreAutoSort(H, C, &T, translucent, translucentVolumes, translucentVolumes, C->count);
	}
}

static inline bool coreScaled(const struct Holly* H) {
	uint32_t scaler = HOLLY_PVR(H, PVR_SCALER_CTL);
	return (scaler & 0xFFFF) != 0x400 || (scaler & 0x20000);
}

// Before a render's first tile
static uint32_t coreBegin(const struct Holly* H, struct HollyCore* C) {
	if (coreScaled(H) && !C->screen) {
		C->screen = calloc(CORE_SCREEN_WIDTH * CORE_SCREEN_HEIGHT, 4);
	}
	C->screenWidth = C->screenHeight = 0;
	hollyRegions(H, C);
	// as many words of object lists as video RAM holds, a region entry counting as a tile's worth
	C->budget = (H->vramMask + 1) / 4;
	return HOLLY_PVR(H, PVR_REGION_BASE) & 0xFFFFFC;
}

static void hollyRender(struct Holly* H, struct HollyCore* C) {
	uint32_t region = coreBegin(H, C);
	bool scaled = coreScaled(H);
	struct CoreEntry E;
	while (coreEntryNext(H, C, &region, &E)) {
		coreTileDraw(H, C, &E);
		if (!(E.control & 0x10000000)) {
			const struct CoreTile T = coreTileOf(H, &E);
			coreFlush(H, C, &T, scaled && C->screen);
		}
		if ((E.control & 0x80000000) && !taRegionMore(H, C, &region)) {
			break;
		}
	}
	if (scaled && C->screen) {
		coreScale(H, C);
	}
}

// ---- A render for a renderer on the GPU (holly.h's struct HollyScene)

static struct HollyScenePoly* coreSceneNew(struct HollyScene* S) {
	if (S->count == S->capacity) {
		uint32_t capacity = S->capacity ? 2 * S->capacity : 1024;
		struct HollyScenePoly* polys = realloc(S->polys, capacity * sizeof(*polys));
		if (!polys) {
			return NULL;
		}
		S->polys = polys;
		S->capacity = capacity;
	}
	return &S->polys[S->count++];
}

// Room for n more vertices, which aren't counted yet
static bool coreSceneRoom(struct HollyScene* S, uint32_t n) {
	if (S->vertexCount + n > S->vertexCapacity) {
		uint32_t capacity = S->vertexCapacity ? 2 * S->vertexCapacity : 4096;
		capacity = capacity < S->vertexCount + n ? S->vertexCount + n : capacity;
		struct HollySceneVertex* vertices = realloc(S->vertices, capacity * sizeof(*vertices));
		if (!vertices) {
			return false;
		}
		S->vertices = vertices;
		S->vertexCapacity = capacity;
	}
	return true;
}

// The last word of a polygon's vertices
static inline uint32_t coreSceneFlags(unsigned list, bool shadow, bool volumes) {
	return (list == HOLLY_SCENE_PUNCH_THROUGH ? HOLLY_SCENE_F_PUNCH_THROUGH : 0u) | (shadow ? HOLLY_SCENE_F_SHADOW : 0u) |
	       (volumes ? HOLLY_SCENE_F_VOLUMES : 0u) | (list == HOLLY_SCENE_BACKGROUND ? HOLLY_SCENE_F_BACKGROUND : 0u);
}

// A polygon set up (P, from coreSetup) into the scene, its corners at x and y: Z, U, V and the colours
// at each from its planes, as coreShade() finds them at a pixel
static bool coreSceneAdd(struct HollyScene* S, const struct HollyCorePoly* P, const double* x, const double* y, unsigned corners, uint32_t key, unsigned list) {
	struct HollyScenePoly* Q = coreSceneRoom(S, corners) ? coreSceneNew(S) : NULL;
	if (!Q) {
		return false;
	}
	*Q = (struct HollyScenePoly) { .isp = P->isp, .tsp = { P->tsp[0], P->tsp[1] }, .tcw = { P->tcw[0], P->tcw[1] }, .list = (uint8_t) list,
	                               .shadow = P->shadow, .volumes = P->volumes, .corners = (uint8_t) corners, .key = key };
	bool modifier = list == HOLLY_SCENE_OPAQUE_MODIFIER || list == HOLLY_SCENE_TRANSLUCENT_MODIFIER;
	bool textured = P->isp & (1u << 25), offset = textured && (P->isp & (1u << 24)), gouraud = P->isp & (1u << 23);
	for (unsigned i = 0; i < corners; ++i) {
		double dx = x[i] - P->x0, dy = y[i] - P->y0, z = corePlaneAt(&P->z, dx, dy);
		Q->at[i] = S->vertexCount;
		struct HollySceneVertex* V = &S->vertices[S->vertexCount++];
		*V = (struct HollySceneVertex) { .x = (float) x[i], .y = (float) y[i], .z = (float) z,
		                                 .words = { P->isp, P->tsp[0], P->tcw[0], P->tsp[1], P->tcw[1], coreSceneFlags(list, P->shadow, P->volumes) } };
		if (modifier) {
			continue;
		}
		for (unsigned vol = 0; vol < 2; ++vol) {
			if (vol && !P->volumes) {
				// a polygon without a second volume has its first's twice
				V->uv[2] = V->uv[0];
				V->uv[3] = V->uv[1];
				V->colours[2] = V->colours[0];
				V->colours[3] = V->colours[1];
				break;
			}
			const struct CorePlane* A = P->attr[vol];
			if (textured) {
				V->uv[2 * vol] = (float) (corePlaneAt(&A[0], dx, dy) / z);
				V->uv[2 * vol + 1] = (float) (corePlaneAt(&A[1], dx, dy) / z);
			}
			if (gouraud) {
				V->colours[2 * vol] = coreArgb(coreByte(corePlaneAt(&A[2], dx, dy) / z), coreByte(corePlaneAt(&A[3], dx, dy) / z), coreByte(corePlaneAt(&A[4], dx, dy) / z), coreByte(corePlaneAt(&A[5], dx, dy) / z));
				V->colours[2 * vol + 1] = offset ? coreArgb(coreByte(corePlaneAt(&A[6], dx, dy) / z), coreByte(corePlaneAt(&A[7], dx, dy) / z), coreByte(corePlaneAt(&A[8], dx, dy) / z), coreByte(corePlaneAt(&A[9], dx, dy) / z)) : 0;
			} else {
				V->colours[2 * vol] = P->base[vol];
				V->colours[2 * vol + 1] = offset ? P->offset[vol] : 0;
			}
		}
	}
	return true;
}

// Word i of a polygon at p (a 32-bit path offset): from its words 8 bytes apart, or looked up
static inline uint32_t coreWord(const struct Holly* H, const uint8_t* words, uint32_t p, unsigned i) {
	if (!words) {
		return taRead(H, p + 4 * i);
	}
	uint32_t v;
	memcpy(&v, words + 8 * (size_t) i, 4);
	return v;
}

// A triangle that isn't culled into the scene: its corners the vertices index of the polygon at p, their
// places x and y, the strip's before it already there
static inline __attribute__((always_inline)) bool coreScenePut(struct Holly* H, struct HollyScene* S, const uint8_t* words, uint32_t p, unsigned header, unsigned vertexWords, const unsigned* index, const double* x, const double* y, uint32_t isp, bool shadow, bool volumes, unsigned list, uint32_t key) {
	uint32_t at[3];
	for (unsigned i = 0; i < 3; ++i) {
		at[i] = header + vertexWords * index[i];
	}
	struct HollyScenePoly* Q = coreSceneRoom(S, 3) ? coreSceneNew(S) : NULL;
	if (!Q) {
		return false;
	}
	uint32_t tsp0 = coreWord(H, words, p, 1), tcw0 = coreWord(H, words, p, 2);
	uint32_t tsp1 = volumes ? coreWord(H, words, p, 3) : tsp0, tcw1 = volumes ? coreWord(H, words, p, 4) : tcw0;
	*Q = (struct HollyScenePoly) { .isp = isp, .tsp = { tsp0, tsp1 }, .tcw = { tcw0, tcw1 }, .list = (uint8_t) list, .shadow = shadow,
	                               .volumes = volumes, .corners = 3, .key = key };
	bool modifier = list == HOLLY_SCENE_OPAQUE_MODIFIER || list == HOLLY_SCENE_TRANSLUCENT_MODIFIER;
	bool textured = isp & (1u << 25), offset = textured && (isp & (1u << 24)), gouraud = isp & (1u << 23), uv16 = isp & (1u << 22);
	unsigned skip = (vertexWords - 3) / (volumes ? 2 : 1), uvWords = textured ? uv16 ? 1 : 2 : 0;
	// The strip's corners made for the triangles before, unless each triangle has colours of its own
	uint32_t strip = p << 2 | (uint32_t) shadow << 1 | volumes;
	if (S->stripKey != strip) {
		S->stripKey = strip;
		memset(S->strip, 0xFF, sizeof(S->strip));
	}
	for (unsigned i = 0; i < 3; ++i) {
		if ((gouraud || modifier) && S->strip[index[i]] != HOLLY_TA_NONE) {
			Q->at[i] = S->strip[index[i]];
			continue;
		}
		Q->at[i] = S->strip[index[i]] = S->vertexCount;
		struct HollySceneVertex* V = &S->vertices[S->vertexCount++];
		V->x = (float) x[i];
		V->y = (float) y[i];
		V->z = taFloat(coreWord(H, words, p, at[i] + 2));
		V->words[0] = isp;
		V->words[1] = tsp0;
		V->words[2] = tcw0;
		V->words[3] = tsp1;
		V->words[4] = tcw1;
		V->words[5] = coreSceneFlags(list, shadow, volumes);
		if (modifier) {
			memset(V->uv, 0, sizeof(V->uv));
			memset(V->colours, 0, sizeof(V->colours));
			continue;
		}
		for (unsigned vol = 0; vol <= (unsigned) volumes; ++vol) {
			uint32_t v = at[i] + 3 + skip * vol;
			if (!textured) {
				V->uv[2 * vol] = V->uv[2 * vol + 1] = 0;
			} else if (uv16) {
				uint32_t w = coreWord(H, words, p, v);
				V->uv[2 * vol] = taFloat(w & 0xFFFF0000);
				V->uv[2 * vol + 1] = taFloat(w << 16);
			} else {
				V->uv[2 * vol] = taFloat(coreWord(H, words, p, v));
				V->uv[2 * vol + 1] = taFloat(coreWord(H, words, p, v + 1));
			}
			// (flat: vertex C's colours over it all)
			v = (gouraud ? at[i] : at[2]) + 3 + skip * vol + uvWords;
			V->colours[2 * vol] = coreWord(H, words, p, v);
			V->colours[2 * vol + 1] = offset ? coreWord(H, words, p, v + 1) : 0;
		}
		if (!volumes) {
			// a polygon without a second volume has its first's twice
			memcpy(V->uv + 2, V->uv, 2 * sizeof(V->uv[0]));
			memcpy(V->colours + 2, V->colours, 2 * sizeof(V->colours[0]));
		}
	}
	return true;
}

// A triangle into the scene, as coreSetup() and coreSceneAdd() make it, but with each corner's Z, U, V
// and colours its vertex's own (which is what the planes through them give back there, but for
// rounding), so without the planes. False when it is culled, or there was no memory.
// words: where the polygon's words are, 8 bytes from each to the next, or NULL to look each one up.
static inline __attribute__((always_inline)) bool coreSceneTriangleAt(struct Holly* H, struct HollyScene* S, const uint8_t* words, uint32_t p, unsigned header, unsigned vertexWords, const unsigned* index, bool reverse, bool shadow, bool volumes, unsigned list, uint32_t key) {
	uint32_t isp = coreWord(H, words, p, 0), at[3];
	double x[3], y[3];
	for (unsigned i = 0; i < 3; ++i) {
		at[i] = header + vertexWords * index[i];
		x[i] = taFloat(coreWord(H, words, p, at[i]));
		y[i] = taFloat(coreWord(H, words, p, at[i] + 1));
	}
	double det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
	return !coreCulled(H, isp, det, reverse, false) && coreScenePut(H, S, words, p, header, vertexWords, index, x, y, isp, shadow, volumes, list, key);
}
static bool coreSceneTriangle(struct Holly* H, struct HollyScene* S, uint32_t p, unsigned header, unsigned vertexWords, const unsigned* index, bool reverse, bool shadow, bool volumes, unsigned list, uint32_t key) {
	// The 32-bit path's words are every other one of a 4 MB bank's: the polygon's place is worked out once
	// when it is in one bank
	uint32_t from = p & (H->vramMask & ~3u), to = from + 4 * (header + vertexWords * (index[2] + 1)) - 4;
	if (!((from ^ to) & ~0x3FFFFFu)) {
		return coreSceneTriangleAt(H, S, H->vram + hollyVram32(from), p, header, vertexWords, index, reverse, shadow, volumes, list, key);
	}
	return coreSceneTriangleAt(H, S, NULL, p, header, vertexWords, index, reverse, shadow, volumes, list, key);
}

// Where a polygon's corners are against its tiles, into out
static inline void coreSceneOut(const struct HollyScene* S, struct HollyScenePoly* Q) {
	static const TaInts bits = { HOLLY_SCENE_OUT_RIGHT, HOLLY_SCENE_OUT_BELOW, HOLLY_SCENE_OUT_RIGHT_FAR, HOLLY_SCENE_OUT_BELOW_FAR };
	float left = Q->tiles[0] ? (float) (Q->tiles[0] * CORE_TILE) : -INFINITY, top = Q->tiles[1] ? (float) (Q->tiles[1] * CORE_TILE) : -INFINITY;
	float right = (float) ((Q->tiles[2] + 1) * CORE_TILE) - 0.5f, bottom = (float) ((Q->tiles[3] + 1) * CORE_TILE) - 0.5f;
	// (as vectors for taColour()'s reason; a corner that isn't a number is out)
	TaFloats least = { left, top, left, top }, most = { right, bottom, right + 0.4375f, bottom + 0.4375f };
	TaInts before = { 0 }, after = { 0 };
	for (unsigned c = 0; c < Q->corners; ++c) {
		const struct HollySceneVertex* V = &S->vertices[Q->at[c]];
		TaFloats at = { V->x, V->y, V->x, V->y };
		before |= ~(at >= least);
		after |= ~(at <= most);
	}
	after &= bits;
	Q->out = ((before[0] | before[1]) & HOLLY_SCENE_OUT_BEFORE) | after[0] | after[1] | after[2] | after[3];
}

// The table of the polygons a list has given so far: a polygon's key (plus 1; 0 is a free place) and its
// place in the scene (HOLLY_TA_NONE if it was culled)
static uint32_t* coreSeen(struct HollyScene* S, uint32_t key) {
	uint32_t mask = S->seenSize - 1, i = (key * 0x9E3779B1u) >> 7 & mask;
	for (;; i = (i + 1) & mask) {
		if (S->seen[2 * i] == 0 || S->seen[2 * i] == key + 1) {
			return &S->seen[2 * i];
		}
	}
}

// Puts n polygons from start in their keys' order (the order the tile accelerator stored them): pairs of
// key and place sorted by key, 8 bits at a time, then the polygons moved into their order. Keys are
// unique, so it is the order qsort() with coreSceneKeys() gives. False without the memory for it.
static bool coreSceneSort(struct HollyScene* S, uint32_t start, uint32_t n) {
	struct HollyScenePoly* P = S->polys + start;
	uint32_t i = 1;
	while (i < n && P[i - 1].key <= P[i].key) {
		++i;
	}
	if (i >= n) {
		return true;
	}
	if (n > S->sortCapacity) {
		uint64_t* order = realloc(S->order, 2 * (size_t) n * sizeof(*order));
		S->order = order ? order : S->order;
		struct HollyScenePoly* spare = realloc(S->spare, n * sizeof(*spare));
		S->spare = spare ? spare : S->spare;
		if (!order || !spare) {
			return false;
		}
		S->sortCapacity = n;
	}
	uint64_t *a = S->order, *b = S->order + n;
	for (i = 0; i < n; ++i) {
		a[i] = (uint64_t) P[i].key << 32 | i;
	}
	for (unsigned shift = 32; shift < 64; shift += 8) {
		uint32_t count[257] = { 0 };
		for (i = 0; i < n; ++i) {
			++count[((a[i] >> shift) & 255) + 1];
		}
		if (count[((a[0] >> shift) & 255) + 1] == n) {
			continue;  // (every key the same in these bits)
		}
		for (unsigned d = 0; d < 256; ++d) {
			count[d + 1] += count[d];
		}
		for (i = 0; i < n; ++i) {
			b[count[(a[i] >> shift) & 255]++] = a[i];
		}
		uint64_t* t = a;
		a = b;
		b = t;
	}
	memcpy(S->spare, P, n * sizeof(*P));
	for (i = 0; i < n; ++i) {
		P[i] = S->spare[(uint32_t) a[i]];
	}
	return true;
}

static int coreSceneKeys(const void* a, const void* b) {
	uint32_t x = ((const struct HollyScenePoly*) a)->key, y = ((const struct HollyScenePoly*) b)->key;
	return x < y ? -1 : x > y;
}

// A polygon of a list at tile (tx, ty): set up into the scene the first time a tile gives it, and the
// box of its tiles grown each time
// A polygon of an object list into the scene: a triangle as coreSceneTriangle() makes it, a quad as
// coreSetup() and coreSceneAdd() do. False when it is culled, or there was no memory.
static bool coreSceneMake(struct Holly* H, struct HollyCore* C, struct HollyScene* S, uint32_t p, unsigned header, unsigned vertexWords, const unsigned* index, unsigned corners, bool reverse, bool shadow, bool volumes, unsigned list, uint32_t key) {
	if (corners == 3) {
		return coreSceneTriangle(H, S, p, header, vertexWords, index, reverse, shadow, volumes, list, key);
	}
	unsigned taList = list == HOLLY_SCENE_OPAQUE ? TA_LIST_OPAQUE : list == HOLLY_SCENE_PUNCH_THROUGH ? TA_LIST_PUNCH_THROUGH
	                  : list == HOLLY_SCENE_OPAQUE_MODIFIER ? TA_LIST_OPAQUE_MODIFIER : list == HOLLY_SCENE_TRANSLUCENT ? TA_LIST_TRANSLUCENT
	                  : TA_LIST_TRANSLUCENT_MODIFIER;
	C->count = 0;
	if (coreSetup(H, C, p, header, vertexWords, index, corners, reverse, shadow, volumes, taList, false) < 0) {
		return false;
	}
	double x[4], y[4];
	for (unsigned i = 0; i < corners; ++i) {
		uint32_t v = p + 4 * (header + vertexWords * index[i]);
		x[i] = taFloat(taRead(H, v));
		y[i] = taFloat(taRead(H, v + 4));
	}
	return coreSceneAdd(S, &C->polys[0], x, y, corners, key, list);
}

static void coreSceneOne(struct Holly* H, struct HollyCore* C, struct HollyScene* S, uint32_t p, unsigned k, unsigned header, unsigned vertexWords, const unsigned* index, unsigned corners, bool reverse, bool shadow, bool volumes, unsigned list, unsigned tx, unsigned ty) {
	uint32_t key = (p & H->vramMask) << 3 | k;
	if (2 * (S->seenCount + 1) > S->seenSize) {
		// the table grown: the keys put in again
		uint32_t size = S->seenSize ? 2 * S->seenSize : 4096, oldSize = S->seenSize, *old = S->seen;
		uint32_t* seen = calloc(2 * (size_t) size, sizeof(*seen));
		if (!seen) {
			return;
		}
		S->seen = seen;
		S->seenSize = size;
		for (uint32_t i = 0; i < oldSize; ++i) {
			if (old[2 * i]) {
				uint32_t* place = coreSeen(S, old[2 * i] - 1);
				place[0] = old[2 * i];
				place[1] = old[2 * i + 1];
			}
		}
		free(old);
	}
	uint32_t* place = coreSeen(S, key);
	if (place[0]) {
		if (place[1] != HOLLY_TA_NONE) {
			uint8_t* tiles = S->polys[place[1]].tiles;
			tiles[0] = tx < tiles[0] ? (uint8_t) tx : tiles[0];
			tiles[1] = ty < tiles[1] ? (uint8_t) ty : tiles[1];
			tiles[2] = tx > tiles[2] ? (uint8_t) tx : tiles[2];
			tiles[3] = ty > tiles[3] ? (uint8_t) ty : tiles[3];
		}
		return;
	}
	place[0] = key + 1;
	place[1] = HOLLY_TA_NONE;
	++S->seenCount;
	if (coreSceneMake(H, C, S, p, header, vertexWords, index, corners, reverse, shadow, volumes, list, key)) {
		struct HollyScenePoly* Q = &S->polys[S->count - 1];
		Q->tiles[0] = Q->tiles[2] = (uint8_t) tx;
		Q->tiles[1] = Q->tiles[3] = (uint8_t) ty;
		place[1] = S->count - 1;
	}
}

// One of the lists (the region entries' slot-th pointer) from every tile, as coreList() walks a tile's,
// each polygon once, then in the order the tile accelerator stored them
static void coreSceneList(struct Holly* H, struct HollyCore* C, struct HollyScene* S, unsigned slot, unsigned list) {
	uint32_t region = HOLLY_TPVR(H, PVR_REGION_BASE) & 0xFFFFFC, params = HOLLY_TPVR(H, PVR_PARAM_BASE) & 0xF00000;
	bool type2 = HOLLY_TPVR(H, PVR_FPU_PARAM_CFG) & (1u << 21);
	bool modifier = list == HOLLY_SCENE_OPAQUE_MODIFIER || list == HOLLY_SCENE_TRANSLUCENT_MODIFIER;
	bool selection = !(HOLLY_TPVR(H, PVR_FPU_SHAD_SCALE) & 0x100);
	uint32_t start = S->count;
	S->first[list] = start;
	S->stripKey = HOLLY_TA_NONE;
	if (S->seen) {
		memset(S->seen, 0, 2 * (size_t) S->seenSize * sizeof(*S->seen));
	}
	S->seenCount = 0;
	C->budget = (H->vramMask + 1) / 4;
	while (C->budget >= CORE_PIXELS) {
		C->budget -= CORE_PIXELS;
		uint32_t control = taRegion(H, region);
		uint32_t pointer = (slot < 4 || type2) && !taRegionOthers(C, region, control) ? taRegion(H, region + 4 + 4 * slot) : 0x80000000;
		region += type2 ? 24 : 20;
		unsigned tx = (control >> 2) & 63, ty = (control >> 8) & 63;
		for (uint32_t a = pointer & 0xFFFFFC; !(pointer & 0x80000000) && C->budget; --C->budget) {
			uint32_t e = taRead(H, a);
			unsigned kind = e >> 29;
			if (kind == 7) {
				if (e & 0x10000000) {
					break;
				}
				a = e & 0xFFFFFC;
				continue;
			}
			a += 4;
			bool shadow = !modifier && ((e >> 24) & 1), volumes = shadow && selection;
			unsigned skip = (e >> 21) & 7, vertexWords = 3 + skip * (volumes ? 2 : 1), header = volumes ? 5 : 3;
			uint32_t p = params + (e & 0x1FFFFF) * 4;
			if (!(e & 0x80000000)) {
				for (unsigned k = 0; k < 6; ++k) {
					if (e & (1u << (30 - k))) {
						unsigned index[3] = { k, k + 1, k + 2 };
						coreSceneOne(H, C, S, p, k, header, vertexWords, index, 3, k & 1, shadow, volumes, list, tx, ty);
					}
				}
			} else if (kind == 4 || kind == 5) {
				unsigned corners = kind == 4 ? 3 : 4, n = ((e >> 25) & 15) + 1;
				static const unsigned index[4] = { 0, 1, 2, 3 };
				for (unsigned i = 0; i < n; ++i) {
					coreSceneOne(H, C, S, p, 0, header, vertexWords, index, corners, false, shadow, volumes, list, tx, ty);
					p += 4 * (header + corners * vertexWords);
				}
			}
		}
		if ((control & 0x80000000) && !taRegionMore(H, C, &region)) {
			break;
		}
	}
	for (uint32_t i = start; i < S->count; ++i) {
		coreSceneOut(S, &S->polys[i]);
	}
	if (!coreSceneSort(S, start, S->count - start)) {
		qsort(S->polys + start, S->count - start, sizeof(*S->polys), coreSceneKeys);
	}
}

// Triangles of one strip, n from P, whose polygon at p is in one bank of the video RAM: as coreSceneMake()
// makes each, its corners' places and its culling's words read once
static void coreSceneStrip(struct Holly* H, struct HollyScene* S, const struct HollyTaPoly* P, uint32_t n, uint32_t p, const uint8_t* words, unsigned header, unsigned vertexWords, bool shadow, bool volumes, unsigned list) {
	uint32_t isp = coreWord(H, words, p, 0);
	unsigned mode = (isp >> 27) & 3;
	double least = mode ? coreAbs(taFloat(HOLLY_TPVR(H, PVR_FPU_CULL_VAL))) : 0, x[8], y[8];
	unsigned read = 0;  // (the corners read)
	for (uint32_t i = 0; i < n; ++i) {
		unsigned k = P[i].k;
		if (P[i].tiles[0] == 0xFF) {
			continue;
		}
		for (unsigned v = k; v < k + 3; ++v) {
			if (!(read >> v & 1)) {
				x[v] = taFloat(coreWord(H, words, p, header + vertexWords * v));
				y[v] = taFloat(coreWord(H, words, p, header + vertexWords * v + 1));
				read |= 1u << v;
			}
		}
		// (coreCulled()'s)
		double det = (x[k + 1] - x[k]) * (y[k + 2] - y[k]) - (x[k + 2] - x[k]) * (y[k + 1] - y[k]), facing = k & 1 ? -det : det;
		if (!(det != 0) || det != det || (mode && coreAbs(det) < least) || (mode == 2 && facing < 0) || (mode == 3 && facing > 0)) {
			continue;
		}
		unsigned index[3] = { k, k + 1, k + 2 };
		if (coreScenePut(H, S, words, p, header, vertexWords, index, x + k, y + k, isp, shadow, volumes, list, (p & H->vramMask) << 3 | k)) {
			struct HollyScenePoly* Q = &S->polys[S->count - 1];
			memcpy(Q->tiles, P[i].tiles, 4);
			coreSceneOut(S, Q);
		}
	}
}

// A run's polygons from the from-th to before the to-th into the scene; params is PARAM_BASE's
static void coreSceneRun(struct Holly* H, struct HollyCore* C, struct HollyScene* S, const struct HollyTaRun* M, unsigned list, uint32_t params, uint32_t from, uint32_t to) {
	static const unsigned array[4] = { 0, 1, 2, 3 };
	S->stripKey = HOLLY_TA_NONE;
	bool modifier = list == HOLLY_SCENE_OPAQUE_MODIFIER || list == HOLLY_SCENE_TRANSLUCENT_MODIFIER;
	for (uint32_t i = from; i < to; ++i) {
		const struct HollyTaPoly* P = &M->polys[i];
		if (P->tiles[0] == 0xFF) {
			continue;
		}
		bool shadow = !modifier && (P->bits & 8), volumes = shadow && M->selection;
		unsigned skip = P->bits & 7, vertexWords = 3 + skip * (volumes ? 2 : 1), header = volumes ? 5 : 3, k = P->k;
		uint32_t p = params + P->at * 4, key = (p & H->vramMask) << 3 | k;
		if (P->form == 0) {
			uint32_t n = 1;
			while (i + n < to && P[n].at == P->at && P[n].form == 0 && P[n].bits == P->bits) {
				++n;
			}
			uint32_t first = p & (H->vramMask & ~3u), last = first + 4 * (header + vertexWords * 8) - 4;
			if (!((first ^ last) & ~0x3FFFFFu)) {
				coreSceneStrip(H, S, P, n, p, H->vram + hollyVram32(first), header, vertexWords, shadow, volumes, list);
				i += n - 1;
				continue;
			}
		}
		unsigned strip[3] = { k, k + 1, k + 2 };
		bool made = P->form == 0 ? coreSceneMake(H, C, S, p, header, vertexWords, strip, 3, k & 1, shadow, volumes, list, key)
		                         : coreSceneMake(H, C, S, p, header, vertexWords, array, P->form == 1 ? 3 : 4, false, shadow, volumes, list, key);
		if (made) {
			memcpy(S->polys[S->count - 1].tiles, P->tiles, 4);
			coreSceneOut(S, &S->polys[S->count - 1]);
		}
	}
}

// The scene's polygons from start in the order they were stored
static void coreSceneOrder(struct HollyScene* S, uint32_t start) {
	if (!coreSceneSort(S, start, S->count - start)) {
		qsort(S->polys + start, S->count - start, sizeof(*S->polys), coreSceneKeys);
	}
}

// A run that has just ended may have its polygons made ahead of its render (hollyTaRunMake()). since: the
// thread's blocks before the run, all taken.
static inline void hollyTaRunEnded(struct Holly* H, struct HollyTaRun* M, uint64_t since) {
	struct HollyTaRuns* R = HOLLY_TA_RUNS(H);
	M->madeOk = !R->walk && M->count;
	M->madeAll = false;
	M->madeNext = 0;
	// (games write PARAM_BASE just before the render: to where the parameters went)
	M->madeBase = HOLLY_TPVR(H, PVR_TA_ISP_BASE) & 0xF00000;
	M->madeCull = HOLLY_TPVR(H, PVR_FPU_CULL_VAL);
	M->madeSince = since;
	if (M->madeOk) {
		R->madeLow = M->paramLow < R->madeLow ? M->paramLow : R->madeLow;
		R->madeHigh = M->paramHigh > R->madeHigh ? M->paramHigh : R->madeHigh;
	}
}

// The next most polygons of an ended run made (S lends what the sort keeps): whether there is more to do
static inline bool hollyTaRunMake(struct Holly* H, struct HollyCore* C, struct HollyScene* S, struct HollyTaRun* M, uint32_t most) {
	static const uint8_t listOf[5] = { HOLLY_SCENE_OPAQUE, HOLLY_SCENE_OPAQUE_MODIFIER, HOLLY_SCENE_TRANSLUCENT, HOLLY_SCENE_TRANSLUCENT_MODIFIER, HOLLY_SCENE_PUNCH_THROUGH };
	unsigned list = listOf[(M - HOLLY_TA_RUNS(H)->run) / 2];
	M->madeOk = M->madeOk && M->madeCull == HOLLY_TPVR(H, PVR_FPU_CULL_VAL);
	if (!M->madeOk || M->madeAll) {
		return false;
	}
	struct HollyScene* T = &M->made;
	if (!M->madeNext) {
		// (first a place for the background)
		T->count = T->vertexCount = 0;
		if (!coreSceneNew(T) || !coreSceneRoom(T, 4)) {
			return M->madeOk = false;
		}
		T->vertexCount = 4;
	}
	uint32_t to = M->count - M->madeNext > most ? M->madeNext + most : M->count;
	coreSceneRun(H, C, T, M, list, M->madeBase, M->madeNext, to);
	M->madeNext = to;
	M->madeAll = to == M->count;
	if (M->madeAll) {
		T->order = S->order;
		T->spare = S->spare;
		T->sortCapacity = S->sortCapacity;
		coreSceneOrder(T, 1);
		S->order = T->order;
		S->spare = T->spare;
		S->sortCapacity = T->sortCapacity;
		T->order = NULL;
		T->spare = NULL;
		T->sortCapacity = 0;
	}
	return !M->madeAll;
}

// Whether the CPU's side wrote over a run's parameters since it began
static bool coreMadeWritten(const struct HollyTaWrites* W, const struct HollyTaRun* M) {
	bool written = W->dropped > M->madeSince;
	for (unsigned i = 0; i < HOLLY_TA_WRITES; ++i) {
		written |= W->at[i] > M->madeSince && taMeet(W->low[i], W->high[i], M->paramLow, M->paramHigh);
	}
	return written;
}

// A run's polygons as they were made since it ended (what is left of them made now), if the render would
// make the same: nothing they were made from has changed. The render's first list takes them as they are;
// the others' are copied.
static bool coreSceneMade(struct Holly* H, struct HollyCore* C, struct HollyScene* S, struct HollyTaRun* M, unsigned list) {
	struct HollyTaRuns* R = HOLLY_TA_RUNS(H);
	if (!M->madeOk || M->madeBase != (HOLLY_TPVR(H, PVR_PARAM_BASE) & 0xF00000) || coreMadeWritten(&R->written, M) ||
	    (R->current >= 0 && taRunMeetsParams(&R->run[R->current], M))) {
		return false;
	}
	hollyTaRunMake(H, C, S, M, M->count);
	if (!M->madeOk || M->madeCull != HOLLY_TPVR(H, PVR_FPU_CULL_VAL)) {
		return false;
	}
	struct HollyScene* T = &M->made;
	uint32_t n = T->count - 1, vertices = T->vertexCount - 4;
	// The run may be of another list the region array names again as this one: modifier volumes are then
	// the same but for their list, polygons aren't
	if (n && T->polys[1].list != list) {
		if (list != HOLLY_SCENE_OPAQUE_MODIFIER && list != HOLLY_SCENE_TRANSLUCENT_MODIFIER) {
			return false;
		}
		for (uint32_t i = 1; i <= n; ++i) {
			T->polys[i].list = (uint8_t) list;
		}
	}
	if (S->count == 1 && S->vertexCount == 4) {
		T->polys[0] = S->polys[0];
		memcpy(T->vertices, S->vertices, 4 * sizeof(*T->vertices));
		struct HollyScene room = *S;
		S->polys = T->polys;
		S->count = T->count;
		S->capacity = T->capacity;
		S->vertices = T->vertices;
		S->vertexCount = T->vertexCount;
		S->vertexCapacity = T->vertexCapacity;
		T->polys = room.polys;
		T->capacity = room.capacity;
		T->vertices = room.vertices;
		T->vertexCapacity = room.vertexCapacity;
		M->madeOk = false;  // (a second render of the same lists makes them again)
		return true;
	}
	if (S->count + n > S->capacity) {
		uint32_t capacity = S->count + n + 1024;
		struct HollyScenePoly* polys = realloc(S->polys, capacity * sizeof(*polys));
		if (!polys) {
			return false;
		}
		S->polys = polys;
		S->capacity = capacity;
	}
	if (!coreSceneRoom(S, vertices)) {
		return false;
	}
	memcpy(S->vertices + S->vertexCount, T->vertices + 4, vertices * sizeof(*T->vertices));
	for (uint32_t i = 0; i < n; ++i) {
		struct HollyScenePoly* Q = &S->polys[S->count + i];
		*Q = T->polys[1 + i];
		for (unsigned c = 0; c < 4; ++c) {
			Q->at[c] += S->vertexCount - 4;
		}
	}
	S->count += n;
	S->vertexCount += vertices;
	return true;
}

// One of the lists from its run (holly.h's struct HollyTaRun) instead of the walk, when the walk would
// find the run's polygons: the run is usable (nothing wrote over its lists since, the list being taken
// included) and took FPU_SHAD_SCALE's two volumes as they are now; the region array names each of its
// tiles' lists where the run began it (a tile named twice, or not at all if its list is empty); the
// walk wouldn't run out of what it may read. Each polygon then comes as the walk makes it, with the
// tiles that listed it, and the list in the order the polygons were stored. False to walk it.
static bool coreSceneTaken(struct Holly* H, struct HollyCore* C, struct HollyScene* S, unsigned slot, unsigned list) {
	struct HollyTaRuns* R = HOLLY_TA_RUNS(H);
	if (!R || R->walk) {
		return false;
	}
	// The run whose lists the region array names: by its first list, the list's last run, the one
	// before it, or another list's of the same kind (modifier volumes or polygons) whose lists the
	// region array names again; the list's last if none
	struct HollyTaRun* M = &R->run[2 * slot + R->newest[slot]];
	{
		uint32_t region = HOLLY_TPVR(H, PVR_REGION_BASE) & 0xFFFFFC;
		bool type2 = HOLLY_TPVR(H, PVR_FPU_PARAM_CFG) & (1u << 21), last = false;
		for (unsigned entries = 0; entries < HOLLY_TILES && !last; ++entries) {
			uint32_t control = taRegion(H, region);
			uint32_t pointer = (slot < 4 || type2) && !taRegionOthers(C, region, control) ? taRegion(H, region + 4 + 4 * slot) : 0x80000000;
			region += type2 ? 24 : 20;
			last = (control & 0x80000000) && !taRegionMore(H, C, &region);
			if (pointer & 0x80000000) {
				continue;
			}
			unsigned tx = (control >> 2) & 63, ty = (control >> 8) & 63;
			static const uint8_t order[5][6] = {
				{ 0, 1, 4, 5, 8, 9 }, { 2, 3, 6, 7 }, { 4, 5, 0, 1, 8, 9 }, { 6, 7, 2, 3 }, { 8, 9, 0, 1, 4, 5 },
			};
			unsigned kinds = slot == 1 || slot == 3 ? 4 : 6;
			for (unsigned i = 0; i < kinds; ++i) {
				// (the list's own two, the newest first)
				unsigned r = i < 2 ? 2 * slot + (R->newest[slot] ^ i) : order[slot][i];
				struct HollyTaRun* N = &R->run[r];
				if (N->usable && tx < N->across && ty < N->down && N->start[ty * N->across + tx] == (pointer & 0xFFFFFC)) {
					M = N;
					break;
				}
			}
			break;
		}
	}
	bool selection = !(HOLLY_TPVR(H, PVR_FPU_SHAD_SCALE) & 0x100);
	unsigned why = !M->usable ? HOLLY_WHY_SPOILED : M->open ? HOLLY_WHY_OPEN : M->selection != selection ? HOLLY_WHY_SELECTION : 99;
	if (why == 99 && R->current >= 0) {
		const struct HollyTaRun* N = &R->run[R->current];
		if (taRunMeets(N, M)) {
			why = HOLLY_WHY_BEING_TAKEN;
		}
	}
	if (why != 99) {
		++R->why[why];
		return false;
	}
	uint32_t region = HOLLY_TPVR(H, PVR_REGION_BASE) & 0xFFFFFC;
	bool type2 = HOLLY_TPVR(H, PVR_FPU_PARAM_CFG) & (1u << 21), last = false;
	uint8_t named[HOLLY_TILES];
	unsigned tiles = M->across * M->down;
	memset(named, 0, tiles);
	uint64_t reads = 0;
	for (unsigned budget = (H->vramMask + 1) / 4; budget >= CORE_PIXELS && !last; budget -= CORE_PIXELS) {
		uint32_t control = taRegion(H, region);
		uint32_t pointer = (slot < 4 || type2) && !taRegionOthers(C, region, control) ? taRegion(H, region + 4 + 4 * slot) : 0x80000000;
		region += type2 ? 24 : 20;
		last = (control & 0x80000000) && !taRegionMore(H, C, &region);
		reads += CORE_PIXELS;
		if (pointer & 0x80000000) {
			continue;
		}
		unsigned tx = (control >> 2) & 63, ty = (control >> 8) & 63, t = ty * M->across + tx;
		if (tx >= M->across || ty >= M->down || (pointer & 0xFFFFFC) != M->start[t] || !M->ended[t]) {
			++R->why[tx >= M->across || ty >= M->down ? HOLLY_WHY_TILE : (pointer & 0xFFFFFC) != M->start[t] ? HOLLY_WHY_POINTER : HOLLY_WHY_UNENDED];
			return false;
		}
		named[t] = 1;
		reads += M->words[t];
	}
	if (!last || reads > (H->vramMask + 1) / 4) {
		++R->why[HOLLY_WHY_LONG];
		return false;
	}
	for (unsigned t = 0; t < tiles; ++t) {
		if (M->words[t] && !named[t]) {
			++R->why[HOLLY_WHY_UNNAMED];
			return false;
		}
	}
	uint32_t start = S->count;
	S->first[list] = start;
	if (coreSceneMade(H, C, S, M, list)) {
		++R->made;
	} else {
		coreSceneRun(H, C, S, M, list, HOLLY_TPVR(H, PVR_PARAM_BASE) & 0xF00000, 0, M->count);
		coreSceneOrder(S, start);
	}
	return true;
}

// Whether polygon P of scene S and Q of T are the same, their corners' vertices as well
static bool coreSceneSame(const struct HollyScene* S, const struct HollyScenePoly* P, const struct HollyScene* T, const struct HollyScenePoly* Q) {
	bool same = !memcmp(P, Q, offsetof(struct HollyScenePoly, at));
	for (unsigned c = 0; same && c < P->corners; ++c) {
		same = !memcmp(&S->vertices[P->at[c]], &T->vertices[Q->at[c]], sizeof(*S->vertices));
	}
	return same;
}

// A list into the scene: from its run if it can be, else walked. With the runs' check, one taken from
// its run is walked too, and the two compared.
static void coreSceneListOf(struct Holly* H, struct HollyCore* C, struct HollyScene* S, unsigned slot, unsigned list) {
	struct HollyTaRuns* R = HOLLY_TA_RUNS(H);
	if (!coreSceneTaken(H, C, S, slot, list)) {
		coreSceneList(H, C, S, slot, list);
		if (R) {
			++R->walked[slot];
		}
		return;
	}
	++R->taken[slot];
	if (!R->check) {
		return;
	}
	static struct HollyScene walked;
	walked.count = walked.vertexCount = 0;
	coreSceneList(H, C, &walked, slot, list);
	uint32_t start = S->first[list], n = S->count - start, i = 0;
	while (i < n && i < walked.count && coreSceneSame(S, &S->polys[start + i], &walked, &walked.polys[i])) {
		++i;
	}
	++R->checked;
	if (i < n || i < walked.count) {
		if (!R->differed++) {
			R->diff[0] = list;
			R->diff[1] = walked.count;
			R->diff[2] = n;
			R->diff[3] = i;
		}
	}
}

// The render's scene, from its region array and lists. Its extent is the tiles the region array names;
// the background is there if a tile clears its depth; the translucent list is pre-sorted if a tile with
// one says so (type 2 entries) or ISP_FEED_CFG does.
static void hollyScene(struct Holly* H, struct HollyCore* C, struct HollyScene* S) {
	uint32_t region = HOLLY_TPVR(H, PVR_REGION_BASE) & 0xFFFFFC;
	bool type2 = HOLLY_TPVR(H, PVR_FPU_PARAM_CFG) & (1u << 21), clear = false, preSort = false;
	unsigned most[2] = { 0, 0 };
	S->count = S->vertexCount = 0;
	hollyRegions(H, C);
	for (unsigned budget = (H->vramMask + 1) / 4; budget >= CORE_PIXELS; budget -= CORE_PIXELS) {
		uint32_t control = taRegion(H, region), translucent = taRegion(H, region + 12);
		if (taRegionOthers(C, region, control)) {
			region += type2 ? 24 : 20;
			if ((control & 0x80000000) && !taRegionMore(H, C, &region)) {
				break;
			}
			continue;
		}
		region += type2 ? 24 : 20;
		unsigned tx = (control >> 2) & 63, ty = (control >> 8) & 63;
		most[0] = tx > most[0] ? tx : most[0];
		most[1] = ty > most[1] ? ty : most[1];
		clear |= !(control & 0x40000000);
		preSort |= type2 && (control & 0x20000000) && !(translucent & 0x80000000);
		if ((control & 0x80000000) && !taRegionMore(H, C, &region)) {
			break;
		}
	}
	S->width = (most[0] + 1) * CORE_TILE;
	S->height = (most[1] + 1) * CORE_TILE;
	S->preSort = type2 ? preSort : HOLLY_TPVR(H, PVR_ISP_FEED_CFG) & 1;
	S->backgroundDepth = taFloat(HOLLY_TPVR(H, PVR_ISP_BACKGND_D) & ~15u);
	S->first[HOLLY_SCENE_BACKGROUND] = 0;
	C->count = 0;
	if (clear && coreBackground(H, C) == 0) {
		// the background's planes over the whole render, as a quad
		double x[4] = { 0, S->width, S->width, 0 }, y[4] = { 0, 0, S->height, S->height };
		if (coreSceneAdd(S, &C->polys[0], x, y, 4, 0, HOLLY_SCENE_BACKGROUND)) {
			struct HollyScenePoly* Q = &S->polys[S->count - 1];
			Q->tiles[2] = (uint8_t) most[0];
			Q->tiles[3] = (uint8_t) most[1];
			coreSceneOut(S, Q);
		}
	}
	coreSceneListOf(H, C, S, 0, HOLLY_SCENE_OPAQUE);
	coreSceneListOf(H, C, S, 4, HOLLY_SCENE_PUNCH_THROUGH);
	coreSceneListOf(H, C, S, 1, HOLLY_SCENE_OPAQUE_MODIFIER);
	coreSceneListOf(H, C, S, 2, HOLLY_SCENE_TRANSLUCENT);
	coreSceneListOf(H, C, S, 3, HOLLY_SCENE_TRANSLUCENT_MODIFIER);
	S->first[HOLLY_SCENE_LISTS] = S->count;
}

// Where in video RAM (64-bit path offsets, first and last plus 1) a texture's texels are, all its levels
static void hollyTextureSpan(const struct Holly* H, uint32_t tcw, uint32_t tsp, uint32_t* first, uint32_t* end) {
	uint32_t base = (tcw & 0x1FFFFF) << 3, w = 8u << ((tsp >> 3) & 7), h = 8u << (tsp & 7);
	unsigned format = (tcw >> 27) & 7, size = 0;
	bool mip = (tcw & 0x80000000) && (format >= 5 || !(tcw & 0x04000000)), vq = tcw & 0x40000000;
	while ((1u << size) < w) {
		++size;
	}
	uint32_t bytes;
	if (vq) {
		bytes = 0x800 + (mip ? coreMipVq[size] : 0) + w * h / 4;
	} else if (format == 5 || format == 6) {
		uint32_t texels = (mip ? coreMipPalette[size] : 0) + w * h;
		bytes = format == 5 ? (texels + 1) / 2 : texels;
	} else if (!(tcw & 0x04000000) || mip) {
		bytes = (mip ? coreMip16[size] : 0) + w * h * 2;
	} else {
		uint32_t stride = tcw & 0x02000000 ? (HOLLY_PVR(H, PVR_TEXT_CONTROL) & 31) * 32 : w;
		bytes = h * stride * 2;
	}
	*first = base;
	*end = base + bytes;
}

// A texture's level (0 the largest) as it is stored (coreTexelStored()), for a renderer on the GPU:
// (w >> level) by (h >> level) texels, a row after another, pitch texels apart
// coreTwiddle() a column and a row at a time: its address is the two's bits put together, so each
// across the level is worked out once, into cu[] and cv[] (w and h up to 1024).
static void coreTwiddleAxes(unsigned w, unsigned h, uint32_t* cu, uint32_t* cv) {
	unsigned small = w < h ? w : h, bits = 0;
	while ((1u << bits) < small) {
		++bits;
	}
	for (unsigned u = 0; u < w; ++u) {
		uint32_t at = 0;
		for (unsigned b = 0; b < bits; ++b) {
			at |= ((u >> b) & 1) << (2 * b + 1);
		}
		cu[u] = at | (w > h ? (u >> bits) << (2 * bits) : 0);
	}
	for (unsigned v = 0; v < h; ++v) {
		uint32_t at = 0;
		for (unsigned b = 0; b < bits; ++b) {
			at |= ((v >> b) & 1) << (2 * b);
		}
		cv[v] = at | (w > h ? 0 : (v >> bits) << (2 * bits));
	}
}

static void hollyTextureLevel(const struct Holly* H, uint32_t tcw, uint32_t tsp, unsigned level, uint32_t* out, unsigned pitch) {
	struct CoreTexture T = { tcw, tsp, 8u << ((tsp >> 3) & 7), 8u << (tsp & 7), level, 0 };
	unsigned w = T.w >> level, h = T.h >> level;
	// (coreTexelStored()'s size: the power of two of the level's width, 0 for none)
	unsigned size = 0;
	while ((1u << size) < w) {
		++size;
	}
	w = w ? w : 1;
	h = h ? h : 1;
	// The twiddled textures but YUV's, and the scanned ones but YUV's and the strided, worked as
	// coreTexelStored() works them, without its sums for each texel; the rest by it.
	unsigned format = (tcw >> 27) & 7;
	bool mip = (tcw & 0x80000000) && (format >= 5 || !(tcw & 0x04000000));
	bool vq = tcw & 0x40000000, twiddled = !(tcw & 0x04000000) || vq;
	uint32_t base = (tcw & 0x1FFFFF) << 3, mask = H->vramMask;
	uint32_t cu[1024], cv[1024];
	if ((format == 5 || format == 6) && !vq) {
		coreTwiddleAxes(w, h, cu, cv);
		uint32_t at0 = mip ? coreMipPalette[size] : 0;
		for (unsigned v = 0; v < h; ++v) {
			for (unsigned u = 0; u < w; ++u) {
				uint32_t at = at0 + (cu[u] | cv[v]);
				if (format == 5) {
					uint8_t pair = H->vram[(base + at / 2) & mask];
					out[v * pitch + u] = (at & 1 ? pair >> 4 : pair & 15) | ((tcw >> 21) & 63) << 4;
				} else {
					out[v * pitch + u] = H->vram[(base + at) & mask] | ((tcw >> 25) & 3) << 8;
				}
			}
		}
		return;
	}
	if (format != 3 && format != 5 && format != 6 && vq && w > 1) {
		coreTwiddleAxes(w / 2, h / 2, cu, cv);
		uint32_t at0 = base + 0x800 + (mip ? coreMipVq[size] : 0);
		for (unsigned v = 0; v < h; ++v) {
			for (unsigned u = 0; u < w; ++u) {
				uint32_t index = H->vram[(at0 + (cu[u / 2] | cv[v / 2])) & mask], sub = (v & 1) | (u & 1) << 1;
				out[v * pitch + u] = coreColour16(coreVram16(H, base + index * 8 + sub * 2), format, true);
			}
		}
		return;
	}
	if (format != 3 && format != 5 && format != 6 && !vq && twiddled) {
		coreTwiddleAxes(w, h, cu, cv);
		uint32_t at0 = base + (mip ? coreMip16[size] : 0);
		for (unsigned v = 0; v < h; ++v) {
			for (unsigned u = 0; u < w; ++u) {
				out[v * pitch + u] = coreColour16(coreVram16(H, at0 + (cu[u] | cv[v]) * 2), format, true);
			}
		}
		return;
	}
	uint32_t stride = tcw & 0x02000000 ? (HOLLY_PVR(H, PVR_TEXT_CONTROL) & 31) * 32 : w;
	if (format != 5 && format != 6 && !twiddled && (format != 3 || !(w & 1))) {
		for (unsigned v = 0; v < h; ++v) {
			uint32_t row = base + v * stride * 2;
			if (format == 3) {
				// YUV422: two texels in a word, Y0 and U, then Y1 and V
				uint16_t words[1024];
				for (unsigned u = 0; u < w; ++u) {
					words[u] = (uint16_t) coreVram16(H, row + u * 2);
				}
				coreYuvRow(words, w, out + v * pitch);
				continue;
			}
			for (unsigned u = 0; u < w; ++u) {
				out[v * pitch + u] = coreColour16(coreVram16(H, row + u * 2), format, false);
			}
		}
		return;
	}
	if (format == 3 && !vq && twiddled && !(w & 1)) {
		coreTwiddleAxes(w, h, cu, cv);
		uint32_t at0 = base + (mip ? coreMip16[size] : 0);
		for (unsigned v = 0; v < h; ++v) {
			uint16_t words[1024];
			for (unsigned u = 0; u < w; ++u) {
				words[u] = (uint16_t) coreVram16(H, at0 + (cu[u] | cv[v]) * 2);
			}
			coreYuvRow(words, w, out + v * pitch);
		}
		return;
	}
	for (unsigned v = 0; v < h; ++v) {
		for (unsigned u = 0; u < w; ++u) {
			out[v * pitch + u] = coreTexelStored(H, &T, u, v);
		}
	}
}

// A render drawn elsewhere (on the GPU) out to the frame buffer, as the CPU's renderer writes its tiles:
// its pixels (ARGB), width by height from the top left, through the scaler
static void hollyWriteRender(struct Holly* H, struct HollyCore* C, const uint32_t* pixels, unsigned width, unsigned height) {
	uint32_t scaler = HOLLY_PVR(H, PVR_SCALER_CTL);
	bool scaled = (scaler & 0xFFFF) != 0x400 || (scaler & 0x20000);
	if (!scaled) {
		for (unsigned y = 0; y < height; ++y) {
			coreWriteLine(H, y, 0, pixels + (size_t) y * width, width);
		}
		return;
	}
	if (!C->screen) {
		C->screen = calloc(CORE_SCREEN_WIDTH * CORE_SCREEN_HEIGHT, 4);
		if (!C->screen) {
			return;
		}
	}
	unsigned pitch = width;
	width = width < CORE_SCREEN_WIDTH ? width : CORE_SCREEN_WIDTH;
	height = height < CORE_SCREEN_HEIGHT ? height : CORE_SCREEN_HEIGHT;
	for (unsigned y = 0; y < height; ++y) {
		memcpy(C->screen + (size_t) y * CORE_SCREEN_WIDTH, pixels + (size_t) y * pitch, 4 * (size_t) width);
	}
	C->screenWidth = width;
	C->screenHeight = height;
	coreScale(H, C);
}
