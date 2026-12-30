/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The tile accelerator on a thread of its own (part of dc.c; dcSetTaThread()). The CPU's side queues the
// blocks of 32 bytes the FIFO is given and goes on; the thread takes them in their order, with ta.inc's
// code. While blocks wait, the accelerator's state (struct Holly's ta*, but taFill, taBlock and the YUV
// converter's), its registers (a copy, dc->taRegs: a write to one is queued too), its runs and the object
// lists are the thread's. The CPU's side waits for the thread (dcTaSync()) before anything else looks at
// or changes those: a state, a write to the video RAM the lists are in; a read of a register the
// accelerator changes waits only for the blocks (dcTaSettle()), and one of TA_ITP_CURRENT, which games
// read at each list's end, only for where the parameters go to have been worked out, which the thread
// does first for all the blocks it has been given (ta.inc's struct TaPlace). The vertices' words, which no
// register goes by, it makes and stores last (struct TaLater). With no blocks to take, it makes the
// polygons of the lists that have ended ahead of their render, some at a time (taAhead()).
//
// A render needn't wait either, when the renderer can take its scene later (dcSetRendererLate()): the
// scene is made on the thread in its turn, and the CPU's side gives the renderer at once what has to be
// looked at then: the textures. Those are the ones the polygons since TA_LIST_INIT named (a cycle), for
// the cycle whose lists the region array names; without one, the render waits and has its scene first.
//
// The interrupt a list's end raises comes when it would without the thread: the CPU's side follows the
// parameters' control words just enough to know where the lists end. The errors (the parameters or the
// lists out of room, a strip cut short) come at the next wait instead, or at the next render but one,
// always at the same one. The CPU reading the lists or the parameters from the video RAM while they are
// being made may find them unfinished; that and the errors' times are all that differs.

#ifndef DC_THREADS
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
#define DC_THREADS 0
#else
#define DC_THREADS 1
#endif
#endif

#if DC_THREADS
#include <pthread.h>
#include <sched.h>

// The queue's blocks, and how many are given together: each time may wake the thread, which costs the
// CPU's side a system call, but games read the registers at a list's end and then wait for what is left
enum { TA_QUEUE = DC_TA_QUEUE, TA_PUBLISH = DC_TA_PUBLISH };

enum { TA_ASKED = 4 };  // (the renderer lets fewer renders than that wait)
enum { TA_CYCLES = 4, TA_TEXTURES = 1024, TA_SEEN = 4096 };
enum { TA_BLOCK, TA_REG, TA_STROBE, TA_SCENE };  // what is queued: 32 bytes, a register, a strobe, a render

// The textures the polygons since a TA_LIST_INIT named (TSP and texture control words), each once (seen:
// a table of their places plus 1); where their tiles' first blocks are, and where their parameters may be,
// from the megabyte they count from. odd: there may be others.
struct TaCycle {
	uint32_t textures[TA_TEXTURES + 1][2];
	uint32_t count;
	uint16_t seen[TA_SEEN];
	uint32_t low, high, paramLow, paramHigh, paramBase;
	bool odd;
};

// Spans of 32-bit path offsets, least and most: those that meet are one
struct TaSpans {
	uint32_t at[8][2];
	unsigned count;
};

static void taSpanAdd(struct TaSpans* S, uint32_t low, uint32_t high) {
	if (low > high) {
		return;
	}
	for (unsigned i = 0; i < S->count;) {
		if (taMeet(low, high, S->at[i][0], S->at[i][1]) || S->count == 8) {
			low = low < S->at[i][0] ? low : S->at[i][0];
			high = high > S->at[i][1] ? high : S->at[i][1];
			--S->count;
			S->at[i][0] = S->at[S->count][0];
			S->at[i][1] = S->at[S->count][1];
			i = 0;
		} else {
			++i;
		}
	}
	S->at[S->count][0] = low;
	S->at[S->count++][1] = high;
}

static inline bool taSpansHold(const struct TaSpans* S, uint32_t a) {
	for (unsigned i = 0; i < S->count; ++i) {
		if (a >= S->at[i][0] && a <= S->at[i][1]) {
			return true;
		}
	}
	return false;
}

struct DcTaThread {
	struct DcTaQueue q;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t given, taken;
	uint8_t kinds[TA_QUEUE];
	uint32_t regs[0x400];
	// The CPU's side: whether the state is the thread's; the list open, the vertices' kind, the global
	// parameter and a 64-byte parameter's first half's (with q.half, whether it has come), as ta.inc keeps
	// them; the 32-bit path offsets the object lists may be at. spanDue:
	// a register they go by was written since, which matters once a list opens; nextLow and nextHigh:
	// what TA_NEXT_OPB may be between
	bool feeding, spanDue;
	uint8_t list, kind;
	uint32_t pcw, first;
	struct TaSpans lists;
	uint32_t nextLow, nextHigh;
	// Where the queued blocks' parameters may go
	struct TaSpans params;
	// a scene to be made: the blocks queued when it was; the 32-bit path offsets its parameters, its
	// background's and its region array are at
	uint64_t scene;
	struct TaSpans sceneAt;
	// Whether the thread works out ahead where the parameters go: not for a game that reads TA_NEXT_OPB as
	// well, which waits for all the work; until that many more reads of TA_ITP_CURRENT without
	bool placing;
	unsigned placingAfter;
	// Where the parameters of the runs made into polygons ahead may be, and the CPU's side's writes there:
	// so far, and at each of the last renders asked for
	uint32_t madeLow, madeHigh;
	struct HollyTaWrites written, asked[TA_ASKED];
	unsigned askedNext;
	struct TaCycle cycles[TA_CYCLES];
	unsigned cycle;
	uint8_t apart[64];
	// Shared: who sleeps
	bool sleeping, waiting, quit;
	// The thread is making polygons ahead (taAhead()), and the CPU's side wants it not to: it has the state
	bool making, hold;
	// The thread's: the errors raised since the last wait or scene (SB_ISTERR's bits), and those before the
	// last scenes asked for
	uint32_t errors, sceneErrors[TA_ASKED];
	uint8_t apart1[64];
	// Where the parameters go, worked out for the first placed of the blocks
	uint64_t placed;
	struct TaPlace place;
	uint8_t apart2[64];
	// The first of the blocks that are done but for their vertices' words, which are put off (ta.inc's struct
	// TaLater); q.done counts those done with them
	uint64_t listed;
	struct TaLater later;
};

static inline struct TaLater* dcTaLater(struct DC* dc) {
	return dc->taThread ? &dc->taThread->later : NULL;  // (with a thread, only it takes blocks)
}

static void dcTaRaise(struct DC* dc, unsigned source) {
	struct DcTaThread* T = dc->taThread;
	if (!T || !T->feeding) {
		hollyRaise(&dc->holly, source);
	} else if (source >> 8 == 2) {
		T->errors |= 1u << (source & 31);  // (the lists' ends are raised by dcTaFeed())
	}
}

static inline void taPause(void) {
#if defined(__aarch64__) || defined(__arm__)
	__asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
	__asm__ volatile("pause");
#endif
}

struct TaSceneInto {
	struct HollyScene* into;
	void (*ready)(void* user, struct HollyScene* into);
	void* user;
	unsigned asked;
};
_Static_assert(sizeof(struct TaSceneInto) <= 32, "a queued block");

static void taScene(struct DC* dc, const uint32_t* block) {
	struct TaSceneInto to;
	memcpy(&to, block, sizeof(to));
	struct HollyScene *S = &dc->scene, *I = to.into;
	dc->taRuns.written = dc->taThread->asked[to.asked];
	hollyScene(&dc->holly, &dc->core, S);
	hollySceneMove(I, S);
	dc->taThread->sceneErrors[to.asked] |= dc->taThread->errors;
	dc->taThread->errors = 0;
	to.ready(to.user, I);
}

// Some of the polygons of the lists that have ended (a bit each of runs) made ahead of their render, while
// no blocks wait: false when there are none to make, or the CPU's side has the state
static bool taAhead(struct DC* dc, struct DcTaThread* T, unsigned* runs) {
	enum { SOME = 128 };
	if (!*runs) {
		return false;
	}
	__atomic_store_n(&T->making, true, __ATOMIC_SEQ_CST);
	bool may = !__atomic_load_n(&T->hold, __ATOMIC_SEQ_CST);
	if (may) {
		unsigned r = (unsigned) __builtin_ctz(*runs);
		if (!hollyTaRunMake(&dc->holly, &dc->core, &dc->scene, &dc->taRuns.run[r], SOME)) {
			*runs &= ~(1u << r);
		}
	}
	__atomic_store_n(&T->making, false, __ATOMIC_SEQ_CST);
	return may;
}

static void taTold(struct DcTaThread* T) {
	if (__atomic_load_n(&T->waiting, __ATOMIC_SEQ_CST)) {
		pthread_mutex_lock(&T->lock);
		pthread_cond_signal(&T->taken);
		pthread_mutex_unlock(&T->lock);
	}
}

// Where the parameters go worked out for every block given so far
static inline void taPlaces(struct DcTaThread* T) {
	uint64_t given = __atomic_load_n(&T->q.published, __ATOMIC_ACQUIRE), placed = T->placed;
	if (placed == given) {
		return;
	}
	// (the blocks' place from the thread's own copy: the queue's line is the CPU's side's, which writes it
	// for every block)
	const uint32_t (*const blocks)[8] = T->later.blocks;
	for (; placed != given; ++placed) {
		const uint32_t* b = blocks[placed & (TA_QUEUE - 1)];
		switch (T->kinds[placed & (TA_QUEUE - 1)]) {
		case TA_BLOCK: taPlaceParameter(&T->place, b); break;
		case TA_REG: taPlaceRegister(&T->place, b[0], b[1]); break;
		case TA_STROBE: taPlaceStrobe(&T->place, b[0]); break;
		}
	}
	__atomic_store_n(&T->placed, placed, __ATOMIC_SEQ_CST);
	taTold(T);
}

// Strips put off stored, up to most of them; none left, the blocks are done with
static bool taLaterDone(struct DC* dc, struct DcTaThread* T, uint32_t most) {
	if (!taLaterStore(&dc->holly, &T->later, most)) {
		return false;
	}
	__atomic_store_n(&T->q.done, T->listed, __ATOMIC_SEQ_CST);
	taTold(T);
	return true;
}

static void* taWork(void* user) {
	struct DC* dc = user;
	struct DcTaThread* T = dc->taThread;
	uint64_t done = 0, since = 0;  // (since: a count of blocks no later than the run's being taken)
	unsigned ahead = 0;
	// (the queue's own line is the CPU's side's, which writes it for every block)
	uint32_t (*const blocks)[8] = T->q.blocks;
	const uint8_t* const kinds = T->q.kinds;
	for (;;) {
		uint64_t given = __atomic_load_n(&T->q.published, __ATOMIC_ACQUIRE);
		if (given == done && T->q.done != done) {
			taLaterDone(dc, T, 64);
			continue;
		}
		if (given == done && taAhead(dc, T, &ahead)) {
			continue;
		}
		for (unsigned spin = 0; given == done && spin < 256; ++spin) {
			taPause();
			given = __atomic_load_n(&T->q.published, __ATOMIC_ACQUIRE);
		}
		if (given == done) {
			pthread_mutex_lock(&T->lock);
			__atomic_store_n(&T->sleeping, true, __ATOMIC_SEQ_CST);
			while (__atomic_load_n(&T->q.published, __ATOMIC_SEQ_CST) == done && !T->quit) {
				pthread_cond_wait(&T->given, &T->lock);
			}
			__atomic_store_n(&T->sleeping, false, __ATOMIC_SEQ_CST);
			bool quit = T->quit;
			pthread_mutex_unlock(&T->lock);
			if (quit) {
				return NULL;
			}
			continue;
		}
		while (done != given) {
			if ((!(done & 63) || T->placed == done) && T->placing) {
				taPlaces(T);
			}
			const uint32_t* b = blocks[done & (TA_QUEUE - 1)];
			switch (kinds[done & (TA_QUEUE - 1)]) {
			case TA_BLOCK:
				hollyTaParameter(&dc->holly, b);
				if (dc->taRuns.ended) {
					// a list has ended: its polygons can be made ahead
					if (__atomic_load_n(&dc->rendererLate, __ATOMIC_RELAXED)) {
						hollyTaRunEnded(&dc->holly, &dc->taRuns.run[dc->taRuns.ended - 1], since);
						ahead |= 1u << (dc->taRuns.ended - 1);
					}
					dc->taRuns.ended = 0;
					since = done + 1;
				}
				break;
			case TA_REG:
				T->regs[b[0] >> 2] = b[1];
				T->later.due = true;
				break;
			case TA_STROBE:
				taLaterStore(&dc->holly, &T->later, ~0u);  // (the next parameters may go over these)
				hollyTaStrobe(&dc->holly, b[0]);
				T->later.due = true;
				break;
			case TA_SCENE:
				taLaterStore(&dc->holly, &T->later, ~0u);
				taScene(dc, b);
				break;
			}
			++done;
			if (!(done & 255) || done == given) {
				if (dc->taRuns.check && T->placing && done == T->placed) {
					++dc->taRuns.placed;
					dc->taRuns.misplaced += T->place.itp != T->regs[PVR_TA_ITP_CURRENT >> 2] || T->place.count != dc->holly.taCount;
				}
				__atomic_store_n(&T->listed, done, __ATOMIC_SEQ_CST);
				taTold(T);
				if (done - T->q.done >= TA_QUEUE / 4) {
					taLaterDone(dc, T, ~0u);
				}
			}
		}
	}
}

static void taStop(struct DcTaThread* T) {
	uint64_t give = T->q.published + TA_PUBLISH - 1, room = __atomic_load_n(&T->q.done, __ATOMIC_ACQUIRE) + TA_QUEUE;
	T->q.stop = give < room ? give : room;
}

static void taPublish(struct DcTaThread* T) {
	if (T->q.published == T->q.queued) {
		return;
	}
	__atomic_store_n(&T->q.published, T->q.queued, __ATOMIC_SEQ_CST);
	taStop(T);
	if (__atomic_load_n(&T->sleeping, __ATOMIC_SEQ_CST)) {
		pthread_mutex_lock(&T->lock);
		pthread_cond_signal(&T->given);
		pthread_mutex_unlock(&T->lock);
	}
}

// Until the thread's count (q.done or placed) of blocks is that many
static void taWaitFor(struct DcTaThread* T, const uint64_t* count, uint64_t blocks) {
	taPublish(T);
	for (unsigned spin = 0; spin < 512; ++spin) {
		if (__atomic_load_n(count, __ATOMIC_ACQUIRE) >= blocks) {
			return;
		}
		taPause();
	}
	pthread_mutex_lock(&T->lock);
	__atomic_store_n(&T->waiting, true, __ATOMIC_SEQ_CST);
	while (__atomic_load_n(count, __ATOMIC_SEQ_CST) < blocks) {
		pthread_cond_wait(&T->taken, &T->lock);
	}
	__atomic_store_n(&T->waiting, false, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&T->lock);
}

// Until the thread has taken that many blocks
static void taWait(struct DcTaThread* T, uint64_t blocks) {
	taWaitFor(T, &T->q.done, blocks);
}

static void taRaise(struct DC* dc, uint32_t errors) {
	for (unsigned i = 0; errors; ++i, errors >>= 1) {
		if (errors & 1) {
			hollyRaise(&dc->holly, 0x200 | i);
		}
	}
}

// The errors the thread has met, once it has taken every block
static void taErrors(struct DC* dc, struct DcTaThread* T) {
	uint32_t errors = T->errors;
	T->errors = 0;
	for (unsigned i = 0; i < TA_ASKED; ++i) {
		errors |= T->sceneErrors[i];
		T->sceneErrors[i] = 0;
	}
	taRaise(dc, errors);
}

static void dcTaSync(struct DC* dc) {
	struct DcTaThread* T = dc->taThread;
	if (!T || !T->feeding) {
		return;
	}
	__atomic_store_n(&T->hold, true, __ATOMIC_SEQ_CST);
	taWait(T, T->q.queued);
	for (unsigned spin = 0; __atomic_load_n(&T->making, __ATOMIC_SEQ_CST); ++spin) {
		if (spin < 4096) {
			taPause();
		} else {
			sched_yield();
		}
	}
	T->feeding = false;
	T->q.plain = 0;
	dc->taRuns.written = T->written;
	taErrors(dc, T);
}

// Where the object lists and the parameters may go by the registers as the CPU's side has them, into the
// thread's spans and the cycle's
static void taSpan(struct DC* dc, struct DcTaThread* T) {
	const struct Holly* H = &dc->holly;
	uint32_t mask = H->vramMask & ~3u, words = 0;
	uint32_t base = HOLLY_PVR(H, PVR_TA_OL_BASE) & 0xFFFFFC, limit = HOLLY_PVR(H, PVR_TA_OL_LIMIT) & 0xFFFFFC;
	for (unsigned l = 0; l <= TA_LIST_PUNCH_THROUGH; ++l) {
		unsigned code = (HOLLY_PVR(H, PVR_TA_ALLOC_CTRL) >> (4 * l)) & 3;
		words += code ? 4u << code : 0;
	}
	uint32_t last = base + 4 * words * HOLLY_TILES;
	T->nextLow = limit < T->nextLow ? limit : T->nextLow;
	T->nextHigh = limit > T->nextHigh ? limit : T->nextHigh;
	uint32_t low = base < T->nextLow ? base : T->nextLow, high = (last > T->nextHigh ? last : T->nextHigh) + 128;  // (the block a limit lets through)
	if (high > mask) {
		low = 0;
		high = mask;
	}
	taSpanAdd(&T->lists, low, high);
	low = HOLLY_PVR(H, PVR_TA_ISP_BASE) & 0xFFFFFC;
	high = HOLLY_PVR(H, PVR_TA_ISP_LIMIT) & 0xFFFFFC;
	taSpanAdd(&T->params, low, high);
	T->madeLow = low < T->madeLow ? low : T->madeLow;
	T->madeHigh = high > T->madeHigh ? high : T->madeHigh;
	struct TaCycle* C = &T->cycles[T->cycle];
	if (C->paramLow <= C->paramHigh && C->paramBase != (low & 0xF00000)) {
		low = 0;  // (from two megabytes: anywhere)
		high = 0xFFFFFF;
	} else {
		C->paramBase = low & 0xF00000;
	}
	C->paramLow = low < C->paramLow ? low : C->paramLow;
	C->paramHigh = high > C->paramHigh ? high : C->paramHigh;
	T->spanDue = false;
}

// The state goes to the thread: what the CPU's side follows, and where the object lists may be (the
// usable runs', the list's being taken, and those to come by the registers)
static void taFeedBegin(struct DC* dc, struct DcTaThread* T) {
	const struct Holly* H = &dc->holly;
	T->list = H->taList;
	T->q.half = H->taHalf;
	T->kind = H->taVertexKind;
	T->pcw = H->taPcw;
	T->first = H->taParam[0];
	T->lists.count = T->params.count = 0;
	for (unsigned r = 0; r < 10; ++r) {
		const struct HollyTaRun* M = &dc->taRuns.run[r];
		if (M->usable) {
			taSpanAdd(&T->lists, M->low, M->high);
			taSpanAdd(&T->lists, M->moreLow, M->moreHigh);
		}
	}
	T->madeLow = dc->taRuns.madeLow;
	T->madeHigh = dc->taRuns.madeHigh;
	T->nextLow = T->nextHigh = T->regs[PVR_TA_NEXT_OPB >> 2] & 0xFFFFFC;
	taSpan(dc, T);
	// (the thread has no blocks; the next given tell it)
	T->placing = !T->placingAfter;
	if (T->placing) {
		taPlaceFrom(&T->place, H);
		T->placed = T->q.queued;
	}
	T->feeding = true;
	__atomic_store_n(&T->hold, false, __ATOMIC_SEQ_CST);
}

// The registers the accelerator changes as they are after every block so far, for the CPU to read (games do
// at each list's end): the state stays the thread's, which may go on making polygons ahead
static void dcTaSettle(struct DC* dc) {
	struct DcTaThread* T = dc->taThread;
	if (!T || !T->feeding) {
		return;
	}
	taWaitFor(T, &T->listed, T->q.queued);
	T->q.plain = 0;
	taErrors(dc, T);
	taFeedBegin(dc, T);
}

static uint32_t dcTaRead(struct DC* dc, uint32_t r) {
	struct DcTaThread* T = dc->taThread;
	if (T && r != PVR_TA_ITP_CURRENT) {
		T->placingAfter = 256;
	} else if (T && T->feeding && T->placing) {
		taWaitFor(T, &T->placed, T->q.queued);
		return T->place.itp;
	} else if (T && T->placingAfter) {
		--T->placingAfter;
	}
	dcTaSettle(dc);
	return HOLLY_TPVR(&dc->holly, r);
}

static void taQueue(struct DcTaThread* T, unsigned kind, const void* block, size_t size) {
	if (T->q.queued - __atomic_load_n(&T->q.done, __ATOMIC_ACQUIRE) >= TA_QUEUE) {
		taWait(T, T->q.queued - TA_QUEUE / 2);
	}
	memcpy(T->q.blocks[T->q.queued & (TA_QUEUE - 1)], block, size);
	T->q.kinds[T->q.queued & (TA_QUEUE - 1)] = (uint8_t) kind;
	++T->q.queued;
	if (T->q.queued - T->q.published >= TA_PUBLISH) {
		taPublish(T);
	} else if (T->q.queued >= T->q.stop) {
		taStop(T);
	}
}

// A register the accelerator or a scene goes by written
static void dcTaReg(struct DC* dc, uint32_t r, uint32_t v) {
	struct DcTaThread* T = dc->taThread;
	if (!T || dc->holly.pvr[r >> 2] == v) {
		return;
	}
	if (!T->feeding) {
		T->regs[r >> 2] = v;
		return;
	}
	taQueue(T, TA_REG, (const uint32_t[2]) { r, v }, 8);
	dc->holly.pvr[r >> 2] = v;
	T->spanDue = true;
	if (T->list != TA_LIST_NONE) {
		taSpan(dc, T);
	}
}

// Where the cycle's lists' first blocks are, for a render to find it by
static void taCycleSpan(struct DC* dc, struct TaCycle* C) {
	const struct Holly* H = &dc->holly;
	uint32_t base = HOLLY_PVR(H, PVR_TA_OL_BASE) & 0xFFFFFC, clip = HOLLY_PVR(H, PVR_TA_GLOB_TILE_CLIP), words = 0;
	for (unsigned l = 0; l <= TA_LIST_PUNCH_THROUGH; ++l) {
		unsigned code = (HOLLY_PVR(H, PVR_TA_ALLOC_CTRL) >> (4 * l)) & 3;
		words += code ? 4u << code : 0;
	}
	uint32_t end = base + 4 * words * ((clip & 0x3F) + 1) * (((clip >> 16) & 0xF) + 1);
	C->low = base < C->low ? base : C->low;
	C->high = end > C->high ? end : C->high;
}

static void dcTaStrobe(struct DC* dc, uint32_t r) {
	struct DcTaThread* T = dc->taThread;
	if (T && r == PVR_TA_LIST_INIT) {
		T->cycle = (T->cycle + 1) % TA_CYCLES;
		struct TaCycle* C = &T->cycles[T->cycle];
		C->count = 0;
		memset(C->seen, 0, sizeof(C->seen));
		C->low = ~0u;
		C->high = 0;
		C->paramLow = ~0u;
		C->paramHigh = 0;
		C->odd = false;
	}
	if (T && r != PVR_SOFTRESET) {
		taCycleSpan(dc, &T->cycles[T->cycle]);
	}
	if (!T || !T->feeding) {
		hollyTaStrobe(&dc->holly, r);
		return;
	}
	taQueue(T, TA_STROBE, &r, 4);
	if (r == PVR_TA_LIST_INIT) {
		T->nextLow = T->nextHigh = HOLLY_PVR(&dc->holly, PVR_TA_NEXT_OPB_INIT) & 0xFFFFFC;
	}
	T->spanDue = true;
	T->list = TA_LIST_NONE;
	T->q.half = false;
	T->q.plain = 0;
}

// A texture a polygon names, into the cycle's
static void taTexture(struct TaCycle* C, uint32_t tsp, uint32_t tcw) {
	uint32_t key = tsp & 0x3F, at = (tcw * 0x9E3779B1u + key * 0x85EBCA6Bu) >> 20;
	for (; C->seen[at]; at = (at + 1) & (TA_SEEN - 1)) {
		const uint32_t* t = C->textures[C->seen[at] - 1];
		if (t[1] == tcw && (t[0] & 0x3F) == key) {
			return;
		}
	}
	if (C->count == TA_TEXTURES) {
		C->odd = true;
		return;
	}
	C->textures[C->count][0] = tsp;
	C->textures[C->count][1] = tcw;
	C->seen[at] = (uint16_t) ++C->count;
}

static bool dcTaFeed(struct DC* dc, const uint32_t* block) {
	struct DcTaThread* T = dc->taThread;
	if (!T->feeding) {
		taFeedBegin(dc, T);
	}
	taQueue(T, TA_BLOCK, block, 32);
	if (T->q.plain && (T->q.half || block[0] >> 29 == 7)) {
		T->q.half = !T->q.half && T->q.plain == 2;
		return true;
	}
	// what hollyTaParameter() does with it, as far as the lists' ends need
	uint32_t pcw = block[0];
	if (!T->q.half && (pcw >> 29 == 4 || pcw >> 29 == 5) && (pcw & 8)) {
		struct TaCycle* C = &T->cycles[T->cycle];
		if (block[2] != C->textures[TA_TEXTURES][0] || block[3] != C->textures[TA_TEXTURES][1] || !C->count) {
			C->textures[TA_TEXTURES][0] = block[2];  // (the last one's)
			C->textures[TA_TEXTURES][1] = block[3];
			taTexture(C, block[2], block[3]);
		}
		if (pcw & 0x40) {
			taTexture(C, block[4], block[5]);
		}
	}
	if (T->q.half) {
		T->q.half = false;
		pcw = T->first;
	} else if (taLongOf(T->list, T->kind, T->pcw, pcw)) {
		T->q.half = true;
		T->first = pcw;
		if (pcw >> 29 != 7) {
			T->q.plain = 0;  // (its second half changes more)
		}
		return true;
	}
	switch (pcw >> 29) {
	case 0: {
		unsigned list = T->list == TA_LIST_NONE ? (pcw >> 24) & 7 : T->list;
		T->list = TA_LIST_NONE;
		if (list <= TA_LIST_PUNCH_THROUGH) {
			hollyRaise(&dc->holly, taListEnd[list]);
		}
		break;
	}
	case 2:
		T->cycles[T->cycle].odd = true;
		T->list = T->list == TA_LIST_NONE ? (pcw >> 24) & 7 : T->list;
		break;
	case 4:
	case 5:
		T->list = T->list == TA_LIST_NONE ? (pcw >> 24) & 7 : T->list;
		T->pcw = pcw;
		T->kind = T->list == TA_LIST_OPAQUE_MODIFIER || T->list == TA_LIST_TRANSLUCENT_MODIFIER ? TA_VERTEX_VOLUME
		          : pcw >> 29 == 5 ? TA_VERTEX_SPRITE : TA_VERTEX_POLYGON;
		break;
	}
	if (T->spanDue && T->list != TA_LIST_NONE) {
		taSpan(dc, T);
	}
	T->q.plain = T->list == TA_LIST_NONE ? 0 : taLongOf(T->list, T->kind, T->pcw, 0xE0000000) ? 2 : 1;
	if (T->q.plain == 2) {
		T->first = 0xE0000000;  // (compiled code may queue the next first half, a vertex's)
	}
	return true;
}

// The CPU's side writes at a (a 32-bit path offset), where parameters may be, while the thread has them
static inline void taWrote(struct DcTaThread* T, uint32_t a) {
	struct HollyTaWrites* W = &T->written;
	unsigned i = W->last;
	if (W->at[i] != T->q.queued) {
		i = W->last = (W->last + 1) % HOLLY_TA_WRITES;
		W->dropped = W->at[i] > W->dropped ? W->at[i] : W->dropped;
		W->at[i] = T->q.queued;
		W->low[i] = ~0u;
		W->high[i] = 0;
	}
	W->low[i] = a < W->low[i] ? a : W->low[i];
	W->high[i] = a > W->high[i] ? a : W->high[i];
}

// Whether the CPU's side writes at a where the parameters of blocks not taken yet may go: not from where
// the last of them ends on, where games put the background's
static bool taWritesUnder(struct DC* dc, struct DcTaThread* T, uint32_t a) {
	if (__atomic_load_n(&T->q.done, __ATOMIC_ACQUIRE) >= T->q.queued || !taSpansHold(&T->params, a)) {
		return false;
	}
	uint32_t itp;
	if (T->placing) {
		taWaitFor(T, &T->placed, T->q.queued);
		itp = T->place.itp & 0xFFFFFC;
	} else if (__atomic_load_n(&T->listed, __ATOMIC_ACQUIRE) >= T->q.queued) {
		itp = T->regs[PVR_TA_ITP_CURRENT >> 2] & 0xFFFFFC;
	} else {
		return true;
	}
	uint32_t base = HOLLY_PVR(&dc->holly, PVR_TA_ISP_BASE) & 0xFFFFFC, limit = HOLLY_PVR(&dc->holly, PVR_TA_ISP_LIMIT) & 0xFFFFFC;
	return a < base || a > limit || a < itp;
}

// The video RAM's byte at at (a 64-bit path offset) written by the CPU's side: whether the runs must be
// told, the thread done
static inline bool dcTaWritten(struct DC* dc, uint32_t at) {
	struct DcTaThread* T = dc->taThread;
	if (T->feeding) {
		uint32_t a = ((at >> 1) & 0x3FFFFC) | ((at & 4) << 20) | (at & 0x800000);
		if (!taSpansHold(&T->lists, a) &&
		    (!taSpansHold(&T->sceneAt, a) || T->scene <= __atomic_load_n(&T->q.done, __ATOMIC_ACQUIRE)) &&
		    !taWritesUnder(dc, T, a)) {
			if (a >= T->madeLow && a <= T->madeHigh) {
				taWrote(T, a);
			}
			return false;
		}
		dcTaSync(dc);
	}
	return true;
}

// Whether words first to last (32-bit path offsets) are nothing to the thread: none of dcTaWritten()'s places
static inline bool taSpansMeet(const struct TaSpans* S, uint32_t first, uint32_t last) {
	for (unsigned i = 0; i < S->count; ++i) {
		if (taMeet(first, last, S->at[i][0], S->at[i][1])) {
			return true;
		}
	}
	return false;
}

static inline bool dcTaRowApart(struct DC* dc, uint32_t first, uint32_t last) {
	const struct DcTaThread* T = dc->taThread;
	return !T->feeding || (!taSpansMeet(&T->lists, first, last) && !taSpansMeet(&T->sceneAt, first, last) && !taSpansMeet(&T->params, first, last) &&
	                       !taMeet(first, last, T->madeLow, T->madeHigh));
}

// The registers the thread changed back where a state has them; the thread's from there
static void dcTaRegsBack(struct DC* dc) {
	struct DcTaThread* T = dc->taThread;
	if (T) {
		dcTaSync(dc);
		HOLLY_PVR(&dc->holly, PVR_TA_NEXT_OPB) = T->regs[PVR_TA_NEXT_OPB >> 2];
		HOLLY_PVR(&dc->holly, PVR_TA_ITP_CURRENT) = T->regs[PVR_TA_ITP_CURRENT >> 2];
		memcpy(&HOLLY_PVR(&dc->holly, PVR_TA_OL_POINTERS), &T->regs[PVR_TA_OL_POINTERS >> 2], 4 * HOLLY_TILES);
	}
}

static void dcTaRegsTaken(struct DC* dc) {
	struct DcTaThread* T = dc->taThread;
	if (T) {
		memcpy(T->regs, dc->holly.pvr, sizeof(T->regs));
		for (unsigned i = 0; i < TA_CYCLES; ++i) {
			T->cycles[i].odd = true;  // (what a state's polygons named isn't known)
		}
	}
}

// A render whose scene can be made later: dc->late set up. Its region array names each tile once at the
// most, tiles' lists in one cycle's blocks.
static bool dcTaLate(struct DC* dc) {
	struct DcTaThread* T = dc->taThread;
	const struct Holly* H = &dc->holly;
	if (!T || H->vramB || (HOLLY_PVR(H, PVR_FB_W_SOF1) & 0x01000000)) {
		return false;
	}
	uint32_t first = HOLLY_PVR(H, PVR_REGION_BASE) & 0xFFFFFC, region = first;
	bool type2 = HOLLY_PVR(H, PVR_FPU_PARAM_CFG) & (1u << 21), last = false;
	unsigned most[2] = { 0, 0 };
	uint32_t low = ~0u, high = 0;
	for (unsigned n = 0; !last; ++n) {
		if (n == 2 * HOLLY_TILES) {
			return false;
		}
		uint32_t control = taRead(H, region);
		unsigned tx = (control >> 2) & 63, ty = (control >> 8) & 63;
		most[0] = tx > most[0] ? tx : most[0];
		most[1] = ty > most[1] ? ty : most[1];
		for (unsigned slot = 0; slot < (type2 ? 5 : 4); ++slot) {
			uint32_t pointer = taRead(H, region + 4 + 4 * slot);
			if (!(pointer & 0x80000000)) {
				pointer &= 0xFFFFFC;
				low = pointer < low ? pointer : low;
				high = pointer > high ? pointer : high;
			}
		}
		region += type2 ? 24 : 20;
		last = control & 0x80000000;
	}
	struct TaCycle* C = NULL;
	for (unsigned i = 0; i < TA_CYCLES && !C; ++i) {
		struct TaCycle* N = &T->cycles[(T->cycle + TA_CYCLES - i) % TA_CYCLES];
		if (low >= N->low && high < N->high) {
			C = N;
		}
	}
	if (!C || C->odd) {
		return false;
	}
	// the background's texture
	uint32_t tag = HOLLY_PVR(H, PVR_ISP_BACKGND_T), at = (HOLLY_PVR(H, PVR_PARAM_BASE) & 0xF00000) + ((tag >> 3) & 0x1FFFFF) * 4;
	if (taRead(H, at) & (1u << 25)) {
		taTexture(C, taRead(H, at + 4), taRead(H, at + 8));
		if ((tag >> 27) & 1) {
			taTexture(C, taRead(H, at + 12), taRead(H, at + 16));
		}
	}
	if (!T->feeding) {
		taFeedBegin(dc, T);
	}
	// (one scene is to be made at a time: dcSceneInto() waits for the last)
	uint32_t params = HOLLY_PVR(H, PVR_PARAM_BASE) & 0xF00000;
	unsigned vertex = 3 + ((tag >> 24) & 7) * ((tag >> 27) & 1 ? 2 : 1);
	T->sceneAt.count = 0;
	taSpanAdd(&T->sceneAt, first, region);
	taSpanAdd(&T->sceneAt, at, at + 4 * (5 + ((tag & 7) + 3) * vertex));
	if (C->paramBase == params && C->paramHigh != 0xFFFFFF) {
		taSpanAdd(&T->sceneAt, C->paramLow, C->paramHigh);
	} else {
		taSpanAdd(&T->sceneAt, 0, 0xFFFFFF);
	}
	dc->late.on = true;
	dc->late.width = (most[0] + 1) * CORE_TILE;
	dc->late.height = (most[1] + 1) * CORE_TILE;
	dc->late.textures = (const uint32_t(*)[2]) C->textures;
	dc->late.textureCount = C->count;
	return true;
}

void dcSceneInto(struct DC* dc, struct HollyScene* into, void (*ready)(void* user, struct HollyScene* into), void* user) {
	struct DcTaThread* T = dc->taThread;
	if (T->scene) {
		// the errors before the last render, whose scene is made by now, or nearly
		taWait(T, T->scene);
		uint32_t* errors = &T->sceneErrors[(T->askedNext + TA_ASKED - 1) % TA_ASKED];
		taRaise(dc, *errors);
		*errors = 0;
	}
	T->asked[T->askedNext] = T->written;
	struct TaSceneInto to = { into, ready, user, T->askedNext };
	T->askedNext = (T->askedNext + 1) % TA_ASKED;
	taQueue(dc->taThread, TA_SCENE, &to, sizeof(to));
	dc->taThread->scene = dc->taThread->q.queued;
	taPublish(dc->taThread);
}

bool dcSetTaThread(struct DC* dc, bool on) {
	struct DcTaThread* T = dc->taThread;
	if (on == (T != NULL)) {
		return true;
	}
	if (!on) {
		dcTaRegsBack(dc);
		dc->taRegs = dc->holly.pvr;
		pthread_mutex_lock(&T->lock);
		T->quit = true;
		pthread_cond_signal(&T->given);
		pthread_mutex_unlock(&T->lock);
		pthread_join(T->thread, NULL);
		dc->taThread = NULL;
	} else {
		T = calloc(1, sizeof(*T));
		if (!T) {
			return false;
		}
		T->q.blocks = malloc(TA_QUEUE * sizeof(*T->q.blocks));
		T->q.kinds = T->kinds;
		pthread_mutex_init(&T->lock, NULL);
		pthread_cond_init(&T->given, NULL);
		pthread_cond_init(&T->taken, NULL);
		dc->taThread = T;
		struct TaLater* L = &T->later;
		L->blocks = (const uint32_t(*)[8]) T->q.blocks;
		L->mask = TA_QUEUE - 1;
		L->capacity = TA_QUEUE / 4 + 512;  // (as many blocks as the thread lets wait)
		L->strips = malloc(L->capacity * sizeof(*L->strips));
		L->global = malloc(L->capacity * sizeof(*L->global));
		L->due = L->globalDue = true;
		memset(L->from, 0xFF, sizeof(L->from));
		if (T->q.blocks && L->strips && L->global && !pthread_create(&T->thread, NULL, taWork, dc)) {
			dc->taRegs = T->regs;
			dcTaRegsTaken(dc);
			return true;
		}
		dc->taThread = NULL;
	}
	pthread_mutex_destroy(&T->lock);
	pthread_cond_destroy(&T->given);
	pthread_cond_destroy(&T->taken);
	free(T->q.blocks);
	free(T->later.strips);
	free(T->later.global);
	free(T);
	return !on;
}

#else

static void dcTaRaise(struct DC* dc, unsigned source) {
	hollyRaise(&dc->holly, source);
}
static void dcTaSync(struct DC* dc) {
	(void) dc;
}
static inline struct TaLater* dcTaLater(struct DC* dc) {
	(void) dc;
	return NULL;
}
static uint32_t dcTaRead(struct DC* dc, uint32_t r) {
	return HOLLY_TPVR(&dc->holly, r);
}
static bool dcTaFeed(struct DC* dc, const uint32_t* block) {
	(void) dc;
	(void) block;
	return false;
}
static void dcTaReg(struct DC* dc, uint32_t r, uint32_t v) {
	(void) dc;
	(void) r;
	(void) v;
}
static void dcTaStrobe(struct DC* dc, uint32_t r) {
	hollyTaStrobe(&dc->holly, r);
}
static void dcTaRegsBack(struct DC* dc) {
	(void) dc;
}
static void dcTaRegsTaken(struct DC* dc) {
	(void) dc;
}
static bool dcTaLate(struct DC* dc) {
	(void) dc;
	return false;
}
void dcSceneInto(struct DC* dc, struct HollyScene* into, void (*ready)(void* user, struct HollyScene* into), void* user) {
	(void) dc;
	(void) into;
	(void) ready;
	(void) user;
}
static inline bool dcTaWritten(struct DC* dc, uint32_t at) {
	(void) dc;
	(void) at;
	return true;
}
static inline bool dcTaRowApart(struct DC* dc, uint32_t first, uint32_t last) {
	(void) dc;
	(void) first;
	(void) last;
	return true;
}
bool dcSetTaThread(struct DC* dc, bool on) {
	(void) dc;
	return !on;
}

#endif
