/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The AICA's ARM run from blocks of instructions decoded once, while the recompiler is on. Included
// by dc.c after aica.inc, whose ARM it runs exactly as aicaRunTo() steps it: the same clocks,
// registers, pipeline and memory, instruction for instruction.
//
// A block starts at an ARM-state instruction in the sound RAM and runs on to one that may write the
// PC (a branch, a load or an operation into r15, LDM with r15, MSR, SWI, anything undefined) or to
// AICA_ARMJIT_MAX instructions. It is run only when the pipeline holds the two instructions memory
// does there, and it stops, as the steps do, at the first instruction that starts at or after the
// end of the sample (for the sample to be made). Each instruction does what a step does: r15 moves
// on, the fetch two ahead costs its clock, and the instruction runs when its condition passes. The
// block is left early after a store to the AICA's registers (the ARM's interrupt may come before
// the next instruction) or to an instruction compiled from (the block is thrown away, and the
// pipeline keeps the instructions it had already fetched).
//
// Blocks note which sound RAM words they came from, a bit a word; every write to the sound RAM
// (the ARM's, the main CPU's and DMA's, the DSP's) checks the bit and throws away the blocks of a
// word written.

enum {
	AICA_ARMJIT_MAX = 32,
	AICA_ARMJIT_HASH = 4096,
	AICA_ARMJIT_PAGE = 12,  // the blocks are listed by 4 KB page
	AICA_ARMJIT_TABLE = 8192,  // the host code's table of blocks by address
};

// A block's host code by its address, for a block's code to go on to the next without C
struct AicaJitEntry {
	uint32_t pc;  // (~0 for none)
	uint32_t pad;
	const void* code;
};

struct AicaJitBlock {
	uint32_t start;
	uint16_t count;
	bool valid;
	void* code;  // its host code (AArch64)
	struct AicaJitBlock* hashNext;
	struct AicaJitBlock* pageNext[2];  // (a block may cross into a second page)
	struct AicaJitBlock* deadNext;
	// Per instruction: whether it stores (its pipeline is kept before it runs)
	uint8_t stores[AICA_ARMJIT_MAX];
	struct Inst inst[AICA_ARMJIT_MAX];
};

struct AicaJit {
	// (these two first, for the host code to reach)
	uint32_t* words;  // a bit per sound RAM word compiled from
	struct AicaJitEntry* table;  // AICA_ARMJIT_TABLE entries
	struct AicaJitBlock* hash[AICA_ARMJIT_HASH];
	struct AicaJitBlock** pages;  // (AICA_RAM_MAX >> AICA_ARMJIT_PAGE lists)
	struct AicaJitBlock* dead;  // thrown away while running, freed after
	bool running;
	// What ends a block early: ARM(stepReload) ran, a store reached the registers or code
	bool jumped, leave;
	bool off;  // ARQDC_NO_ARMJIT
	uint64_t ran;  // instructions run from blocks (ARQDC_STATS)
	uint64_t runs, compiles, slows, slowStores;  // (the host code's)
	// The host code (AArch64): its buffer, where the blocks' code starts and where the next goes,
	// the way in and out, and the pipeline kept by the last store run in C, and its address
	uint8_t* code;
	uint8_t* codeBase;
	uint8_t* codeAt;
	uint32_t (*enter)(struct AICA* A, struct AicaJit* J, uint64_t stop, const void* code);
	void* exit;
	uint32_t keep[2];
	uint32_t keptAt;
};

static inline uint32_t aicaJitHash(uint32_t pc) {
	return (pc >> 2) & (AICA_ARMJIT_HASH - 1);
}

static struct AicaJit* aicaJitCreate(void) {
	struct AicaJit* J = calloc(1, sizeof(*J));
	if (!J) {
		return NULL;
	}
	J->pages = calloc(AICA_RAM_MAX >> AICA_ARMJIT_PAGE, sizeof(*J->pages));
	J->words = calloc(AICA_RAM_MAX / 4 / 32 + 2, sizeof(*J->words));  // (the host code reads 64 bits)
	J->table = malloc(AICA_ARMJIT_TABLE * sizeof(*J->table));
	if (!J->pages || !J->words || !J->table) {
		free(J->pages);
		free(J->words);
		free(J->table);
		free(J);
		return NULL;
	}
	memset(J->table, 0xFF, AICA_ARMJIT_TABLE * sizeof(*J->table));
	J->off = getenv("ARQDC_NO_ARMJIT") != NULL;
	return J;
}

#if defined(__aarch64__) && !defined(ARQDC_NO_A64_ARMJIT)
#define AICA_ARMJIT_A64 1
#include "armjit-a64.inc"
#endif

static void aicaJitCodeStart(struct AicaJit* J, struct AICA* A) {
#ifdef AICA_ARMJIT_A64
	if (!J->off && !getenv("ARQDC_THREADED_ARMJIT") && !aicaJitCodeCreate(J, A)) {
		J->off = true;
	}
#else
	(void) J;
	(void) A;
#endif
}

static void aicaJitFreeDead(struct AicaJit* J) {
	while (J->dead) {
		struct AicaJitBlock* b = J->dead;
		J->dead = b->deadNext;
		free(b);
	}
}

// Every block goes (a state loaded, or the machine destroyed).
static void aicaJitFlush(struct AicaJit* J) {
	if (!J) {
		return;
	}
	for (int h = 0; h < AICA_ARMJIT_HASH; ++h) {
		struct AicaJitBlock* b = J->hash[h];
		while (b) {
			struct AicaJitBlock* next = b->hashNext;
			b->valid = false;
			b->deadNext = J->dead;
			J->dead = b;
			b = next;
		}
		J->hash[h] = NULL;
	}
	memset(J->pages, 0, (AICA_RAM_MAX >> AICA_ARMJIT_PAGE) * sizeof(*J->pages));
	memset(J->words, 0, AICA_RAM_MAX / 4 / 32 * sizeof(*J->words));
	memset(J->table, 0xFF, AICA_ARMJIT_TABLE * sizeof(*J->table));
	if (!J->running) {
		aicaJitFreeDead(J);
		J->codeAt = J->codeBase;
	}
}

static void aicaJitDestroy(struct AicaJit* J) {
	if (J) {
		if (getenv("ARQDC_STATS")) {
			fprintf(stderr, "ARM blocks: %llu instructions, %llu runs, %llu compiled, %llu in C, %llu stores in C\n",
			(unsigned long long) J->ran, (unsigned long long) J->runs, (unsigned long long) J->compiles,
			(unsigned long long) J->slows, (unsigned long long) J->slowStores);
		}
		J->running = false;
		aicaJitFlush(J);
#ifdef AICA_ARMJIT_A64
		aicaJitCodeDestroy(J);
#endif
		free(J->pages);
		free(J->words);
		free(J->table);
		free(J);
	}
}

static void aicaJitUnlinkPage(struct AicaJit* J, struct AicaJitBlock* b, uint32_t page, int which) {
	struct AicaJitBlock** at = &J->pages[page];
	while (*at) {
		struct AicaJitBlock* x = *at;
		int k = x->start >> AICA_ARMJIT_PAGE == page ? 0 : 1;
		if (x == b && k == which) {
			*at = x->pageNext[k];
			return;
		}
		at = &x->pageNext[k];
	}
}

// Throws a block away: out of the hash and its pages, freed now or once the block running is done.
static void aicaJitDrop(struct AicaJit* J, struct AicaJitBlock* b) {
	b->valid = false;
	struct AicaJitEntry* t = &J->table[(b->start >> 2) & (AICA_ARMJIT_TABLE - 1)];
	if (t->pc == b->start) {
		t->pc = ~0u;
	}
	struct AicaJitBlock** at = &J->hash[aicaJitHash(b->start)];
	while (*at && *at != b) {
		at = &(*at)->hashNext;
	}
	if (*at) {
		*at = b->hashNext;
	}
	uint32_t first = b->start >> AICA_ARMJIT_PAGE, last = (b->start + 4u * b->count - 1) >> AICA_ARMJIT_PAGE;
	aicaJitUnlinkPage(J, b, first, 0);
	if (last != first) {
		aicaJitUnlinkPage(J, b, last, 1);
	}
	b->deadNext = J->dead;
	J->dead = b;
}

// A sound RAM word (its offset in the RAM) was written: the blocks compiled from it go. The word's
// bit stays set while other blocks may cover it; it is cleared once no block of its page does.
static __attribute__((noinline)) void aicaJitWritten(struct AicaJit* J, uint32_t at) {
	uint32_t page = at >> AICA_ARMJIT_PAGE;
	struct AicaJitBlock* b = J->pages[page];
	while (b) {
		int k = b->start >> AICA_ARMJIT_PAGE == page ? 0 : 1;
		struct AicaJitBlock* next = b->pageNext[k];
		if (at >= b->start && at < b->start + 4u * b->count) {
			aicaJitDrop(J, b);
		}
		b = next;
	}
	if (!J->pages[page]) {
		memset(&J->words[(page << AICA_ARMJIT_PAGE) / 4 / 32], 0, (1u << AICA_ARMJIT_PAGE) / 4 / 32 * sizeof(uint32_t));
	}
	if (J->running) {
		J->leave = true;
	}
}

// Called for every write to the sound RAM, at its offset there.
static inline void aicaJitCheck(struct AicaJit* J, uint32_t at, unsigned size) {
	if (!J) {
		return;
	}
	uint32_t w = at >> 2;
	if (J->words[w >> 5] >> (w & 31) & 1) {
		aicaJitWritten(J, at & ~3u);
	} else if (size > 4 && (J->words[(w + 1) >> 5] >> ((w + 1) & 31) & 1)) {
		aicaJitWritten(J, (at & ~3u) + 4);
	}
}

// Whether an instruction ends its block: it may write the PC or the CPSR's mode and interrupt
// bits, or isn't an ordinary one.
static bool aicaJitEnds(const struct Inst* in) {
	switch (in->kind) {
	case I_ALU:
		return in->rd == 15;
	case I_MEM:
		return in->load && in->rd == 15;
	case I_BLOCK:
		return in->load && (in->list & 0x8000 || !in->list);
	case I_MUL:
	case I_MULL:
	case I_SWP:
	case I_MRS:
		return false;
	default:
		return true;
	}
}

static uint32_t aicaJitWord(const struct AICA* A, uint32_t a) {
	uint32_t v;
	memcpy(&v, &A->ram[a & A->ramMask & ~3u], 4);
	return v;
}

static struct AicaJitBlock* aicaJitCompile(struct AicaJit* J, struct AICA* A, uint32_t pc) {
	struct AicaJitBlock* b = malloc(sizeof(*b));
	if (!b) {
		return NULL;
	}
	b->start = pc;
	b->valid = true;
	b->code = NULL;
	++J->compiles;
	int n = 0;
	uint32_t end = A->ramMask + 1;
	while (n < AICA_ARMJIT_MAX && pc + 4u * n < end) {
		struct Inst* in = &b->inst[n];
		uint32_t a = pc + 4u * n;
		aicaArm_decodeArm(in, a, aicaJitWord(A, a));
		if (in->kind == I_UNDEFINED || in->kind == I_COPROC || in->kind == I_STUB) {
			break;
		}
		b->stores[n] = (in->kind == I_MEM && !in->load) || (in->kind == I_BLOCK && !in->load) || in->kind == I_SWP;
		++n;
		if (aicaJitEnds(in)) {
			break;
		}
	}
	if (!n) {
		free(b);
		return NULL;
	}
	b->count = (uint16_t) n;
	uint32_t h = aicaJitHash(pc);
	b->hashNext = J->hash[h];
	J->hash[h] = b;
	uint32_t first = pc >> AICA_ARMJIT_PAGE, last = (pc + 4u * n - 1) >> AICA_ARMJIT_PAGE;
	b->pageNext[0] = J->pages[first];
	J->pages[first] = b;
	b->pageNext[1] = NULL;
	if (last != first) {
		b->pageNext[1] = J->pages[last];
		J->pages[last] = b;
	}
	// (a store two instructions before the block's end may write the word after it, which the pipeline then has
	// as it was: that ends the run too, where the last instruction may go on to it)
	bool const after = n >= 2 && b->stores[n - 2] && !(b->inst[n - 1].cond == COND_AL && b->inst[n - 1].kind == I_B);
	for (int i = 0; i < n + after; ++i) {
		uint32_t w = (pc >> 2) + (uint32_t) i;
		J->words[w >> 5] |= 1u << (w & 31);
	}
	return b;
}

static struct AicaJitBlock* aicaJitFind(struct AicaJit* J, uint32_t pc) {
	for (struct AicaJitBlock* b = J->hash[aicaJitHash(pc)]; b; b = b->hashNext) {
		if (b->start == pc) {
			return b;
		}
	}
	return NULL;
}

// Runs a block from the ARM's next instruction, if one may run there now (else the interpreter
// steps): true when it ran.
static bool aicaJitRun(struct AicaJit* J, struct AICA* A, uint64_t stop) {
	struct AicaArm* cpu = &A->arm;
	if (J->off || (cpu->cpsr & PSR_T)) {
		return false;
	}
	uint32_t pc = cpu->r[15] - 4;
	if ((pc & 3) || pc > A->ramMask) {
		return false;
	}
	struct AicaJitBlock* b = aicaJitFind(J, pc);
	if (!b) {
		b = aicaJitCompile(J, A, pc);
		if (!b) {
			return false;
		}
	}
	if (cpu->prefetch[0] != aicaJitWord(A, pc) || cpu->prefetch[1] != aicaJitWord(A, pc + 4)) {
		return false;
	}
#ifdef AICA_ARMJIT_A64
	if (J->code) {
		if (b->code) {
			// (back in the table, if another block took its entry)
			struct AicaJitEntry* t = &J->table[(pc >> 2) & (AICA_ARMJIT_TABLE - 1)];
			t->pc = pc;
			t->code = b->code;
		} else {
			if (!aicaJitEmit(J, A, b)) {
				// (the buffer is full: every block goes, and this one is made again)
				aicaJitFlush(J);
				b = aicaJitCompile(J, A, pc);
				if (!b || !aicaJitEmit(J, A, b)) {
					return false;
				}
			}
		}
		J->running = true;
		J->jumped = false;
		J->leave = false;
		cpu->irqMasked = cpu->cpsr & PSR_I;
		++J->runs;
		uint32_t r = J->enter(A, J, stop, b->code);
		J->running = false;
		aicaJitFreeDead(J);
		// (as below, after an instruction run in C, which ends the run; an instruction in host code
		// doesn't touch r15 or the pipeline, and a branch there leaves next at its target)
		uint32_t next = r & ~3u;
		if ((r & 1) && (J->jumped || cpu->r[15] != next + 4 || (cpu->cpsr & PSR_T))) {
			return true;
		}
		bool kept = (r & 2) || ((r & 1) && J->keptAt == next - 4);
		cpu->r[15] = next + 4;
		cpu->prefetch[0] = kept ? J->keep[0] : aicaJitWord(A, next);
		cpu->prefetch[1] = kept ? J->keep[1] : aicaJitWord(A, next + 4);
		return true;
	}
#endif
	J->running = true;
	J->jumped = false;
	J->leave = false;
	uint32_t keep[2] = { 0, 0 };
	bool kept = false;
	uint32_t next = pc;
	for (int i = 0; i < b->count; ++i) {
		const struct Inst* in = &b->inst[i];
		uint32_t a = pc + 4u * (uint32_t) i;
		// (the steps stop at the first instruction that starts at or after the sample's end)
		if (A->armClock >= stop) {
			break;
		}
		cpu->irqMasked = cpu->cpsr & PSR_I;
		cpu->r[15] = a + 8;
		++A->armClock;
		cpu->fetchSeq = true;
		next = a + 4;
		kept = b->stores[i];
		++J->ran;
		if (kept) {
			keep[0] = aicaJitWord(A, a + 4);
			keep[1] = aicaJitWord(A, a + 8);
		}
		if (in->cond == COND_AL || aicaArm_passes(cpu->cpsr, in->cond)) {
			aicaArm_stepExecute(A, in);
			if (J->jumped) {
				break;
			}
		}
		if (J->leave) {
			break;
		}
	}
	J->running = false;
	aicaJitFreeDead(J);
	// (ARM(stepReload) set the pipeline; and an instruction that refetched it for Thumb state or
	// another PC, MSR or an operation into r15 that sets no flags, left it as it is)
	if (J->jumped || cpu->r[15] != next + 4 || (cpu->cpsr & PSR_T)) {
		return true;
	}
	// The pipeline as a step leaves it: the next two instructions, as fetched before a store
	cpu->r[15] = next + 4;
	cpu->prefetch[0] = kept ? keep[0] : aicaJitWord(A, next);
	cpu->prefetch[1] = kept ? keep[1] : aicaJitWord(A, next + 4);
	return true;
}
