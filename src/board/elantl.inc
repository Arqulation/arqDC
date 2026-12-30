/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The Elan's transform and lighting: what its commands set, and its polygons (ICH lists) made into the
// tile accelerator's. Each list's vertices are taken through the model's matrix into the view (X and Y
// as the projection takes them, Z the depth ahead), lit, cut at the near plane and projected: the tile
// accelerator then has polygons with packed colours (vertex types 0, 3, 9 and 11) or a modifier volume's
// triangles, as a game on a Dreamcast would give it.
//
// The lighting works in the view with X and Z turned round (the space the lights' directions and
// positions are given in). A light is parallel (a direction) or a point (a position, attenuated by
// distance and by the angle from its direction), each with its colour; the light model says which of the
// two volumes' diffuse and specular each lights, the light where they go (the base or the offset colour,
// or the alpha; added or taken away) and how it faces (one side, both, either). The light model's ambient
// colours are added, or multiplied by the material's. The global model parameters give the volumes'
// colours, constant colours (not lit), the specular's gloss, and environment mapping (UVs from the
// normal). Bump mapping isn't done: such a polygon is drawn as a textured one, not lit.

#include <math.h>

// The vertex kinds (the ICH list's word 6)
enum {
	ELAN_VTX_V = 0x002,     // the position
	ELAN_VTX_VU = 0x00A,    // and U, V
	ELAN_VTX_VNU = 0x00E,   // a normal (3 floats) and U, V
	ELAN_VTX_VR = 0x042,    // two packed colours
	ELAN_VTX_VUR = 0x04A,   // U, V and two packed colours
	ELAN_VTX_VUB = 0x10A,   // U, V and a bump map's vectors
};

// A light's routing: the specular into the offset colour, the diffuse into it, into the alpha, taken away
enum {
	ELAN_ROUTE_SPECULAR_OFFSET = 1,
	ELAN_ROUTE_DIFFUSE_OFFSET = 2,
	ELAN_ROUTE_ALPHA = 4,
	ELAN_ROUTE_SUB = 8,
};

// How a light faces a surface (its diffuse and specular modes; the others light it whichever way it faces)
enum {
	ELAN_FACE_SINGLE = 0,
	ELAN_FACE_DOUBLE = 1,
};

struct ElanLight {
	float colour[3], direction[3], position[3];
	float distA, distB, angleA, angleB;
	uint8_t parallel, diffuse[2], specular[2], routing, diffuseMode, specularMode, distInverse, distOn, angleOn;
};

// What a list is drawn with: the matrices (the model's: X, Y and Z each from x, y, z and the
// translation; its normals': X, Y and Z each from x, y, z), the planes, the projection, the lights and
// the global model parameters
struct ElanSetup {
	float m[12], n[9];
	float nearZ, farZ;
	float fx, tx, fy, ty;
	float envU, envV;
	bool lit;
	unsigned lights;
	struct ElanLight light[16];
	float ambientBase[2][3], ambientOffset[2][3];
	bool materialBase[2], materialOffset[2], baseOver;
	bool gmp, constant[2], env[2];
	uint32_t select;
	float gloss[2];
	float diffuse[2][4], specular[2][4];
};

// A vertex in the view: its position, UVs and each volume's base and offset colours (A R G B, 0-1)
struct ElanVertex {
	float x, y, z;
	float u[2], v[2];
	float base[2][4], offset[2][4];
};

// What a list is drawn as
struct ElanList {
	struct ElanSetup setup;
	uint32_t flags;
	bool textured, offset, volumes, env[2], modifier;
	uint32_t pcw, tsp[2], tcw[2];
};

static inline float elanFloat(const struct DC* dc, uint32_t at) {
	uint32_t w = elanWord(dc, at);
	float f;
	memcpy(&f, &w, 4);
	return f;
}

static inline uint32_t elanBits(float f) {
	uint32_t w;
	memcpy(&w, &f, 4);
	return w;
}

static void elanTlReset(struct DC* dc) {
	struct Elan* E = &dc->board.elan;
	E->instance = E->gmp = E->lightModel = ELAN_NONE;
	for (unsigned i = 0; i < 16; ++i) {
		E->lights[i] = ELAN_NONE;
	}
}

static void elanTlProjection(struct DC* dc, uint32_t at, const uint32_t* w) {
	struct Elan* E = &dc->board.elan;
	memcpy(E->projection, &w[2], sizeof(E->projection));
	(void) at;
}

static void elanTlInstance(struct DC* dc, uint32_t at) {
	dc->board.elan.instance = at;
}

static void elanTlLight(struct DC* dc, uint32_t at, const uint32_t* w) {
	struct Elan* E = &dc->board.elan;
	if (w[1] & 0x10) {
		E->lightModel = at;
	} else {
		E->lights[w[1] & 15] = at;
	}
}

static void elanTlGmp(struct DC* dc, uint32_t at) {
	dc->board.elan.gmp = at;
}

static void elanTlModel(struct DC* dc, const uint32_t* w, bool begin) {
	struct Elan* E = &dc->board.elan;
	E->inModel = begin;
	E->modelPcw = begin ? w[0] : 0;
	E->modelParam = begin ? w[1] : 0;
	E->modelTsp = begin ? w[2] : 0;
	if (begin) {
		E->userClip = (uint8_t) ((w[0] >> 16) & 3);  // (it stays after the model)
	}
}

// A packed colour (A R G B) as 0-1, and back
static void elanUnpack(uint32_t c, float out[4]) {
	out[0] = (float) (c >> 24) / 255.f;
	out[1] = (float) ((c >> 16) & 0xFF) / 255.f;
	out[2] = (float) ((c >> 8) & 0xFF) / 255.f;
	out[3] = (float) (c & 0xFF) / 255.f;
}

static inline float elanClamp(float v) {
	return v > 0 ? (v < 1 ? v : 1) : 0;
}

static uint32_t elanPack(const float c[4]) {
	uint32_t out = 0;
	for (unsigned i = 0; i < 4; ++i) {
		out = out << 8 | (uint32_t) (elanClamp(c[i]) * 255.f);
	}
	return out;
}

static inline float elanDot(const float a[3], const float b[3]) {
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static inline void elanNormalize(float v[3]) {
	float l = sqrtf(elanDot(v, v));
	if (l > 0) {
		v[0] /= l;
		v[1] /= l;
		v[2] /= l;
	}
}

// A light's direction: 12 bits each, the top 8 in the light's word 2, the rest in its PCW; made to point
// the other way (towards the light)
static void elanLightDirection(uint32_t pcw, uint32_t w2, float out[3]) {
	int x = (int8_t) (w2 >> 16) * 16 | (int) ((pcw >> 16) & 15);
	int y = (int8_t) (w2 >> 8) * 16 | (int) ((pcw >> 4) & 15);
	int z = (int8_t) w2 * 16 | (int) (pcw & 15);
	out[0] = -(float) x / 2047.f;
	out[1] = -(float) y / 2047.f;
	out[2] = -(float) z / 2047.f;
}

// A 16-bit float (a 32-bit one's top half)
static float elanHalf(uint32_t h) {
	uint32_t w = (h & 0xFFFF) << 16;
	float f;
	memcpy(&f, &w, 4);
	return f;
}

// One light (the light model's masks say what it lights): false if it lights nothing
static bool elanLightSetup(struct DC* dc, uint32_t la, const uint32_t masks[2], unsigned i, struct ElanLight* L) {
	memset(L, 0, sizeof(*L));
	for (unsigned v = 0; v < 2; ++v) {
		L->diffuse[v] = (masks[v] >> i) & 1;
		L->specular[v] = (masks[v] >> (16 + i)) & 1;
	}
	if (!(L->diffuse[0] | L->diffuse[1] | L->specular[0] | L->specular[1]) || la == ELAN_NONE) {
		return false;
	}
	uint32_t pcw = elanWord(dc, la), w1 = elanWord(dc, la + 4), w2 = elanWord(dc, la + 8);
	L->colour[0] = (float) (w1 >> 24) / 255.f;
	L->colour[1] = (float) ((w1 >> 16) & 0xFF) / 255.f;
	L->colour[2] = (float) ((w1 >> 8) & 0xFF) / 255.f;
	L->routing = (uint8_t) ((w2 >> 24) & 15);
	elanLightDirection(pcw, w2, L->direction);
	if (pcw & 0x00100000) {
		L->parallel = 1;
		L->diffuseMode = (uint8_t) ((w2 >> 28) & 3);
		L->specularMode = ELAN_FACE_SINGLE;
	} else {
		uint32_t w6 = elanWord(dc, la + 24), w7 = elanWord(dc, la + 28);
		L->diffuseMode = (uint8_t) ((w1 >> 5) & 7);
		L->specularMode = (uint8_t) ((w2 >> 28) & 3);
		for (unsigned k = 0; k < 3; ++k) {
			L->position[k] = elanFloat(dc, la + 12 + 4 * k);
		}
		if (!L->position[0] && !L->position[1] && !L->position[2] && !w6 && !w7) {
			L->parallel = 1;  // nowhere and not attenuated: a direction
		} else {
			L->distInverse = !(w2 >> 31);
			L->distA = elanHalf(w6);
			L->distB = elanHalf(w6 >> 16);
			L->angleA = elanHalf(w7);
			L->angleB = elanHalf(w7 >> 16);
			L->distOn = L->distA != 1 || L->distB != 0;
			L->angleOn = L->angleA != 1 || L->angleB != 0;
		}
	}
	if (L->parallel) {
		elanNormalize(L->direction);
	}
	return true;
}

// What the state the commands have set gives a list
static void elanSetup(struct DC* dc, struct ElanSetup* S) {
	const struct Elan* E = &dc->board.elan;
	memset(S, 0, sizeof(*S));
	if (E->instance != ELAN_NONE) {
		// the instance: the environment map's offsets (words 9 and 19), the normals' matrix (10-18: X's
		// from x, y and z, then Y's, Z's), the near plane (25), the model's matrix (26-37: from x its X,
		// Y and Z, then from y, from z, the translation), the far plane (38)
		uint32_t at = E->instance;
		for (unsigned i = 0; i < 9; ++i) {
			S->n[i] = elanFloat(dc, at + 40 + 4 * i);
		}
		for (unsigned r = 0; r < 3; ++r) {
			for (unsigned c = 0; c < 4; ++c) {
				S->m[4 * r + c] = elanFloat(dc, at + 104 + 4 * (3 * c + r));
			}
		}
		S->nearZ = elanFloat(dc, at + 100);
		S->farZ = elanFloat(dc, at + 152);
		S->envU = elanFloat(dc, at + 36);
		S->envV = elanFloat(dc, at + 76);
	} else {
		// none: the model's space is the lighting's
		S->m[0] = -1;
		S->m[5] = 1;
		S->m[10] = -1;
		S->n[0] = S->n[4] = S->n[8] = 1;
	}
	if (!(S->nearZ > 0)) {
		S->nearZ = 0.001f;
	}
	if (!(S->farZ > S->nearZ)) {
		S->farZ = 1e30f;
	}
	if (E->projection[0] == 0 && E->projection[2] == 0) {
		S->fx = 579.411194f;
		S->tx = -320.f;
		S->fy = -579.411194f;
		S->ty = -240.f;
	} else {
		S->fx = E->projection[0];
		S->tx = E->projection[1];
		S->fy = E->projection[2];
		S->ty = E->projection[3];
	}
	if (E->gmp != ELAN_NONE) {
		// the global model parameters: the gloss (word 1: a byte a volume, 5 bits of fraction and 3 of
		// exponent), what's given (2), the volumes' diffuse and specular colours (3-6)
		uint32_t at = E->gmp, gloss = elanWord(dc, at + 4);
		S->gmp = true;
		S->select = elanWord(dc, at + 8);
		for (unsigned v = 0; v < 2; ++v) {
			unsigned g = (gloss >> (8 * v)) & 0xFF;
			S->gloss[v] = ldexpf(1.f + (float) (g & 31) / 32.f, (int) (g >> 5) - 1);
			S->constant[v] = (S->select >> (9 + v)) & 1;
			S->env[v] = (S->select >> (11 + v)) & 1;
			elanUnpack(elanWord(dc, at + 12 + 8 * v), S->diffuse[v]);
			elanUnpack(elanWord(dc, at + 16 + 8 * v), S->specular[v]);
		}
	}
	if (E->lightModel == ELAN_NONE) {
		return;
	}
	// the light model: its flags (word 1), the volumes' masks (2 and 5: which lights light the diffuse,
	// the specular), ambient base and offset colours (3-4, 6-7)
	uint32_t at = E->lightModel, flags = elanWord(dc, at + 4);
	uint32_t masks[2] = { elanWord(dc, at + 8), elanWord(dc, at + 20) };
	S->lit = true;
	S->materialBase[0] = (flags >> 5) & 1;
	S->materialOffset[0] = (flags >> 6) & 1;
	S->materialBase[1] = (flags >> 7) & 1;
	S->materialOffset[1] = (flags >> 8) & 1;
	S->baseOver = (flags >> 9) & 1;
	for (unsigned v = 0; v < 2; ++v) {
		float c[4];
		elanUnpack(elanWord(dc, at + 12 + 12 * v), c);
		memcpy(S->ambientBase[v], c + 1, 12);
		elanUnpack(elanWord(dc, at + 16 + 12 * v), c);
		memcpy(S->ambientOffset[v], c + 1, 12);
	}
	for (unsigned i = 0; i < 16; ++i) {
		if (elanLightSetup(dc, E->lights[i], masks, i, &S->light[S->lights])) {
			++S->lights;
		}
	}
}

// One volume's colours lit: at p, its normal n (unit length)
static void elanLightVolume(const struct ElanSetup* S, unsigned vol, const float p[3], const float n[3], float base[4], float offset[4]) {
	float diffuse[3] = { 0, 0, 0 }, specular[3] = { 0, 0, 0 }, diffuseAlpha = 0, specularAlpha = 0;
	float eye[3] = { p[0], p[1], p[2] };
	elanNormalize(eye);
	float k = 2 * elanDot(n, eye), reflected[3] = { eye[0] - k * n[0], eye[1] - k * n[1], eye[2] - k * n[2] };
	for (unsigned i = 0; i < S->lights; ++i) {
		const struct ElanLight* L = &S->light[i];
		if (!L->diffuse[vol] && !L->specular[vol]) {
			continue;
		}
		float to[3], colour[3] = { L->colour[0], L->colour[1], L->colour[2] };
		if (L->parallel) {
			memcpy(to, L->direction, sizeof(to));
		} else {
			float d[3] = { L->position[0] - p[0], L->position[1] - p[1], L->position[2] - p[2] };
			float distance = sqrtf(elanDot(d, d)), a = 1;
			memcpy(to, d, sizeof(to));
			elanNormalize(to);
			if (L->distOn) {
				a *= elanClamp(L->distB * (L->distInverse ? 1 / distance : distance) + L->distA);
			}
			if (L->angleOn) {
				float c = elanDot(to, L->direction);
				a *= elanClamp((1 - (c > 0 ? c : 0)) * L->angleB + L->angleA);
			}
			colour[0] *= a;
			colour[1] *= a;
			colour[2] *= a;
		}
		float sign = L->routing & ELAN_ROUTE_SUB ? -2.f : 2.f;
		if (L->diffuse[vol]) {
			float f = sign, d = elanDot(n, to);
			if (L->diffuseMode == ELAN_FACE_SINGLE) {
				f *= d > 0 ? d : 0;
			} else if (L->diffuseMode == ELAN_FACE_DOUBLE) {
				f *= fabsf(d);
			}
			if (L->routing & ELAN_ROUTE_ALPHA) {
				diffuseAlpha += colour[0] * f;
			} else {
				float* into = L->routing & ELAN_ROUTE_DIFFUSE_OFFSET ? specular : diffuse;
				for (unsigned c = 0; c < 3; ++c) {
					into[c] += colour[c] * f * base[1 + c];
				}
			}
		}
		if (L->specular[vol]) {
			float f = sign, d = elanDot(to, reflected);
			if (L->specularMode == ELAN_FACE_SINGLE) {
				f *= elanClamp(powf(d > 0 ? d : 0, S->gloss[vol]));
			} else if (L->specularMode == ELAN_FACE_DOUBLE) {
				f *= elanClamp(powf(fabsf(d), S->gloss[vol]));
			}
			if (L->routing & ELAN_ROUTE_ALPHA) {
				specularAlpha += colour[0] * f;
			} else {
				float* into = L->routing & ELAN_ROUTE_SPECULAR_OFFSET ? specular : diffuse;
				for (unsigned c = 0; c < 3; ++c) {
					into[c] += colour[c] * f * offset[1 + c];
				}
			}
		}
	}
	for (unsigned c = 0; c < 3; ++c) {
		diffuse[c] += S->ambientBase[vol][c] * (S->materialBase[vol] ? base[1 + c] : 1);
		specular[c] += S->ambientOffset[vol][c] * (S->materialOffset[vol] ? offset[1 + c] : 1);
	}
	memcpy(base + 1, diffuse, sizeof(diffuse));
	memcpy(offset + 1, specular, sizeof(specular));
	base[0] += diffuseAlpha;
	offset[0] += specularAlpha;
	if (S->baseOver) {
		// what's beyond full in the base goes into the offset
		for (unsigned c = 0; c < 4; ++c) {
			offset[c] += base[c] > 1 ? base[c] - 1 : 0;
		}
	}
	for (unsigned c = 0; c < 4; ++c) {
		base[c] = elanClamp(base[c]);
		offset[c] = elanClamp(offset[c]);
	}
}

// A vertex of the list (at at in the Elan's RAM): into the view, coloured and lit; its header word
static uint32_t elanVertex(struct DC* dc, const struct ElanList* T, uint32_t at, struct ElanVertex* out) {
	const struct ElanSetup* S = &T->setup;
	uint32_t h = elanWord(dc, at);
	float x = elanFloat(dc, at + 4), y = elanFloat(dc, at + 8), z = elanFloat(dc, at + 12);
	out->x = S->m[0] * x + S->m[1] * y + S->m[2] * z + S->m[3];
	out->y = S->m[4] * x + S->m[5] * y + S->m[6] * z + S->m[7];
	out->z = S->m[8] * x + S->m[9] * y + S->m[10] * z + S->m[11];
	if (T->modifier) {
		return h;
	}
	float u = 0, v = 0;
	uint32_t colours[2] = { 0, 0 };
	bool coloured = false;
	switch (T->flags) {
	case ELAN_VTX_VU:
	case ELAN_VTX_VUB:
		u = elanFloat(dc, at + 16);
		v = elanFloat(dc, at + 20);
		break;
	case ELAN_VTX_VR:
		colours[0] = elanWord(dc, at + 16);
		colours[1] = elanWord(dc, at + 20);
		coloured = true;
		break;
	case ELAN_VTX_VUR:
		u = elanFloat(dc, at + 16);
		v = elanFloat(dc, at + 20);
		colours[0] = elanWord(dc, at + 24);
		colours[1] = elanWord(dc, at + 28);
		coloured = true;
		break;
	}
	for (unsigned vol = 0; vol < 2; ++vol) {
		float* base = out->base[vol];
		float* offset = out->offset[vol];
		if (coloured) {
			elanUnpack(colours[vol], base);
		} else {
			base[0] = base[1] = base[2] = base[3] = 1;
		}
		offset[0] = offset[1] = offset[2] = offset[3] = 0;
		if (S->gmp && ((S->select >> (4 * vol)) & 1)) {
			memcpy(base, S->diffuse[vol], 16);
		}
		if (S->gmp && ((S->select >> (4 * vol + 1)) & 1)) {
			memcpy(offset, S->specular[vol], 16);
		}
		out->u[vol] = T->env[vol] ? S->envU : u;
		out->v[vol] = T->env[vol] ? S->envV : v;
	}
	if (!S->lit) {
		return h;
	}
	// the normal (8 bits each in the header), through the normals' matrix
	float n[3] = { (float) (int8_t) h / 127.f, (float) (int8_t) (h >> 8) / 127.f, (float) (int8_t) (h >> 16) / 127.f };
	float vn[3] = { S->n[0] * n[0] + S->n[1] * n[1] + S->n[2] * n[2], S->n[3] * n[0] + S->n[4] * n[1] + S->n[5] * n[2],
		S->n[6] * n[0] + S->n[7] * n[1] + S->n[8] * n[2] };
	elanNormalize(vn);
	float p[3] = { -out->x, out->y, -out->z };
	for (unsigned vol = 0; vol < 1u + T->volumes; ++vol) {
		if (T->flags != ELAN_VTX_VUB && !S->constant[vol]) {
			elanLightVolume(S, vol, p, vn, out->base[vol], out->offset[vol]);
			if (!T->textured) {
				for (unsigned c = 0; c < 4; ++c) {
					out->base[vol][c] += out->offset[vol][c];
				}
			}
		}
		if (T->env[vol]) {
			out->u[vol] = elanClamp(out->u[vol] + vn[0] / 2 + 0.5f);
			out->v[vol] = elanClamp(out->v[vol] + vn[1] / 2 + 0.5f);
		}
	}
	return h;
}

// A vertex projected, to the tile accelerator (end: the strip's last)
static void elanSendVertex(struct DC* dc, const struct ElanList* T, const struct ElanVertex* V, bool end) {
	const struct ElanSetup* S = &T->setup;
	float w = 1 / V->z;
	uint32_t p[16] = { 0xE0000000 | (end ? 0x10000000 : 0), elanBits(S->fx * V->x * w + S->tx), elanBits(S->fy * V->y * w + S->ty), elanBits(w) };
	if (!T->volumes) {
		if (T->textured) {
			p[4] = elanBits(V->u[0]);
			p[5] = elanBits(V->v[0]);
			p[7] = elanPack(V->offset[0]);
		}
		p[6] = elanPack(V->base[0]);
	} else if (!T->textured) {
		p[4] = elanPack(V->base[0]);
		p[5] = elanPack(V->base[1]);
	} else {
		for (unsigned vol = 0; vol < 2; ++vol) {
			p[4 + 4 * vol] = elanBits(V->u[vol]);
			p[5 + 4 * vol] = elanBits(V->v[vol]);
			p[6 + 4 * vol] = elanPack(V->base[vol]);
			p[7 + 4 * vol] = elanPack(V->offset[vol]);
		}
		hollyTaParameter(&dc->holly, p);
		hollyTaParameter(&dc->holly, p + 8);
		return;
	}
	hollyTaParameter(&dc->holly, p);
}

// Where between a and b the depth is the near plane's
static void elanBetween(const struct ElanVertex* a, float da, const struct ElanVertex* b, float db, struct ElanVertex* out) {
	float t = da / (da - db);
	const float* pa = &a->x;
	const float* pb = &b->x;
	float* po = &out->x;
	for (unsigned i = 0; i < sizeof(*a) / sizeof(float); ++i) {
		po[i] = pa[i] + (pb[i] - pa[i]) * t;
	}
}

// A triangle cut at the near plane: what's left of it (0, 3 or 4 corners, in its order)
static unsigned elanCut(const struct ElanVertex* const in[3], float nearZ, struct ElanVertex out[4]) {
	unsigned n = 0;
	for (unsigned i = 0; i < 3; ++i) {
		const struct ElanVertex* a = in[i];
		const struct ElanVertex* b = in[(i + 1) % 3];
		float da = a->z - nearZ, db = b->z - nearZ;
		if (da >= 0) {
			out[n++] = *a;
		}
		if ((da >= 0) != (db >= 0) && n < 4) {
			elanBetween(a, da, b, db, &out[n++]);
		}
	}
	return n;
}

// A strip of n vertices to the tile accelerator: as it is, or where it crosses the near plane a triangle
// at a time (each facing the way the strip has it)
static void elanSendStrip(struct DC* dc, const struct ElanList* T, const struct ElanVertex* s, unsigned n) {
	if (n < 3) {
		return;
	}
	float nearZ = T->setup.nearZ;
	bool cut = false;
	for (unsigned i = 0; i < n && !cut; ++i) {
		cut = !(s[i].z >= nearZ);
	}
	if (!cut) {
		for (unsigned i = 0; i < n; ++i) {
			elanSendVertex(dc, T, &s[i], i == n - 1);
		}
		return;
	}
	for (unsigned k = 0; k + 2 < n; ++k) {
		const struct ElanVertex* t[3] = { &s[k + (k & 1)], &s[k + 1 - (k & 1)], &s[k + 2] };
		struct ElanVertex out[4];
		unsigned m = elanCut(t, nearZ, out);
		if (m >= 3) {
			// a quad as a strip: its first two corners, its last, its third
			elanSendVertex(dc, T, &out[0], false);
			elanSendVertex(dc, T, &out[1], false);
			if (m == 4) {
				elanSendVertex(dc, T, &out[3], false);
			}
			elanSendVertex(dc, T, &out[2], true);
		}
	}
}

// The polygon's global parameter
static void elanSendHeader(struct DC* dc, const struct ElanList* T, uint32_t isp) {
	uint32_t p[8] = { T->pcw, isp, T->tsp[0], T->tcw[0], T->tsp[1], T->tcw[1], 0, 0 };
	hollyTaParameter(&dc->holly, p);
}

// A modifier volume's triangle (a corner behind the eye taken to just in front of it)
static void elanSendVolumeTriangle(struct DC* dc, const struct ElanList* T, const struct ElanVertex c[3]) {
	const struct ElanSetup* S = &T->setup;
	uint32_t p[16] = { 0xE0000000 };
	for (unsigned i = 0; i < 3; ++i) {
		float w = 1 / (c[i].z > 0.001f ? c[i].z : 0.001f);
		p[1 + 3 * i] = elanBits(S->fx * c[i].x * w + S->tx);
		p[2 + 3 * i] = elanBits(S->fy * c[i].y * w + S->ty);
		p[3 + 3 * i] = elanBits(w);
	}
	hollyTaParameter(&dc->holly, p);
	hollyTaParameter(&dc->holly, p + 8);
}

// A modifier volume: its strips' triangles, cut at the near plane where they cross it (one wholly
// behind it is kept: its corners go just in front of the eye); the volume's instruction on its last
static void elanVolume(struct DC* dc, struct ElanList* T, uint32_t at, uint32_t size, uint32_t count, uint32_t isp, uint32_t instruction) {
	float nearZ = T->setup.nearZ;
	struct ElanVertex v[3], held[3], out[4];
	bool pending = false;
	unsigned inStrip = 0;
	elanSendHeader(dc, T, isp);
	for (uint32_t i = 0; i < count; ++i) {
		v[0] = v[1];
		v[1] = v[2];
		uint32_t h = elanVertex(dc, T, at + 32 + i * size, &v[2]);
		if (inStrip >= 2) {
			unsigned k = inStrip - 2;
			const struct ElanVertex* t[3] = { &v[k & 1], &v[1 - (k & 1)], &v[2] };
			unsigned m = 3, behind = 0;
			for (unsigned j = 0; j < 3; ++j) {
				behind += !(t[j]->z >= nearZ);
			}
			if (behind == 0 || behind == 3) {
				for (unsigned j = 0; j < 3; ++j) {
					out[j] = *t[j];
				}
			} else {
				m = elanCut(t, nearZ, out);
			}
			for (unsigned j = 0; j + 2 < m; ++j) {
				// each waits for the next (the last has its own global parameter)
				if (pending) {
					elanSendVolumeTriangle(dc, T, held);
				}
				held[0] = out[0];
				held[1] = out[j + 1];
				held[2] = out[j + 2];
				pending = true;
			}
		}
		++inStrip;
		if (h & 0x80000000) {
			inStrip = 0;
		}
	}
	if (pending) {
		if (instruction) {
			elanSendHeader(dc, T, isp | instruction);
		}
		elanSendVolumeTriangle(dc, T, held);
	}
}

// An ICH list at at: count vertices of size bytes after its 32
static void elanTlPolygon(struct DC* dc, uint32_t at, const uint32_t* w, unsigned size, uint32_t count) {
	static struct ElanList T;  // (big for the stack)
	struct Elan* E = &dc->board.elan;
	struct Holly* H = &dc->holly;
	uint32_t pcw = w[0];
	T.flags = w[6];
	if (T.flags == ELAN_VTX_VNU || !count) {
		return;  // (a normal of three floats: not drawn)
	}
	unsigned list = H->taList != TA_LIST_NONE ? H->taList : (pcw >> 24) & 7;
	uint32_t clip = (uint32_t) E->userClip << 16 | 0x00800000 | 3u << 18;  // (strips of up to six)
	T.modifier = (list & 1) && (T.flags == ELAN_VTX_V || T.flags == ELAN_VTX_VU);
	elanSetup(dc, &T.setup);
	const struct ElanSetup* S = &T.setup;
	if (T.modifier) {
		// culled only if it's an open volume; the instruction (the last polygon's) if it closes one
		uint32_t isp = w[1] & ~0x80000000u;
		if (!(E->inModel && (E->modelParam & 0x10000000))) {
			isp &= ~0x18000000u;
		}
		T.pcw = 0x80000000 | list << 24 | clip;
		T.volumes = T.textured = false;
		elanVolume(dc, &T, at, size, count, isp & ~0x60000000u, pcw & 0x40 ? isp & 0x60000000 : 0);
		return;
	}
	// two volumes where it has them and is in a shadow (the model's bits for both turn them round); the
	// model's TSP bits turned round; the culling the other way round in a model drawn anticlockwise, and
	// with a projection that doesn't mirror
	bool shadow = ((pcw >> 7) & 1) ^ (E->inModel ? (E->modelPcw >> 7) & 1 : 0);
	T.volumes = shadow && ((pcw ^ (E->inModel ? E->modelPcw : 0)) & 0x40);
	T.textured = (pcw & 8) && T.flags != ELAN_VTX_V && T.flags != ELAN_VTX_VR;
	T.offset = pcw & 4;
	if (T.flags == ELAN_VTX_VUB) {
		T.textured = T.offset = true;
	}
	T.tsp[0] = w[2];
	T.tcw[0] = w[3];
	T.tsp[1] = w[4];
	T.tcw[1] = w[5];
	T.env[0] = T.env[1] = false;
	for (unsigned vol = 0; vol < 2; ++vol) {
		if (S->env[vol]) {
			// environment mapped: textured, without the offset colour, the texture's alpha and the
			// colour's used
			T.env[vol] = true;
			T.textured = true;
			T.offset = false;
			T.tsp[vol] = (T.tsp[vol] | 0x00100000) & ~0x00080000u;
		}
	}
	uint32_t modelTsp = E->inModel ? E->modelTsp : 0;
	T.tsp[0] ^= modelTsp;
	T.tsp[1] ^= modelTsp;
	bool anticlockwise = E->inModel && !(E->modelParam & 0x08000000);
	bool unmirrored = signbit(-S->fx) == signbit(S->fy);
	uint32_t isp = w[1] ^ ((uint32_t) (anticlockwise ^ unmirrored) << 27);
	T.pcw = 0x80000000 | list << 24 | clip | (shadow ? 0x80 : 0) | (T.volumes ? 0x40 : 0) | (T.textured ? 8 : 0)
		| (T.textured && T.offset ? 4 : 0) | (pcw & 2);
	// none of it beyond the near plane, or all beyond the far one: nothing
	float least = INFINITY, most = -INFINITY;
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t a = at + 32 + i * size;
		float d = S->m[8] * elanFloat(dc, a + 4) + S->m[9] * elanFloat(dc, a + 8) + S->m[10] * elanFloat(dc, a + 12) + S->m[11];
		least = d < least ? d : least;
		most = d > most ? d : most;
	}
	if (!(most >= S->nearZ) || !(least <= S->farZ)) {
		return;
	}
	elanSendHeader(dc, &T, isp);
	// the strips (a fan's triangle a strip of its own: the first vertex, the last, this), up to 64
	// vertices at a time (the next going on from its last two: an even number of triangles keeps the
	// way they face)
	enum { ELAN_STRIP = 64 };
	struct ElanVertex s[ELAN_STRIP], first, last;
	unsigned n = 0;
	bool start = true;
	for (uint32_t i = 0; i < count; ++i) {
		struct ElanVertex V;
		uint32_t h = elanVertex(dc, &T, at + 32 + i * size, &V);
		if (start) {
			first = V;
			n = 0;
			start = false;
		} else if ((h & 0x60000000) == 0x40000000) {
			elanSendStrip(dc, &T, s, n);
			s[0] = first;
			s[1] = last;
			n = 2;
		}
		if (n == ELAN_STRIP) {
			elanSendStrip(dc, &T, s, n);
			s[0] = s[n - 2];
			s[1] = s[n - 1];
			n = 2;
		}
		s[n++] = V;
		last = V;
		if (h & 0x80000000) {
			elanSendStrip(dc, &T, s, n);
			n = 0;
			start = true;
		}
	}
	elanSendStrip(dc, &T, s, n);
}
