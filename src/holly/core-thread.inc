/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The CPU's renderer with its tiles on threads (dcSetRenderThreads()): the same pixels in the same video RAM as
// hollyRender(), which draws one tile after another. dc.c includes this after holly.inc.
//
// A tile starts from a cleared depth buffer and covers the accumulation buffer, so tiles can be drawn in any
// order: each thread takes the next one not taken and draws it with a struct HollyCore of its own. (Region
// array entries that go on with the tile before them, without the depth clear, are taken with it.) When all
// are drawn, the calling thread writes them out in their order. Nothing is written until then, so if a tile
// turned out to need another (it reads what the render writes, or shows what the tile before left: struct
// HollyCore's tied), or the render would have run out of what it may read, the render is done again by
// hollyRender(), and the next ones too for a while.

#if defined(__unix__) || defined(__APPLE__)

enum { DC_RENDER_THREADS = 8, DC_RENDER_ENTRIES = 1024, DC_RENDER_ALONE = 30 };

struct DcRenderThreads {
	struct DC* dc;
	unsigned count;  // the threads beside the calling one
	pthread_t thread[DC_RENDER_THREADS];
	struct HollyCore* core[DC_RENDER_THREADS + 1];  // (the last is the calling thread's)
	pthread_mutex_t lock;
	pthread_cond_t given, taken;
	uint32_t render, busy;  // (under lock: the renders given, the threads still at the last one)
	bool stop;
	// The render's entries, where each group (a tile, and what goes on with it) starts, the next group to
	// take, and the entries' pixels
	struct CoreEntry entries[DC_RENDER_ENTRIES];
	uint32_t groups[DC_RENDER_ENTRIES + 1];
	uint32_t entryCount, groupCount, next, budget;
	uint32_t used[DC_RENDER_THREADS + 1];
	unsigned lastBy;  // the one that drew the last group
	uint32_t (*pixels)[CORE_PIXELS];
	unsigned alone;  // renders left to do without threads
	uint64_t split, again;  // the renders done here, and those done again
};

static void renderTiles(struct DcRenderThreads* R, unsigned who) {
	struct Holly* H = &R->dc->holly;
	struct HollyCore* C = R->core[who];
	C->tied = false;
	R->used[who] = 0;
	for (;;) {
		uint32_t g = __atomic_fetch_add(&R->next, 1, __ATOMIC_RELAXED);
		if (g >= R->groupCount) {
			return;
		}
		for (uint32_t i = R->groups[g]; i < R->groups[g + 1]; ++i) {
			C->budget = R->budget;
			coreTileDraw(H, C, &R->entries[i]);
			R->used[who] += R->budget - C->budget;
			memcpy(R->pixels[i], C->colour[0], sizeof(R->pixels[i]));
			if (C->tied || R->used[who] > R->budget) {
				C->tied = true;
				__atomic_store_n(&R->next, R->groupCount, __ATOMIC_RELAXED);  // (the others stop too)
				return;
			}
		}
		if (g == R->groupCount - 1) {
			R->lastBy = who;
			return;
		}
	}
}

static void* renderWork(void* user) {
	struct { struct DcRenderThreads* R; unsigned who; } given;
	memcpy(&given, user, sizeof(given));
	free(user);
	struct DcRenderThreads* R = given.R;
	uint32_t seen = 0;
	pthread_mutex_lock(&R->lock);
	for (;;) {
		while (R->render == seen && !R->stop) {
			pthread_cond_wait(&R->given, &R->lock);
		}
		if (R->stop) {
			break;
		}
		seen = R->render;
		pthread_mutex_unlock(&R->lock);
		renderTiles(R, given.who);
		pthread_mutex_lock(&R->lock);
		if (!--R->busy) {
			pthread_cond_signal(&R->taken);
		}
	}
	pthread_mutex_unlock(&R->lock);
	return NULL;
}

// Where the render's tiles write as they are done, as struct HollyCore's watched has it; false when that isn't
// one stretch of a bank. With the scaler, nothing is written before the last tile.
static bool renderWatched(const struct Holly* H, bool scaled, unsigned down, uint32_t watched[2][2]) {
	memset(watched, 0, 2 * sizeof(watched[0]));
	if (scaled) {
		return true;
	}
	uint32_t start = HOLLY_PVR(H, (HOLLY_PVR(H, PVR_SCALER_CTL) & 0x60000) == 0x60000 ? PVR_FB_W_SOF2 : PVR_FB_W_SOF1);
	uint32_t from = start & 0xFFFFFC, stride = (HOLLY_PVR(H, PVR_FB_W_LINESTRIDE) & 0x1FF) * 8;
	uint32_t end = from + (down * CORE_TILE - 1) * stride + 64 * CORE_TILE * 4 + 4;
	uint32_t const bank = 0x400000;
	if ((start & 0x01000000) || (from & ~(bank - 1)) != ((end - 1) & ~(bank - 1)) || end - 1 > H->vramMask) {
		return false;
	}
	watched[0][0] = from;
	watched[0][1] = end;
	// (either bank's words, 8 bytes apart)
	uint32_t base = from & 0x800000;
	watched[1][0] = base + 2 * (from & (bank - 1));
	watched[1][1] = base + 2 * ((end - 1) & (bank - 1)) + 8;
	return true;
}

// The render, if it can be done here
static bool dcRenderTiles(struct DC* dc) {
	struct DcRenderThreads* R = dc->renderThreads;
	struct Holly* H = &dc->holly;
	struct HollyCore* C = &dc->core;
	if (!R || H->vramB || (R->alone && R->alone--)) {
		return false;
	}
	uint32_t region = coreBegin(H, C), first = region;
	bool scaled = coreScaled(H);
	unsigned down = 0;
	R->budget = C->budget;
	R->entryCount = R->groupCount = 0;
	for (;;) {
		if (R->entryCount == DC_RENDER_ENTRIES) {
			return false;
		}
		struct CoreEntry* E = &R->entries[R->entryCount];
		if (!coreEntryNext(H, C, &region, E)) {
			return false;
		}
		if (!(E->control & 0x40000000)) {
			R->groups[R->groupCount++] = R->entryCount;
		} else if (!R->groupCount) {
			return false;  // it goes on with the last render's
		}
		unsigned ty = (E->control >> 8) & 63;
		down = ty + 1 > down ? ty + 1 : down;
		++R->entryCount;
		if (E->control & 0x80000000) {
			break;
		}
	}
	R->groups[R->groupCount] = R->entryCount;
	uint32_t watched[2][2];
	if (R->groupCount < 2 || (scaled && !C->screen) || !renderWatched(H, scaled, down, watched)) {
		return false;
	}
	if (first < watched[0][1] && region > watched[0][0]) {
		return false;
	}
	R->budget = C->budget;  // (what is left for the object lists, all the tiles' together)
	for (unsigned i = 0; i <= R->count; ++i) {
		memcpy(R->core[i]->watched, watched, sizeof(watched));
	}
	R->next = 0;
	pthread_mutex_lock(&R->lock);
	++R->render;
	R->busy = R->count;
	pthread_cond_broadcast(&R->given);
	pthread_mutex_unlock(&R->lock);
	renderTiles(R, R->count);
	pthread_mutex_lock(&R->lock);
	while (R->busy) {
		pthread_cond_wait(&R->taken, &R->lock);
	}
	pthread_mutex_unlock(&R->lock);
	uint64_t used = 0;
	bool tied = false;
	for (unsigned i = 0; i <= R->count; ++i) {
		used += R->used[i];
		tied = tied || R->core[i]->tied;
	}
	if (tied || used >= R->budget) {
		++R->again;
		R->alone = DC_RENDER_ALONE;
		return false;
	}
	++R->split;
	for (uint32_t i = 0; i < R->entryCount; ++i) {
		if (!(R->entries[i].control & 0x10000000)) {
			const struct CoreTile T = coreTileOf(H, &R->entries[i]);
			memcpy(C->colour[0], R->pixels[i], sizeof(R->pixels[i]));
			coreFlush(H, C, &T, scaled);
		}
	}
	// what the last tile leaves, which the next render may go on with
	const struct HollyCore* last = R->core[R->lastBy];
	memcpy(C->colour[0], last->colour[0], sizeof(C->colour[0]));
	memcpy(C->depth, last->depth, sizeof(C->depth));
	if (scaled) {
		coreScale(H, C);
	}
	return true;
}

static void renderThreadsEnd(struct DC* dc) {
	struct DcRenderThreads* R = dc->renderThreads;
	if (!R) {
		return;
	}
	pthread_mutex_lock(&R->lock);
	R->stop = true;
	pthread_cond_broadcast(&R->given);
	pthread_mutex_unlock(&R->lock);
	for (unsigned i = 0; i < R->count; ++i) {
		pthread_join(R->thread[i], NULL);
	}
	for (unsigned i = 0; i <= DC_RENDER_THREADS; ++i) {
		if (R->core[i]) {
			free(R->core[i]->polys);
			free(R->core[i]->found);
			free(R->core[i]);
		}
	}
	pthread_mutex_destroy(&R->lock);
	pthread_cond_destroy(&R->given);
	pthread_cond_destroy(&R->taken);
	free(R->pixels);
	free(R);
	dc->renderThreads = NULL;
}

bool dcSetRenderThreads(struct DC* dc, unsigned threads) {
	renderThreadsEnd(dc);
	if (threads < 2) {
		return true;
	}
	unsigned wanted = threads - 1 < DC_RENDER_THREADS ? threads - 1 : DC_RENDER_THREADS;
	struct DcRenderThreads* R = calloc(1, sizeof(*R));
	if (!R) {
		return false;
	}
	dc->renderThreads = R;
	R->dc = dc;
	pthread_mutex_init(&R->lock, NULL);
	pthread_cond_init(&R->given, NULL);
	pthread_cond_init(&R->taken, NULL);
	R->pixels = malloc(DC_RENDER_ENTRIES * sizeof(*R->pixels));
	bool good = R->pixels;
	for (unsigned i = 0; i <= wanted && good; ++i) {
		R->core[i] = calloc(1, sizeof(*R->core[i]));
		good = R->core[i];
		if (good) {
			R->core[i]->watch = true;
		}
	}
	for (; good && R->count < wanted; ++R->count) {
		struct { struct DcRenderThreads* R; unsigned who; }* given = malloc(sizeof(*given));
		good = given;
		if (good) {
			given->R = R;
			given->who = R->count;
			good = !pthread_create(&R->thread[R->count], NULL, renderWork, given);
			if (!good) {
				free(given);
				break;
			}
		}
	}
	if (!good) {
		renderThreadsEnd(dc);
	}
	return good;
}

#else

static bool dcRenderTiles(struct DC* dc) {
	(void) dc;
	return false;
}
static void renderThreadsEnd(struct DC* dc) {
	(void) dc;
}
bool dcSetRenderThreads(struct DC* dc, unsigned threads) {
	(void) dc;
	return threads < 2;
}

#endif
