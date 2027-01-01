/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARQDC_JIT_LAYOUT_H
#define ARQDC_JIT_LAYOUT_H

#include "codemem.h"

// How the code memory is laid out, and the retry of a block that doesn't fit: arqGBA's, as it stands.
// Included after jit-compile.h; the backend defines compileInStretch.

// Blocks' bodies are kept apart from their cold code (slow paths, exits, and whole careful copies),
// so the code a game spends its time in is dense in the caches; on a Cortex-A7 or A55 with 32 KiB of
// instruction cache, that decides much of a busy game's speed. The code memory is laid out in
// stretches, each with a part for bodies and a part for cold code, so a block's cold code stays near
// its body. The sizes and the shares below are arqGBA's, measured on GBA games.
enum {
	STRETCH = 1 << 20,
	// The first stretch's part for bodies; later ones are split as the game's blocks have been so
	// far (on the GBA, one game's took about 160 bytes of body to 900 of cold code, and a fixed split
	// of 352 to 640 KiB left 70% of the code memory unused).
	HOT_PART = 352 << 10,
	HOT_PART_MIN = 64 << 10,
	HOT_PART_MAX = STRETCH - (128 << 10),
	// Room a block may need in each part; one that needs more is compiled again in a new stretch.
	HOT_ROOM = 16 << 10,
	COLD_ROOM = 32 << 10,
};

static bool compileInStretch(struct Jit*, struct Block*, struct Inst* insts, int count);

// Stretches are laid out in whole slots, which jit.c reclaims when the code memory is full.
_Static_assert((int) STRETCH == (int) JIT_SLOT, "a stretch is a slot");

enum {
	// When one part of a stretch is full and the other has at least this much room, that room is
	// laid out as a smaller stretch of its own rather than left: on the GBA, a fixed split wasted
	// about 40% of the code memory in a game whose careful copies (cold code) come in bursts.
	CARVE_MIN = 128 << 10,
};

// The part for bodies in size bytes: a quarter more than the share seen so far.
static size_t hotShare(const struct Jit* jit, size_t size, size_t least, size_t most) {
	size_t hot = size * HOT_PART / STRETCH;
	uint64_t const total = jit->hotBytes + jit->coldBytes;
	if (total > (256 << 10)) {
		hot = (size_t) (size * jit->hotBytes * 5 / 4 / total);
	}
	hot = hot < least ? least : hot > most ? most : hot;
	return hot & ~(size_t) 0x3F;
}

// Notes that from start on, code at or past hotEnd is cold, keeping the marks in address order.
static bool addMark(struct Jit* jit, uint8_t* start, uint8_t* hotEnd) {
	if (jit->markCount >= jit->markCap) {
		return false;
	}
	int at = jit->markCount;
	while (at > 0 && jit->marks[at - 1].start >= start) {
		--at;
	}
	if (at < jit->markCount && jit->marks[at].start == start) {
		jit->marks[at].hotEnd = hotEnd;
		return true;
	}
	memmove(&jit->marks[at + 1], &jit->marks[at], (size_t) (jit->markCount - at) * sizeof(*jit->marks));
	jit->marks[at] = (struct StretchMark) { start, hotEnd };
	++jit->markCount;
	return true;
}

// Lays out [base, end) as a stretch: block bodies fill its first part and cold code its second.
static void layStretch(struct Jit* jit, uint8_t* base, uint8_t* end, size_t hot) {
	jit->currentSlot = (int) ((size_t) (base - jit->codeStart) / JIT_SLOT);
	jit->codeNext = base;
	jit->hotEnd = base + hot;
	jit->coldNext = jit->hotEnd;
	jit->coldEnd = end;
}

// What the stretch being left had no use for.
static void leave(struct Jit* jit) {
	if (jit->hotEnd) {
		jit->wastedBytes += (uint64_t) (jit->hotEnd - jit->codeNext) + (uint64_t) (jit->coldEnd - jit->coldNext);
	}
}

// Forgets the marks of a slot being laid out again.
static void dropMarks(struct Jit* jit, const uint8_t* start, const uint8_t* end) {
	int kept = 0;
	for (int i = 0; i < jit->markCount; ++i) {
		if (jit->marks[i].start < start || jit->marks[i].start >= end) {
			jit->marks[kept++] = jit->marks[i];
		}
	}
	jit->markCount = kept;
}

// A new stretch from the code memory no stretch has taken, or once all of it has been, from the
// slot jit.c reclaims. Fails if there is neither.
static bool freshStretch(struct Jit* jit) {
	uint8_t* base;
	bool const fresh = jit->codeEnd - jit->freshNext >= STRETCH;
	if (fresh) {
		if (jit->markCount + 1 > jit->markCap) {
			return false;
		}
		base = jit->freshNext;
	} else {
		base = jitReclaimSlot(jit);
		if (!base) {
			return false;
		}
		dropMarks(jit, base, base + STRETCH);
		if (jit->markCount + 1 > jit->markCap) {
			return false;
		}
	}
	size_t const hot = hotShare(jit, STRETCH, HOT_PART_MIN, HOT_PART_MAX);
	leave(jit);
	addMark(jit, base, base + hot);
	layStretch(jit, base, base + STRETCH, hot);
	if (fresh) {
		jit->freshNext = base + STRETCH;
	}
	return true;
}

// The room one part of the stretch being filled has left, laid out as a stretch of its own, when
// the other part is full. The bodies' room: the new stretch's code is past all bodies so far, and
// the marks then say its last part is the old stretch's cold code again. The cold room: past all
// code of the old stretch.
static bool carveStretch(struct Jit* jit, bool fromHot) {
	uint8_t* const base = fromHot ? jit->codeNext : jit->coldNext;
	uint8_t* const end = fromHot ? jit->hotEnd : jit->coldEnd;
	size_t const size = (size_t) (end - base);
	if (size < CARVE_MIN || jit->markCount + 2 > jit->markCap) {
		return false;
	}
	size_t const hot = hotShare(jit, size, HOT_ROOM * 2, size - COLD_ROOM * 2);
	if (fromHot) {
		jit->wastedBytes += (uint64_t) (jit->coldEnd - jit->coldNext);
		addMark(jit, end, end);
	} else {
		jit->wastedBytes += (uint64_t) (jit->hotEnd - jit->codeNext);
	}
	addMark(jit, base, base + hot);
	layStretch(jit, base, end, hot);
	return true;
}

// After a flush, compiling starts in a new stretch.
void backendReset(struct Jit* jit) {
	jit->markCount = 0;
	jit->freshNext = jit->codeNext;
	jit->hotEnd = NULL;
	freshStretch(jit);
}

// Whether an address is in a stretch's cold part.
bool backendColdSide(const struct Jit* jit, const uint8_t* p) {
	int lo = 0;
	int hi = jit->markCount;
	while (hi - lo > 1) {
		int const mid = (lo + hi) / 2;
		if (jit->marks[mid].start <= p) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return jit->markCount && p >= jit->marks[lo].start && p >= jit->marks[lo].hotEnd;
}

// Forgets what a compile whose code didn't fit left behind.
static void abandon(struct Compiler* c) {
	c->block->siteCount = 0;
	c->block->fastCount = 0;
	free(c->block->out);
	c->block->out = NULL;
	c->block->outCount = 0;
}

// A block's code goes in the stretch being filled while there is room for a large block there,
// otherwise in a new one; a block too large for the room left is compiled again in a new stretch.
// Fails if the code memory is full; the caller then flushes.
static bool backendCompileHere(struct Jit*, struct Block*, struct Inst*, int);

// Counts the bytes each part took.
bool backendCompile(struct Jit* jit, struct Block* block, struct Inst* insts, int count) {
	codeMemWrite();
	bool const ok = backendCompileHere(jit, block, insts, count);
	codeMemRun();
	if (!ok) {
		return false;
	}
	jit->hotBytes += (uint64_t) (jit->codeNext - jit->hotMark);
	jit->coldBytes += (uint64_t) (jit->coldNext - jit->coldMark);
	block->codeBytes = (uint32_t) ((jit->codeNext - jit->hotMark) + (jit->coldNext - jit->coldMark));
	if (block->careful) {
		++jit->carefulCompiles;
		jit->carefulBytes += (uint64_t) (jit->coldNext - jit->coldMark);
	}
	return true;
}

static bool backendCompileHere(struct Jit* jit, struct Block* block, struct Inst* insts, int count) {
	bool const hotFull = jit->hotEnd - jit->codeNext < HOT_ROOM;
	if (hotFull || jit->coldEnd - jit->coldNext < COLD_ROOM) {
		if (!carveStretch(jit, !hotFull) && !freshStretch(jit)) {
			return false;
		}
	}
	jit->hotMark = jit->codeNext;
	jit->coldMark = jit->coldNext;
	if (compileInStretch(jit, block, insts, count)) {
		return true;
	}
	if (!freshStretch(jit)) {
		return false;
	}
	jit->hotMark = jit->codeNext;
	jit->coldMark = jit->coldNext;
	return compileInStretch(jit, block, insts, count);
}

#endif
