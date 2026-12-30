/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// gputest: the GPU renderer's textures as it keeps them between renders, without a GPU: what a render finds
// again, what is let go, and that a scene can't take memory without end, in textures or special programs. (It takes src/gpu/gpu.c whole.)

#include "gpu/gpu.c"

static int failures, checks;

#define CHECK(what, got, want) \
	do { \
		++checks; \
		unsigned long long g_ = (unsigned long long) (got), w_ = (unsigned long long) (want); \
		if (g_ != w_) { \
			printf("FAIL %s: got %llu, want %llu\n", what, g_, w_); \
			++failures; \
		} \
	} while (0)

// The next render, its job empty
static void next(struct Gpu* G) {
	++G->render;
	making(G)->opCount = 0;
	making(G)->dataCount = 0;
}

static uint32_t ops(struct Gpu* G, uint8_t kind) {
	uint32_t n = 0;
	for (uint32_t i = 0; i < making(G)->opCount; ++i) {
		n += making(G)->ops[i].kind == kind;
	}
	return n;
}

// n textures of 16 bits a texel, 8 << size a side, 128 bytes apart from the first: how many there are
static uint32_t use(struct Gpu* G, struct DC* dc, uint32_t first, uint32_t n, unsigned size) {
	uint32_t there = 0;
	for (uint32_t i = 0; i < n; ++i) {
		there += textureFor(G, dc, 0x0C000000 | (first + i) * 16, size << 3 | size) != NULL;
	}
	return there;
}

int main(void) {
	struct DC* dc = dcCreate();
	struct Gpu* G = calloc(1, sizeof(*G));
	if (!dc || !G) {
		printf("gputest: no memory\n");
		return 1;
	}
	// a scene of very many small ones: all there, each made once, and found by the next render
	next(G);
	CHECK("many small textures", use(G, dc, 0, 5000, 0), 5000);
	CHECK("each made", ops(G, OP_MAKE), 5000);
	CHECK("again in the render", use(G, dc, 0, 5000, 0), 5000);
	CHECK("made once", ops(G, OP_MAKE), 5000);
	next(G);
	CHECK("in the next render", use(G, dc, 0, 5000, 0), 5000);
	CHECK("none made", making(G)->opCount, 0);

	// others than fit beside them: the first let go, and no more of them
	next(G);
	CHECK("other textures", use(G, dc, 6000, 5000, 0), 5000);
	CHECK("made", ops(G, OP_MAKE), 5000);
	CHECK("the unused let go", ops(G, OP_DROP), 5000);
	next(G);
	CHECK("found after that", use(G, dc, 6000, 5000, 0), 5000);
	CHECK("none made again", making(G)->opCount, 0);

	// a broken scene of large ones: as many as the limit has room for, and the rest none
	uint32_t room = TEXELS_MOST >> 20;
	next(G);
	CHECK("large textures", use(G, dc, 0, 3 * room, 7), room);
	CHECK("made", ops(G, OP_MAKE), room);
	CHECK("within the limit", G->texels <= TEXELS_MOST, 1);
	next(G);
	CHECK("the scene after it", use(G, dc, 0, 100, 0), 100);

	// special programs: up to the limit, the same one once, and no more after it
	uint32_t may = 0;
	for (uint32_t i = 0; i < 2 * BUILDS; ++i) {
		may += built(G, false, 1, (const uint32_t[3]) { i, 0, 1 });
	}
	CHECK("special programs", may, BUILDS);
	CHECK("one of them again", built(G, false, 1, (const uint32_t[3]) { 5, 0, 1 }), 1);
	CHECK("a new one", built(G, true, 1, (const uint32_t[3]) { 5, 0, 1 }), 0);
	CHECK("asked for", G->builder.count, BUILDS);
	printf("gputest: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
