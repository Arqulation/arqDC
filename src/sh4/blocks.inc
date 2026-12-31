/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The SH-4 from blocks of instructions decoded once, for a host that gives no memory for code (or with
// the recompiler off). dc.c includes this after dcRun(), whose results it gives: the same registers,
// memory and clocks at every access that can see them.
//
// A block starts at an instruction in RAM or the boot ROM and runs on to a branch (its delay slot with
// it), to an instruction only the exact CPU runs, or to BLOCK_MAX instructions. Each instruction becomes a
// struct BlockOp: the routine that does it, and its operands picked out. Each routine ends by calling the
// next, which the compiler makes a jump, and a block's last goes straight on to the next block when it is
// known and nothing can happen before that one ends.
//
// What makes it exact: a block is entered only when the clock can't reach the CPU's next event inside
// it and no interrupt waits, so nothing has to be looked at between its instructions. While one runs, the
// PC and the clock stay as they were at its start. An instruction that can't be done here (a register of
// the machine's, a misaligned address, a store onto code) leaves the block just before itself with both
// brought up to date, and dcRun() does it; one that may have moved the next event or raised an interrupt
// (the tile accelerator's store queues) leaves it just after.
//
// Blocks are made for privileged or user mode, and for how FPSCR stands (PR, SZ, and whether an FPU exception
// can be taken). With the FPU off (SR.FD) they are blocks of their own, and its instructions dcRun()'s, for the
// exception. One at an address the MMU translates stays in a page, and starts with the fetch from it.
// Anything else is dcRun()'s.

enum {
	BLOCK_MAX = 64,         // instructions
	BLOCK_CLOCKS = 200,     // clocks, about
	BLOCK_OPS = 1 << 20,    // the pool's size, for all the blocks
	BLOCK_COUNT = 1 << 17,
	BLOCK_HASH = 1 << 16,
	BLOCK_PAGE = 12,        // blocks are listed by 4 KB page of RAM
	BLOCK_PAGES = DC_RAM_MAX >> BLOCK_PAGE,
	BLOCK_CODE = 1,         // ramCode[]'s mark
	BLOCK_NOWHERE = 1,      // no block's PC: they're even
};

#if defined(__has_attribute)
#if __has_attribute(musttail)
#define BLOCK_TAIL __attribute__((musttail))
#define BLOCK_CHAINS 1
#endif
#endif
// (a GCC without it makes these calls jumps at -O2 and up, which this file is always built with)
#if !defined(BLOCK_TAIL) && defined(__GNUC__) && !defined(__clang__) && defined(__OPTIMIZE__)
#define BLOCK_TAIL
#define BLOCK_CHAINS 1
#endif
#ifndef BLOCK_TAIL
#define BLOCK_TAIL  // (a block is short enough for its calls to nest, if the compiler doesn't make them jumps)
#define BLOCK_CHAINS 0
#endif

struct Block;
union BlockOp;
// sr is SR, kept in a register while a block runs
typedef void BlockFn(struct DC* dc, const union BlockOp* o, uint8_t* ram, uint32_t sr);

union BlockOp {
	struct {
		BlockFn* run;
		uint32_t imm;
		uint8_t n, m;  // registers, as words from the machine's start (BLOCK_REG())
	};
	struct Block* link[2];  // after a block's last: the blocks it went on to
};

// What is needed only to leave a block at an instruction: how far in it is (for a delay slot, its
// branch), the clocks before it, and the clocks as its access is made
struct BlockNote {
	uint8_t index, before, at;
};

struct Block {
	uint32_t pc;  // (BLOCK_NOWHERE once its code was written over)
	uint32_t at;  // where its code is: the PC, or, where the MMU translates that, the same place in P1
	uint32_t clocks;  // the most it takes
	const union BlockOp* ops;
	uint32_t mode;
	uint32_t first, last;  // the RAM it was made from, as offsets, with the constants it took
	struct Block* hashNext;
	struct Block* pageNext[2];
};

// A loop that waits for an event: a time round that ends with every register and all the RAM as they were when it
// began, so that all the next ones are the same until an event comes. What it depends on: the registers, and what
// the RAM and the boot ROM hold where it reads (its instructions too) or writes, and which interrupt waits: a loop
// may let it in for a part of the way (the mask up around a list, say) and not where it is met again.
enum { BLOCK_WAITS = 256, BLOCK_WAIT_STEPS = 160, BLOCK_WAIT_SEEN = 192 };

struct BlockWait {
	uint32_t clocks;  // of a time round; 0 for none
	uint32_t count;
	uint32_t mmucr;
	uint32_t level;  // the CPU's interruptLevel
	struct SH4Regs regs;
	struct BlockSeen {
		uint32_t address : 29, size : 3;
		uint32_t value;
	} seen[BLOCK_WAIT_SEEN];
};

// The UTLB's entry for a 1 KB page: its address, with bit 0 set and bit 1 in privileged mode
enum { BLOCK_ENTRIES = 256 };
struct BlockEntry {
	uint32_t key, entry;
};

struct Blocks {
	struct BlockEntry entries[BLOCK_ENTRIES];
	struct SH4Tlb seenTlb[64];  // the UTLB they are from, and the ASID and MMUCR.SV
	uint32_t seenSpace;
	struct BlockWait waits[BLOCK_WAITS];  // by PC
	struct BlockWait wait;  // the one being looked at
	bool waitBad;  // it does something else
	uint32_t waitRuns;  // dc->eventRuns when it was last looked for one
	uint64_t waited;  // clocks skipped, all in all
	uint32_t waitFails, waitRest;  // how often in a row none was found, and how many events to let pass now
	bool stepNext;  // the block was left at an instruction for dcRun()
	struct Block** from;  // where the block to go on to is to be noted, or NULL
	uint64_t value;  // what blockReadSlow() read
	uint32_t opCount, blockCount;
	struct Block* hash[BLOCK_HASH];
	struct Block* pages[BLOCK_PAGES];
	bool used[BLOCK_PAGES];  // (whether ramCode[] may have marks there)
	struct Block blocks[BLOCK_COUNT];
	union BlockOp ops[BLOCK_OPS];
	struct BlockNote notes[BLOCK_OPS];
};

#define BLOCK_REG(field) ((uint8_t) (offsetof(struct SH4Regs, field) / 4))
#define W(i) (((uint32_t*) dc)[i])
_Static_assert(offsetof(struct DC, cpu) == 0 && offsetof(struct SH4, regs) == 0, "the registers come first");
_Static_assert(sizeof(struct SH4Regs) / 4 < 256, "a register's place fits a byte");

// ---- Leaving a block

static __attribute__((noinline)) void blockLeaveAt(struct DC* dc, const union BlockOp* o, uint32_t sr) {
	struct Blocks* B = dc->blocks;
	const struct BlockNote* note = &B->notes[o - B->ops];
	dc->cpu.regs.sr = sr;
	dc->cpu.regs.pc += 2u * note->index;
	dc->cpu.cycles += note->before;
	B->from = NULL;
}

// Just before an instruction, for dcRun() to do it
static __attribute__((noinline)) void blockStep(struct DC* dc, const union BlockOp* o, uint8_t* ram, uint32_t sr) {
	(void) ram;
	blockLeaveAt(dc, o, sr);
	dc->blocks->stepNext = true;
}

// Whether an instruction is a branch's slot: its branch comes after it, noted at the same place
static inline bool blockInSlot(struct DC* dc, const union BlockOp* o) {
	const struct BlockNote* note = &dc->blocks->notes[o - dc->blocks->ops];
	return note[1].index == note[0].index;
}

#define OP(name) static void block##name(struct DC* dc, const union BlockOp* o, uint8_t* ram, uint32_t sr)
#define NEXT BLOCK_TAIL return o[1].run(dc, o + 1, ram, sr)
#define STEP BLOCK_TAIL return blockStep(dc, o, ram, sr)
#define RN W(o->n)
#define RM W(o->m)
#define R0 (dc->cpu.regs.r[0])
#define IMM (o->imm)
#define SET_T(c) (sr = (sr & ~1u) | (uint32_t) (c))

// ---- Memory

// Main RAM, aligned: what nearly every access is. At H'80000000-H'BFFFFFFF, and under that too while the MMU
// is off (dc->blockFloor); in user mode never, as what may be reached is looked at first.
#define BLOCK_IN_RAM(a, size) (((a) & (0x5C000000u | ((size) - 1u))) == 0x0C000000u && (a) >= dc->blockFloor)
#define BLOCK_ON_CODE(at, size) (dc->ramCode[(at) >> 2] || ((size) == 8 && dc->ramCode[((at) >> 2) + 1]))

// An address the MMU translates, or lets through to a store queue
static inline bool blockMapped(const struct SH4* S, uint32_t a) {
	return (S->mmucr & SH4_MMUCR_AT) && (a >> 26 == 0x38 || sh4Translated(a));
}

// The UTLB's entry for an address (sh4UtlbPeek()'s), from those found since the TLB last changed
static inline int blockEntry(struct DC* dc, uint32_t a) {
	struct SH4* S = &dc->cpu;
	if (sh4TlbMatches(S, &S->utlb[S->utlbLast & 63], a)) {
		return (int) (S->utlbLast & 63);
	}
	struct BlockEntry* e = &dc->blocks->entries[(a >> 10) % BLOCK_ENTRIES];
	uint32_t const key = (a & 0xFFFFFC00) | (S->regs.sr & SH4_SR_MD ? 3 : 1);
	if (e->key != key) {
		int const i = sh4UtlbPeek(S, a);
		if (i < 0) {
			return i;
		}
		*e = (struct BlockEntry) { key, (uint32_t) i };
	}
	return (int) e->entry;
}

// The entry for a data access at an address of blockMapped()'s, and where it is; -1 when it takes an exception.
// Nothing changes yet: what the access does change (the count in MMUCR) is blockCounted()'s, once it is known to
// be done here.
static inline int blockTranslate(struct DC* dc, uint32_t a, unsigned size, bool write, uint32_t* physical) {
	struct SH4* S = &dc->cpu;
	int const i = sh4DataFaults(S, a, size) ? -1 : blockEntry(dc, a);
	if (i < 0) {
		return -1;
	}
	uint32_t const data = S->utlb[i].data, pr = (data >> 5) & 3, offset = sh4TlbOffset(data);
	bool const allowed = !(S->regs.sr & SH4_SR_MD) ? pr >= 2 && (!write || pr == 3) : !write || (pr & 1);
	*physical = (data & 0x1FFFFC00 & ~offset) | (a & offset);
	return allowed && (!write || (data & SH4_TLB_D)) ? i : -1;
}

// sh4UtlbFind()'s changes, the entry known
static inline void blockCounted(struct SH4* S, int entry) {
	uint32_t const urc = ((S->mmucr >> 10) + 1) & 63, urb = (S->mmucr >> 18) & 63;
	S->mmucr = (S->mmucr & ~0xFC00u) | (urb && urc == urb ? 0 : urc) << 10;
	S->utlbLast = (uint32_t) entry;
}

enum { BLOCK_REFUSED, BLOCK_DONE, BLOCK_DISTURBED };

// An access that may be seen: made at its own clock. BLOCK_DISTURBED when the block has to be left after it.
static inline int blockReadAt(struct DC* dc, const union BlockOp* o, uint32_t a, unsigned size) {
	struct SH4* S = &dc->cpu;
	uint64_t* v = &dc->blocks->value;
	uint64_t const next = S->nextEvent, cycles = S->cycles;
	unsigned const level = S->interruptLevel;
	S->cycles += dc->blocks->notes[o - dc->blocks->ops].at;
	switch (size) {
	case 1: *v = sh4Rd8(S, a); break;
	case 2: *v = sh4Rd16(S, a); break;
	case 4: *v = sh4Rd32(S, a); break;
	default: *v = sh4Rd64(S, a); break;
	}
	S->cycles = cycles;
	return S->nextEvent != next || S->interruptLevel != level ? BLOCK_DISTURBED : BLOCK_DONE;
}

static inline int blockWriteAt(struct DC* dc, const union BlockOp* o, uint32_t a, unsigned size, uint64_t v) {
	struct SH4* S = &dc->cpu;
	uint64_t const next = S->nextEvent, cycles = S->cycles;
	unsigned const level = S->interruptLevel;
	S->cycles += dc->blocks->notes[o - dc->blocks->ops].at;
	switch (size) {
	case 1: sh4Wr8(S, a, (uint32_t) v); break;
	case 2: sh4Wr16(S, a, (uint32_t) v); break;
	case 4: sh4Wr32(S, a, (uint32_t) v); break;
	default: sh4Wr64(S, a, v); break;
	}
	S->cycles = cycles;
	return S->nextEvent != next || S->interruptLevel != level ? BLOCK_DISTURBED : BLOCK_DONE;
}

static inline void blockToQueue(struct SH4* S, uint32_t a, unsigned size, uint64_t v) {
	S->sq[(a >> 5) & 1][(a >> 2) & 7] = (uint32_t) v;
	if (size == 8) {
		S->sq[(a >> 5) & 1][((a >> 2) & 7) + 1] = (uint32_t) (v >> 32);
	}
}

// Those at addresses the MMU translates (functions of their own, or the others are slower)
static __attribute__((noinline)) int blockReadMapped(struct DC* dc, const union BlockOp* o, uint32_t from, unsigned size, bool any) {
	uint32_t a;
	int const entry = from >= 0xE0000000 ? -1 : blockTranslate(dc, from, size, false, &a);
	if (entry < 0 || (a >> 26 != 1 && a >> 26 != 3 && a >= DC_BIOS_SIZE && (!any || a >= 0x1C000000))) {
		return BLOCK_REFUSED;
	}
	blockCounted(&dc->cpu, entry);
	if (a >> 26 == 3) {
		memcpy(&dc->blocks->value, dc->ram + (a & dc->ramMask), size);
		return BLOCK_DONE;
	}
	return blockReadAt(dc, o, a, size);
}

static __attribute__((noinline)) int blockWriteMapped(struct DC* dc, const union BlockOp* o, uint32_t to, unsigned size, uint64_t v) {
	uint32_t a;
	int const entry = blockTranslate(dc, to, size, true, &a);
	if (entry < 0 || (to < 0xE0000000 && a >> 26 != 1 && (a >> 26 != 3 || BLOCK_ON_CODE(a & dc->ramMask, size)))) {
		return BLOCK_REFUSED;
	}
	blockCounted(&dc->cpu, entry);
	if (to >= 0xE0000000) {
		blockToQueue(&dc->cpu, to, size, v);
		return BLOCK_DONE;
	}
	if (a >> 26 == 3) {
		memcpy(dc->ram + (a & dc->ramMask), &v, size);
		return BLOCK_DONE;
	}
	return blockWriteAt(dc, o, a, size, v);
}

// The other reads: the RAM by its other addresses, the video RAM, the boot ROM, the operand cache's RAM and, for
// those with any, the machine's registers
static __attribute__((noinline)) int blockReadSlow(struct DC* dc, const union BlockOp* o, uint32_t a, unsigned size, bool any) {
	struct SH4* S = &dc->cpu;
	uint32_t const p = a & 0x1FFFFFFF;
	bool const known = a < 0xE0000000 && (sh4OcRam(S, a) || p >> 26 == 1 || p >> 26 == 3 || p < DC_BIOS_SIZE);
	if ((!known && (!any || (a >= 0xE0000000 && a < 0xFF000000))) || sh4DataWouldFault(S, a, size, false)) {
		return BLOCK_REFUSED;
	}
	return blockReadAt(dc, o, a, size);
}

// The other writes: the RAM by its other addresses, the store queues, the video RAM, the operand cache's RAM
static __attribute__((noinline)) int blockWriteSlow(struct DC* dc, const union BlockOp* o, uint32_t a, unsigned size, uint64_t v) {
	struct SH4* S = &dc->cpu;
	uint32_t const p = a & 0x1FFFFFFF;
	if (a >= 0xE4000000 || sh4DataWouldFault(S, a, size, true)) {
		return BLOCK_REFUSED;
	}
	if (a >= 0xE0000000) {
		blockToQueue(S, a, size, v);
		return BLOCK_DONE;
	}
	if (!sh4OcRam(S, a) && p >> 26 != 1 && (p >> 26 != 3 || BLOCK_ON_CODE(p & dc->ramMask, size))) {
		return BLOCK_REFUSED;
	}
	return blockWriteAt(dc, o, a, size, v);
}

#define BLOCK_READ(a, size, any) (blockMapped(&dc->cpu, a) ? blockReadMapped : blockReadSlow)(dc, o, a, size, any)
#define BLOCK_WRITE(a, size, v) (blockMapped(&dc->cpu, a) ? blockWriteMapped : blockWriteSlow)(dc, o, a, size, v)

// v is set to what a holds, or the block is left
#define READ(type, size, a, v)                                  \
	do {                                                        \
		uint32_t a_ = (a);                                      \
		if (__builtin_expect(BLOCK_IN_RAM(a_, size), 1)) {      \
			type t_;                                            \
			memcpy(&t_, ram + (a_ & dc->ramMask), sizeof(t_));  \
			v = t_;                                             \
		} else if (BLOCK_READ(a_, size, false)) {               \
			v = (type) dc->blocks->value;                       \
		} else {                                                \
			STEP;                                               \
		}                                                       \
	} while (0)

// The same for a load, which may be from a register of the machine's: LOADED goes on to the next, or out
#define LOAD(type, size, a, v)                                         \
	bool left_ = false;                                                \
	do {                                                               \
		uint32_t a_ = (a);                                             \
		if (__builtin_expect(BLOCK_IN_RAM(a_, size), 1)) {             \
			type t_;                                                   \
			memcpy(&t_, ram + (a_ & dc->ramMask), sizeof(t_));         \
			v = t_;                                                    \
		} else {                                                       \
			int done_ = BLOCK_READ(a_, size, true);                    \
			if (done_ == BLOCK_REFUSED) {                              \
				STEP;                                                  \
			}                                                          \
			v = (type) dc->blocks->value;                              \
			left_ = done_ == BLOCK_DISTURBED && !blockInSlot(dc, o);   \
		}                                                              \
	} while (0)
#define LOADED                          \
	if (left_) {                        \
		blockLeaveAt(dc, o + 1, sr);    \
		return;                         \
	}                                   \
	NEXT

// Stores v at a, or the block is left before the instruction; then what else the instruction does, and on
// to the next or out
#define WRITE(type, size, a, v, also)                                                   \
	do {                                                                                \
		uint32_t a_ = (a), at_ = a_ & dc->ramMask;                                      \
		type v_ = (type) (v);                                                           \
		if (__builtin_expect(BLOCK_IN_RAM(a_, size) && !BLOCK_ON_CODE(at_, size), 1)) { \
			memcpy(ram + at_, &v_, sizeof(v_));                                         \
			also;                                                                       \
			NEXT;                                                                       \
		}                                                                               \
		int done_ = BLOCK_WRITE(a_, size, v_);                                          \
		if (done_ == BLOCK_REFUSED) {                                                   \
			STEP;                                                                       \
		}                                                                               \
		also;                                                                           \
		if (done_ == BLOCK_DISTURBED && !blockInSlot(dc, o)) {                          \
			blockLeaveAt(dc, o + 1, sr);                                                \
			return;                                                                     \
		}                                                                               \
		NEXT;                                                                           \
	} while (0)

OP(LoadB) { uint32_t v; LOAD(int8_t, 1, RM + IMM, v); RN = v; LOADED; }
OP(LoadW) { uint32_t v; LOAD(int16_t, 2, RM + IMM, v); RN = v; LOADED; }
OP(LoadL) { uint32_t v; LOAD(uint32_t, 4, RM + IMM, v); RN = v; LOADED; }
OP(LoadB0) { uint32_t v; LOAD(int8_t, 1, RM + R0, v); RN = v; LOADED; }
OP(LoadW0) { uint32_t v; LOAD(int16_t, 2, RM + R0, v); RN = v; LOADED; }
OP(LoadL0) { uint32_t v; LOAD(uint32_t, 4, RM + R0, v); RN = v; LOADED; }
// (from memory going up; into its own address register, what was read is what stays)
OP(LoadBP) { uint32_t v; LOAD(int8_t, 1, RM, v); RM += 1; RN = v; LOADED; }
OP(LoadWP) { uint32_t v; LOAD(int16_t, 2, RM, v); RM += 2; RN = v; LOADED; }
OP(LoadLP) { uint32_t v; LOAD(uint32_t, 4, RM, v); RM += 4; RN = v; LOADED; }
// (from beside the code, where the MMU translates it)
OP(LoadWAt) { uint32_t v; READ(int16_t, 2, IMM, v); RN = v; NEXT; }
OP(LoadLAt) { uint32_t v; READ(uint32_t, 4, IMM, v); RN = v; NEXT; }
OP(StoreB) { WRITE(uint8_t, 1, RN + IMM, RM, ); }
OP(StoreW) { WRITE(uint16_t, 2, RN + IMM, RM, ); }
OP(StoreL) { WRITE(uint32_t, 4, RN + IMM, RM, ); }
OP(StoreB0) { WRITE(uint8_t, 1, RN + R0, RM, ); }
OP(StoreW0) { WRITE(uint16_t, 2, RN + R0, RM, ); }
OP(StoreL0) { WRITE(uint32_t, 4, RN + R0, RM, ); }
OP(StoreBM) { WRITE(uint8_t, 1, RN - 1, RM, RN -= 1); }
OP(StoreWM) { WRITE(uint16_t, 2, RN - 2, RM, RN -= 2); }
OP(StoreLM) { WRITE(uint32_t, 4, RN - 4, RM, RN -= 4); }
// SR to the stack
OP(StoreSrM) { WRITE(uint32_t, 4, RN - 4, sr, RN -= 4); }
// Pairs, with FPSCR.SZ set
OP(LoadD) { uint64_t v; READ(uint64_t, 8, RM, v); memcpy(&RN, &v, 8); NEXT; }
OP(LoadD0) { uint64_t v; READ(uint64_t, 8, RM + R0, v); memcpy(&RN, &v, 8); NEXT; }
OP(LoadDP) { uint64_t v; READ(uint64_t, 8, RM, v); memcpy(&RN, &v, 8); RM += 8; NEXT; }
static inline uint64_t blockPair(const uint32_t* r) {
	uint64_t v;
	memcpy(&v, r, 8);
	return v;
}
OP(StoreD) { WRITE(uint64_t, 8, RN, blockPair(&RM), ); }
OP(StoreD0) { WRITE(uint64_t, 8, RN + R0, blockPair(&RM), ); }
OP(StoreDM) { WRITE(uint64_t, 8, RN - 8, blockPair(&RM), RN -= 8); }
OP(MoveD) { uint64_t v = blockPair(&RM); memcpy(&RN, &v, 8); NEXT; }

OP(TstM) { uint32_t v; READ(uint8_t, 1, dc->cpu.regs.gbr + R0, v); SET_T((v & IMM) == 0); NEXT; }
// A read-modify-write, in RAM only
#define RMW(a, change)                                   \
	uint32_t a_ = (a), at_ = a_ & dc->ramMask;           \
	if (!BLOCK_IN_RAM(a_, 1) || BLOCK_ON_CODE(at_, 1)) { \
		STEP;                                            \
	}                                                    \
	uint8_t v = ram[at_];                                \
	change;                                              \
	ram[at_] = v;                                        \
	NEXT
OP(AndM) { RMW(dc->cpu.regs.gbr + R0, v &= (uint8_t) IMM); }
OP(OrM) { RMW(dc->cpu.regs.gbr + R0, v |= (uint8_t) IMM); }
OP(XorM) { RMW(dc->cpu.regs.gbr + R0, v ^= (uint8_t) IMM); }
OP(Tas) { RMW(RN, SET_T(v == 0); v |= 0x80); }

// PREF: a store queue sent to the tile accelerator, the video RAM or RAM; with any other address than a
// store queue's it does nothing
OP(Pref) {
	uint32_t a = RN;
	if (a >> 26 != 0x38) {
		NEXT;
	}
	struct SH4* S = &dc->cpu;
	unsigned q = (a >> 5) & 1;
	uint32_t to = (S->qacr[q] & 0x1C) << 24 | (a & 0x03FFFFE0);
	bool const mapped = blockMapped(S, a);
	int entry = 0;
	if (mapped) {
		if ((entry = blockTranslate(dc, a & ~3u, 4, false, &to)) < 0) {
			STEP;
		}
		to &= 0x1FFFFFE0;
	} else if (!(S->regs.sr & SH4_SR_MD) && sh4DataFaults(S, a & ~3u, 4)) {
		STEP;
	}
	uint64_t next = S->nextEvent;
	unsigned level = S->interruptLevel;
	if (to >> 26 == 3) {
		uint64_t code;
		memcpy(&code, dc->ramCode + ((to & dc->ramMask) >> 2), 8);
		if (code) {
			STEP;
		}
	} else if (to >> 26 != 4 && to >> 26 != 1) {
		STEP;
	}
	if (mapped) {
		blockCounted(S, entry);
	}
	uint64_t cycles = S->cycles;
	S->cycles += dc->blocks->notes[o - dc->blocks->ops].at;
	dcSqBurst(dc, to, S->sq[q]);
	S->cycles = cycles;
	if ((S->nextEvent != next || S->interruptLevel != level) && !blockInSlot(dc, o)) {
		blockLeaveAt(dc, o + 1, sr);
		return;
	}
	NEXT;
}

// ---- Moves and arithmetic

OP(Nop) { NEXT; }
OP(Const) { RN = IMM; NEXT; }
OP(Move) { RN = RM; NEXT; }
OP(MovT) { RN = sr & 1; NEXT; }
OP(StcSr) { RN = sr; NEXT; }
OP(SwapB) { uint32_t v = RM; RN = (v & 0xFFFF0000) | (v & 0xFF) << 8 | (v >> 8 & 0xFF); NEXT; }
OP(SwapW) { uint32_t v = RM; RN = v << 16 | v >> 16; NEXT; }
OP(Xtrct) { RN = RM << 16 | RN >> 16; NEXT; }
OP(Add) { RN += RM; NEXT; }
OP(AddI) { RN += IMM; NEXT; }
OP(AddC) { uint32_t a = RN, s = a + RM, r = s + (sr & 1); RN = r; SET_T(s < a || r < s); NEXT; }
OP(AddV) { uint32_t a = RN, b = RM, r = a + b; RN = r; SET_T(((a ^ r) & (b ^ r)) >> 31); NEXT; }
OP(CmpI) { SET_T(R0 == IMM); NEXT; }
OP(CmpEq) { SET_T(RN == RM); NEXT; }
OP(CmpHs) { SET_T(RN >= RM); NEXT; }
OP(CmpGe) { SET_T((int32_t) RN >= (int32_t) RM); NEXT; }
OP(CmpHi) { SET_T(RN > RM); NEXT; }
OP(CmpGt) { SET_T((int32_t) RN > (int32_t) RM); NEXT; }
OP(CmpPz) { SET_T((int32_t) RN >= 0); NEXT; }
OP(CmpPl) { SET_T((int32_t) RN > 0); NEXT; }
OP(CmpStr) { uint32_t x = RN ^ RM; SET_T(((x - 0x01010101u) & ~x & 0x80808080u) != 0); NEXT; }
OP(Div1) {
	bool m = sr & SH4_SR_M, out = RN >> 31, carry;
	uint32_t before = RN << 1 | (sr & 1), r;
	if (((sr & SH4_SR_Q) != 0) == m) {
		r = before - RM;
		carry = r > before;
	} else {
		r = before + RM;
		carry = r < before;
	}
	bool q = out ^ carry ^ m;
	RN = r;
	sr = (sr & ~(uint32_t) (SH4_SR_Q | SH4_SR_T)) | (q ? SH4_SR_Q : 0) | (q == m);
	NEXT;
}
OP(Div0S) {
	bool q = RN >> 31, m = RM >> 31;
	sr = (sr & ~(uint32_t) (SH4_SR_Q | SH4_SR_M | SH4_SR_T)) | (q ? SH4_SR_Q : 0) | (m ? SH4_SR_M : 0) | (q != m);
	NEXT;
}
OP(Dmuls) { uint64_t r = (uint64_t) ((int64_t) (int32_t) RN * (int32_t) RM); dc->cpu.regs.mach = (uint32_t) (r >> 32); dc->cpu.regs.macl = (uint32_t) r; NEXT; }
OP(Dmulu) { uint64_t r = (uint64_t) RN * RM; dc->cpu.regs.mach = (uint32_t) (r >> 32); dc->cpu.regs.macl = (uint32_t) r; NEXT; }
OP(Dt) { uint32_t v = RN - 1; RN = v; SET_T(v == 0); NEXT; }
OP(ExtsB) { RN = (uint32_t) (int8_t) RM; NEXT; }
OP(ExtsW) { RN = (uint32_t) (int16_t) RM; NEXT; }
OP(ExtuB) { RN = RM & 0xFF; NEXT; }
OP(ExtuW) { RN = RM & 0xFFFF; NEXT; }
OP(MulL) { dc->cpu.regs.macl = RN * RM; NEXT; }
OP(MulsW) { dc->cpu.regs.macl = (uint32_t) ((int32_t) (int16_t) RN * (int16_t) RM); NEXT; }
OP(MuluW) { dc->cpu.regs.macl = (RN & 0xFFFF) * (RM & 0xFFFF); NEXT; }
OP(Neg) { RN = 0 - RM; NEXT; }
OP(NegC) { uint32_t t = 0 - RM, r = t - (sr & 1); SET_T(t != 0 || r > t); RN = r; NEXT; }
OP(Sub) { RN -= RM; NEXT; }
OP(SubC) { uint32_t a = RN, b = RM, d = a - b, r = d - (sr & 1); RN = r; SET_T(a < b || d < r); NEXT; }
OP(SubV) { uint32_t a = RN, b = RM, r = a - b; RN = r; SET_T(((a ^ b) & (a ^ r)) >> 31); NEXT; }
OP(And) { RN &= RM; NEXT; }
OP(AndI) { RN &= IMM; NEXT; }
OP(Not) { RN = ~RM; NEXT; }
OP(Or) { RN |= RM; NEXT; }
OP(OrI) { RN |= IMM; NEXT; }
OP(Xor) { RN ^= RM; NEXT; }
OP(XorI) { RN ^= IMM; NEXT; }
OP(Tst) { SET_T((RN & RM) == 0); NEXT; }
OP(TstI) { SET_T((RN & IMM) == 0); NEXT; }
OP(RotL) { uint32_t v = RN; SET_T(v >> 31); RN = v << 1 | v >> 31; NEXT; }
OP(RotR) { uint32_t v = RN; SET_T(v & 1); RN = v >> 1 | v << 31; NEXT; }
OP(RotCL) { uint32_t v = RN, t = sr & 1; SET_T(v >> 31); RN = v << 1 | t; NEXT; }
OP(RotCR) { uint32_t v = RN, t = sr & 1; SET_T(v & 1); RN = v >> 1 | t << 31; NEXT; }
OP(ShAD) {
	int32_t s = (int32_t) RM;
	uint32_t v = RN;
	RN = s >= 0 ? v << (s & 31) : (uint32_t) ((int32_t) v >> (~s & 31) >> 1);
	NEXT;
}
OP(ShLD) {
	int32_t s = (int32_t) RM;
	uint32_t v = RN;
	RN = s >= 0 ? v << (s & 31) : v >> (~s & 31) >> 1;
	NEXT;
}
OP(ShLL) { uint32_t v = RN; SET_T(v >> 31); RN = v << 1; NEXT; }
OP(ShAR) { uint32_t v = RN; SET_T(v & 1); RN = (uint32_t) ((int32_t) v >> 1); NEXT; }
OP(ShLR) { uint32_t v = RN; SET_T(v & 1); RN = v >> 1; NEXT; }
OP(ShLLn) { RN <<= IMM; NEXT; }
OP(ShLRn) { RN >>= IMM; NEXT; }
OP(ClrMac) { dc->cpu.regs.mach = dc->cpu.regs.macl = 0; NEXT; }
OP(SrAnd) { sr &= IMM; NEXT; }
OP(SrOr) { sr |= IMM; NEXT; }

// MAC.L and MAC.W, both operands in RAM
OP(MacL) {
	uint32_t an = RN, am = o->n == o->m ? an + 4 : RM;
	if (!BLOCK_IN_RAM(an, 4) || !BLOCK_IN_RAM(am, 4)) {
		STEP;
	}
	int32_t x, y;
	memcpy(&x, ram + (an & dc->ramMask), 4);
	memcpy(&y, ram + (am & dc->ramMask), 4);
	RN = an + 4;
	RM = am + 4;
	int64_t p = (int64_t) x * y;
	struct SH4Regs* r = &dc->cpu.regs;
	if (sr & SH4_SR_S) {
		int64_t mac = (int64_t) ((uint64_t) (int16_t) r->mach << 32 | r->macl) + p;
		if (mac < -(INT64_C(1) << 47)) {
			mac = -(INT64_C(1) << 47);
		} else if (mac > (INT64_C(1) << 47) - 1) {
			mac = (INT64_C(1) << 47) - 1;
		}
		r->mach = (r->mach & 0xFFFF0000) | ((uint32_t) ((uint64_t) mac >> 32) & 0xFFFF);
		r->macl = (uint32_t) mac;
	} else {
		uint64_t mac = ((uint64_t) r->mach << 32 | r->macl) + (uint64_t) p;
		r->mach = (uint32_t) (mac >> 32);
		r->macl = (uint32_t) mac;
	}
	NEXT;
}
OP(MacW) {
	uint32_t an = RN, am = o->n == o->m ? an + 2 : RM;
	if ((sr & SH4_SR_S) || !BLOCK_IN_RAM(an, 2) || !BLOCK_IN_RAM(am, 2)) {
		STEP;
	}
	int16_t x, y;
	memcpy(&x, ram + (an & dc->ramMask), 2);
	memcpy(&y, ram + (am & dc->ramMask), 2);
	RN = an + 2;
	RM = am + 2;
	struct SH4Regs* r = &dc->cpu.regs;
	uint64_t mac = ((uint64_t) r->mach << 32 | r->macl) + (uint64_t) (int64_t) ((int32_t) x * y);
	r->mach = (uint32_t) (mac >> 32);
	r->macl = (uint32_t) mac;
	NEXT;
}

// ---- Floating point. Balanced float's arithmetic (dc->leanFloat, FPSCR.PR clear) has routines of its
// own; the rest is sh4FpuOp()'s, which takes no exception in the modes these are used in.

#define F(i) sh4F(W(i))
OP(LeanAdd) { RN = sh4FBits(F(o->n) + F(o->m)); NEXT; }
OP(LeanSub) { RN = sh4FBits(F(o->n) - F(o->m)); NEXT; }
OP(LeanMul) { RN = sh4FBits(F(o->n) * F(o->m)); NEXT; }
OP(LeanDiv) { RN = sh4FBits(F(o->n) / F(o->m)); NEXT; }
OP(LeanMac) { RN = sh4FBits(sh4F(dc->cpu.regs.fr[0]) * F(o->m) + F(o->n)); NEXT; }
OP(LeanSqrt) { RN = sh4FBits(sqrtf(F(o->n))); NEXT; }
OP(LeanSrra) { RN = sh4FBits(1.0f / sqrtf(F(o->n))); NEXT; }
OP(LeanIpr) { W(o->n + 3) = sh4LeanFipr(&W(o->m), &W(o->n)); NEXT; }
OP(LeanTrv) { sh4LeanFtrv(&RN, dc->cpu.regs.xf); NEXT; }

#define FPU_OP(name)                                                                 \
	OP(name) {                                                                       \
		struct SH4* S = &dc->cpu;                                                    \
		uint64_t cycles = S->cycles;                                                 \
		S->regs.sr = sr;                                                             \
		sh4FpuOp(S, IMM, SH4_OP_##name);                                             \
		sr = S->regs.sr;                                                             \
		S->cycles = cycles; /* (what double precision adds is in the block's own) */ \
		NEXT;                                                                        \
	}
FPU_OP(FADD)
FPU_OP(FSUB)
FPU_OP(FMUL)
FPU_OP(FDIV)
FPU_OP(FMAC)
FPU_OP(FSQRT)
FPU_OP(FSRRA)
FPU_OP(FIPR)
FPU_OP(FTRV)
FPU_OP(FCMPEQ)
FPU_OP(FCMPGT)
FPU_OP(FLOAT)
FPU_OP(FTRC)
FPU_OP(FCNVSD)
FPU_OP(FCNVDS)
FPU_OP(FSCA)

OP(FrChg) { sh4SetFPSCR(&dc->cpu, dc->cpu.regs.fpscr ^ SH4_FPSCR_FR); NEXT; }
OP(FsChg) { dc->cpu.regs.fpscr ^= SH4_FPSCR_SZ; NEXT; }
OP(LdsFpscr) { sh4SetFPSCR(&dc->cpu, RN); NEXT; }
OP(LdsMFpscr) { uint32_t v; READ(uint32_t, 4, RM, v); RM += 4; sh4SetFPSCR(&dc->cpu, v); NEXT; }

OP(LdcSr) {
	uint32_t const v = RN;
	dc->cpu.regs.sr = sr;
	sh4SetSR(&dc->cpu, v);
	sr = dc->cpu.regs.sr;
	NEXT;
}

// The first of a block at an address the MMU translates: the fetch, through the ITLB (filled from the UTLB when it
// hasn't the page), while the page is where it was (imm) when the block was made
OP(Fetch) {
	struct SH4* S = &dc->cpu;
	uint32_t const pc = S->regs.pc;
	const struct SH4Tlb* e = NULL;
	unsigned i = 0;
	while (i < 4 && !sh4TlbMatches(S, &S->itlb[i], pc)) {
		++i;
	}
	if (i < 4) {
		e = &S->itlb[i];
	} else {
		int const entry = blockEntry(dc, pc);
		e = entry < 0 ? NULL : &S->utlb[entry];
	}
	uint32_t const data = e ? e->data : 0, offset = sh4TlbOffset(data);
	if (e && ((sr & SH4_SR_MD) || (data & 0x40)) && ((data & 0x1FFFFC00 & ~offset) | (pc & offset)) == IMM) {
		if (i < 4) {
			sh4ItlbUsed(S, i);
		} else {
			uint32_t at;
			sh4ItlbAccess(S, pc, pc, &at);  // (it can't fail)
		}
		NEXT;
	}
	(void) ram;
	blockLeaveAt(dc, o, sr);
}

// ---- A block's end

// Whether SR lets in the interrupt that waits (sh4Interrupt()'s test, the CPU not asleep)
static inline bool blockTakes(unsigned level, uint32_t sr) {
	return level && !(sr & SH4_SR_BL) && (level > ((sr >> 4) & 15) || level >= 16);
}

// Out of the block, for the run loop to find the one at the PC. The link it is noted in is the first when the
// PC is where the branch goes (imm), and the second otherwise.
static __attribute__((noinline)) void blockOut(struct DC* dc, const union BlockOp* o, uint8_t* ram, uint32_t sr) {
	(void) ram;
	dc->cpu.regs.sr = sr;
	dc->blocks->from = (struct Block**) &o[1].link[dc->cpu.regs.pc != o->imm];
}

// On to target, the clock moved on by the block's: straight into the block there when it is known and ends
// before anything happens
#define GO(target, clocks_, which)                                                                                \
	do {                                                                                                          \
		const struct Block* b_ = o[1].link[which];                                                                \
		uint32_t pc_ = (target);                                                                                  \
		uint64_t now_ = dc->cpu.cycles + (clocks_);                                                               \
		dc->cpu.regs.pc = pc_;                                                                                    \
		dc->cpu.cycles = now_;                                                                                    \
		if (BLOCK_CHAINS && b_ && b_->pc == pc_ && now_ + b_->clocks < dc->cpu.nextEvent && !blockTakes(dc->cpu.interruptLevel, sr)) { \
			BLOCK_TAIL return b_->ops->run(dc, b_->ops, ram, sr);                                                 \
		}                                                                                                         \
		BLOCK_TAIL return blockOut(dc, o, ram, sr);                                                               \
	} while (0)
// Past the block: m instructions on from its start
#define PAST (dc->cpu.regs.pc + 2u * o->m)

// In these, imm is where the branch goes and n the block's clocks
OP(EndBf) {
	if (sr & 1) {
		GO(PAST, o->n, 1);
	}
	GO(IMM, o->n + 1u, 0);
}
OP(EndBt) {
	if (!(sr & 1)) {
		GO(PAST, o->n, 1);
	}
	GO(IMM, o->n + 1u, 0);
}
OP(EndBfs) {
	if (sr & 1) {
		GO(PAST, o->n, 1);
	}
	GO(IMM, o->n, 0);
}
OP(EndBts) {
	if (!(sr & 1)) {
		GO(PAST, o->n, 1);
	}
	GO(IMM, o->n, 0);
}
OP(EndGo) { GO(IMM, o->n, 0); }
OP(EndCall) { dc->cpu.regs.pr = PAST; GO(IMM, o->n, 0); }
// To a register's address: m the register; for a call, imm the PR it leaves
OP(EndTo) { GO(RM, o->n, 1); }
OP(EndCallTo) { uint32_t to = RM; dc->cpu.regs.pr = IMM; GO(to, o->n, 1); }
// The same with the target taken before the slot, which may change what it is worked out from
OP(LatchTo) { dc->jitTarget = RM + IMM; NEXT; }
OP(LatchBf) { dc->jitTarget = sr & 1 ? PAST : IMM; NEXT; }
OP(LatchBt) { dc->jitTarget = sr & 1 ? IMM : PAST; NEXT; }
OP(EndLatched) { GO(dc->jitTarget, o->n, 1); }
OP(EndCallLatched) { dc->cpu.regs.pr = IMM; GO(dc->jitTarget, o->n, 1); }
// FPSCR was written: the run loop looks at the mode again
OP(EndMode) {
	(void) ram;
	dc->cpu.regs.pc = IMM;
	dc->cpu.cycles += o->n;
	dc->cpu.regs.sr = sr;
	dc->blocks->from = NULL;
}
// SR was written: straight on when the blocks there are for how it stands (m: with the FPU off)
OP(EndSr) {
	if ((sr & SH4_SR_MD) && !(sr & SH4_SR_FD) == !o->m) {
		GO(IMM, o->n, 0);
	}
	BLOCK_TAIL return blockEndMode(dc, o, ram, sr);
}

// ---- Decoding

// No FPU exception can be taken; the MMU is on (so a block for H'00000000 up isn't gone on to then); with
// SH4_FPSCR_PR and SH4_FPSCR_SZ
enum { BLOCK_MODE_PLAIN = 1, BLOCK_MODE_MMU = 2, BLOCK_MODE_NO_FPU = 4, BLOCK_MODE_USER = 8 };

static inline uint32_t blockMode(const struct SH4* S) {
	uint32_t const fpscr = S->regs.fpscr, enables = 0x1Fu << SH4_FPSCR_ENABLE_SHIFT;
	return (S->mmucr & SH4_MMUCR_AT ? BLOCK_MODE_MMU : 0) | (S->regs.sr & SH4_SR_FD ? BLOCK_MODE_NO_FPU : 0) | (S->regs.sr & SH4_SR_MD ? 0 : BLOCK_MODE_USER) | (fpscr & (SH4_FPSCR_PR | SH4_FPSCR_SZ)) | ((fpscr & (enables | SH4_FPSCR_DN)) == SH4_FPSCR_DN ? BLOCK_MODE_PLAIN : 0);
}

struct BlockMaker {
	struct DC* dc;
	union BlockOp* o;
	struct BlockNote* note;
	uint32_t mode;
	uint32_t pc;  // of the block
	unsigned index, clocks, at;  // the instruction being decoded, as its BlockNote will have them
	uint32_t last;  // the highest RAM offset taken
	bool inRam;
	bool mapped;  // the MMU translates its address
};

static void blockPut(struct BlockMaker* K, BlockFn* run, unsigned n, unsigned m, uint32_t imm) {
	*K->o++ = (union BlockOp) { { .run = run, .imm = imm, .n = (uint8_t) n, .m = (uint8_t) m } };
	*K->note++ = (struct BlockNote) { (uint8_t) K->index, (uint8_t) K->clocks, (uint8_t) K->at };
}

// Where in the machine's memory the code at a PC is, or NULL
static const uint8_t* blockCode(const struct DC* dc, uint32_t pc, uint32_t* ramAt) {
	uint32_t a = pc & 0x1FFFFFFF;
	*ramAt = ~0u;
	if (pc >= 0xE0000000 || (pc & 1)) {
		return NULL;
	}
	if (a >> 26 == 3) {
		*ramAt = a & dc->ramMask;
		return dc->ram + *ramAt;
	}
	return a < DC_BIOS_SIZE ? dc->bios + a : NULL;
}

// Whether an instruction in a slot leaves T alone (these do; any other is taken not to)
static bool blockKeepsT(unsigned id) {
	return (id >= SH4_OP_MOVI && id <= SH4_OP_XTRCT) || id == SH4_OP_ADD || id == SH4_OP_ADDI || id == SH4_OP_SUB || id == SH4_OP_NEG
		|| (id >= SH4_OP_EXTSB && id <= SH4_OP_EXTUW) || id == SH4_OP_AND || id == SH4_OP_ANDI || id == SH4_OP_OR || id == SH4_OP_ORI
		|| id == SH4_OP_XOR || id == SH4_OP_XORI || id == SH4_OP_NOT || id == SH4_OP_SHAD || id == SH4_OP_SHLD
		|| (id >= SH4_OP_SHLL2 && id <= SH4_OP_SHLR16) || id == SH4_OP_NOP || id == SH4_OP_PREF || id == SH4_OP_MULL
		|| (id >= SH4_OP_FLDI0 && id <= SH4_OP_FDIV) || id == SH4_OP_FMAC || id == SH4_OP_FLOAT || id == SH4_OP_FTRC;
}

static bool blockUsesPr(unsigned id) {
	return id == SH4_OP_LDSPR || id == SH4_OP_LDSMPR || id == SH4_OP_STSPR || id == SH4_OP_STSMPR;
}

// Turns one instruction that isn't a branch into its routine; false when it is dcRun()'s to do. *extra:
// clocks beyond the table's.
static bool blockDecode(struct BlockMaker* K, uint32_t pc, uint32_t op, unsigned id, bool slot, unsigned* extra) {
	struct DC* dc = K->dc;
	unsigned const n = (op >> 8) & 15, m = (op >> 4) & 15;
	uint32_t const simm = (uint32_t) (int32_t) (int8_t) op, uimm = op & 0xFF;
	unsigned const fr = BLOCK_REG(fr), xf = BLOCK_REG(xf), gbr = BLOCK_REG(gbr);
	// FMOV's registers with SZ set: a pair of either bank
	unsigned const pn = (n & 1 ? xf : fr) + (n & 14), pm = (m & 1 ? xf : fr) + (m & 14);
	bool const pr = K->mode & SH4_FPSCR_PR, sz = K->mode & SH4_FPSCR_SZ, lean = dc->leanFloat && !pr;
	*extra = 0;
	if (((K->mode & BLOCK_MODE_NO_FPU) && (sh4OpInfo[id].flags & SH4_F_FPU)) || ((K->mode & BLOCK_MODE_USER) && (sh4OpInfo[id].flags & SH4_F_PRIV))) {
		return false;
	}
	if (id == SH4_OP_ILLEGAL || (slot && (sh4OpInfo[id].flags & (SH4_F_DELAYED | SH4_F_JUMP | SH4_F_PCREL)))) {
		return false;
	}
#define PUT(run, n, m, imm) blockPut(K, block##run, n, m, imm); return true
	switch (id) {
	case SH4_OP_MOVI: PUT(Const, n, 0, simm);
	case SH4_OP_MOVWPC:
	case SH4_OP_MOVLPC: {
		// a constant beside the code: taken now, and the block goes if it is written over
		bool wide = id == SH4_OP_MOVLPC;
		if (K->mapped) {  // (read each time: that moves the MMU's counter on)
			blockPut(K, wide ? blockLoadLAt : blockLoadWAt, n, 0, wide ? ((pc + 4) & ~3u) + (uimm << 2) : pc + 4 + (uimm << 1));
			return true;
		}
		uint32_t a = wide ? ((pc + 4) & ~3u) + (uimm << 2) : pc + 4 + (uimm << 1), at, v;
		const uint8_t* p = blockCode(dc, a, &at);
		if (!p) {
			return false;
		}
		if (K->inRam) {
			if (at == ~0u || at < (K->pc & dc->ramMask)) {
				return false;  // (round the end of RAM)
			}
			K->last = at > K->last ? at : K->last;
			dc->ramCode[at >> 2] = BLOCK_CODE;
			dc->blocks->used[at >> BLOCK_PAGE] = true;
		}
		if (wide) {
			memcpy(&v, p, 4);
		} else {
			int16_t half;
			memcpy(&half, p, 2);
			v = (uint32_t) half;
		}
		PUT(Const, n, 0, v);
	}
	case SH4_OP_MOVA: PUT(Const, 0, 0, ((pc + 4) & ~3u) + (uimm << 2));
	case SH4_OP_MOV: PUT(Move, n, m, 0);
	case SH4_OP_MOVBS: PUT(StoreB, n, m, 0);
	case SH4_OP_MOVWS: PUT(StoreW, n, m, 0);
	case SH4_OP_MOVLS: PUT(StoreL, n, m, 0);
	case SH4_OP_MOVBL: PUT(LoadB, n, m, 0);
	case SH4_OP_MOVWL: PUT(LoadW, n, m, 0);
	case SH4_OP_MOVLL: PUT(LoadL, n, m, 0);
	case SH4_OP_MOVBM: PUT(StoreBM, n, m, 0);
	case SH4_OP_MOVWM: PUT(StoreWM, n, m, 0);
	case SH4_OP_MOVLM: PUT(StoreLM, n, m, 0);
	case SH4_OP_MOVBP: PUT(LoadBP, n, m, 0);
	case SH4_OP_MOVWP: PUT(LoadWP, n, m, 0);
	case SH4_OP_MOVLP: PUT(LoadLP, n, m, 0);
	case SH4_OP_MOVBS4: PUT(StoreB, m, 0, op & 15);
	case SH4_OP_MOVWS4: PUT(StoreW, m, 0, (op & 15) << 1);
	case SH4_OP_MOVLS4: PUT(StoreL, n, m, (op & 15) << 2);
	case SH4_OP_MOVBL4: PUT(LoadB, 0, m, op & 15);
	case SH4_OP_MOVWL4: PUT(LoadW, 0, m, (op & 15) << 1);
	case SH4_OP_MOVLL4: PUT(LoadL, n, m, (op & 15) << 2);
	case SH4_OP_MOVBS0: PUT(StoreB0, n, m, 0);
	case SH4_OP_MOVWS0: PUT(StoreW0, n, m, 0);
	case SH4_OP_MOVLS0: PUT(StoreL0, n, m, 0);
	case SH4_OP_MOVBL0: PUT(LoadB0, n, m, 0);
	case SH4_OP_MOVWL0: PUT(LoadW0, n, m, 0);
	case SH4_OP_MOVLL0: PUT(LoadL0, n, m, 0);
	case SH4_OP_MOVBSG: PUT(StoreB, gbr, 0, uimm);
	case SH4_OP_MOVWSG: PUT(StoreW, gbr, 0, uimm << 1);
	case SH4_OP_MOVLSG: PUT(StoreL, gbr, 0, uimm << 2);
	case SH4_OP_MOVBLG: PUT(LoadB, 0, gbr, uimm);
	case SH4_OP_MOVWLG: PUT(LoadW, 0, gbr, uimm << 1);
	case SH4_OP_MOVLLG: PUT(LoadL, 0, gbr, uimm << 2);
	case SH4_OP_MOVT: PUT(MovT, n, 0, 0);
	case SH4_OP_SWAPB: PUT(SwapB, n, m, 0);
	case SH4_OP_SWAPW: PUT(SwapW, n, m, 0);
	case SH4_OP_XTRCT: PUT(Xtrct, n, m, 0);
	case SH4_OP_ADD: PUT(Add, n, m, 0);
	case SH4_OP_ADDI: PUT(AddI, n, 0, simm);
	case SH4_OP_ADDC: PUT(AddC, n, m, 0);
	case SH4_OP_ADDV: PUT(AddV, n, m, 0);
	case SH4_OP_CMPIM: PUT(CmpI, 0, 0, simm);
	case SH4_OP_CMPEQ: PUT(CmpEq, n, m, 0);
	case SH4_OP_CMPHS: PUT(CmpHs, n, m, 0);
	case SH4_OP_CMPGE: PUT(CmpGe, n, m, 0);
	case SH4_OP_CMPHI: PUT(CmpHi, n, m, 0);
	case SH4_OP_CMPGT: PUT(CmpGt, n, m, 0);
	case SH4_OP_CMPPZ: PUT(CmpPz, n, 0, 0);
	case SH4_OP_CMPPL: PUT(CmpPl, n, 0, 0);
	case SH4_OP_CMPSTR: PUT(CmpStr, n, m, 0);
	case SH4_OP_DIV1: PUT(Div1, n, m, 0);
	case SH4_OP_DIV0S: PUT(Div0S, n, m, 0);
	case SH4_OP_DIV0U: PUT(SrAnd, 0, 0, ~(uint32_t) (SH4_SR_Q | SH4_SR_M | SH4_SR_T));
	case SH4_OP_DMULS: PUT(Dmuls, n, m, 0);
	case SH4_OP_DMULU: PUT(Dmulu, n, m, 0);
	case SH4_OP_DT: PUT(Dt, n, 0, 0);
	case SH4_OP_EXTSB: PUT(ExtsB, n, m, 0);
	case SH4_OP_EXTSW: PUT(ExtsW, n, m, 0);
	case SH4_OP_EXTUB: PUT(ExtuB, n, m, 0);
	case SH4_OP_EXTUW: PUT(ExtuW, n, m, 0);
	case SH4_OP_MACL: PUT(MacL, n, m, 0);
	case SH4_OP_MACW: PUT(MacW, n, m, 0);
	case SH4_OP_MULL: PUT(MulL, n, m, 0);
	case SH4_OP_MULSW: PUT(MulsW, n, m, 0);
	case SH4_OP_MULUW: PUT(MuluW, n, m, 0);
	case SH4_OP_NEG: PUT(Neg, n, m, 0);
	case SH4_OP_NEGC: PUT(NegC, n, m, 0);
	case SH4_OP_SUB: PUT(Sub, n, m, 0);
	case SH4_OP_SUBC: PUT(SubC, n, m, 0);
	case SH4_OP_SUBV: PUT(SubV, n, m, 0);
	case SH4_OP_AND: PUT(And, n, m, 0);
	case SH4_OP_ANDI: PUT(AndI, 0, 0, uimm);
	case SH4_OP_ANDM: PUT(AndM, 0, 0, uimm);
	case SH4_OP_NOT: PUT(Not, n, m, 0);
	case SH4_OP_OR: PUT(Or, n, m, 0);
	case SH4_OP_ORI: PUT(OrI, 0, 0, uimm);
	case SH4_OP_ORM: PUT(OrM, 0, 0, uimm);
	case SH4_OP_TAS: PUT(Tas, n, 0, 0);
	case SH4_OP_TST: PUT(Tst, n, m, 0);
	case SH4_OP_TSTI: PUT(TstI, 0, 0, uimm);
	case SH4_OP_TSTM: PUT(TstM, 0, 0, uimm);
	case SH4_OP_XOR: PUT(Xor, n, m, 0);
	case SH4_OP_XORI: PUT(XorI, 0, 0, uimm);
	case SH4_OP_XORM: PUT(XorM, 0, 0, uimm);
	case SH4_OP_ROTL: PUT(RotL, n, 0, 0);
	case SH4_OP_ROTR: PUT(RotR, n, 0, 0);
	case SH4_OP_ROTCL: PUT(RotCL, n, 0, 0);
	case SH4_OP_ROTCR: PUT(RotCR, n, 0, 0);
	case SH4_OP_SHAD: PUT(ShAD, n, m, 0);
	case SH4_OP_SHLD: PUT(ShLD, n, m, 0);
	case SH4_OP_SHAL:
	case SH4_OP_SHLL: PUT(ShLL, n, 0, 0);
	case SH4_OP_SHAR: PUT(ShAR, n, 0, 0);
	case SH4_OP_SHLR: PUT(ShLR, n, 0, 0);
	case SH4_OP_SHLL2: PUT(ShLLn, n, 0, 2);
	case SH4_OP_SHLR2: PUT(ShLRn, n, 0, 2);
	case SH4_OP_SHLL8: PUT(ShLLn, n, 0, 8);
	case SH4_OP_SHLR8: PUT(ShLRn, n, 0, 8);
	case SH4_OP_SHLL16: PUT(ShLLn, n, 0, 16);
	case SH4_OP_SHLR16: PUT(ShLRn, n, 0, 16);
	case SH4_OP_CLRMAC: PUT(ClrMac, 0, 0, 0);
	case SH4_OP_CLRS: PUT(SrAnd, 0, 0, ~(uint32_t) SH4_SR_S);
	case SH4_OP_CLRT: PUT(SrAnd, 0, 0, ~(uint32_t) SH4_SR_T);
	case SH4_OP_SETS: PUT(SrOr, 0, 0, SH4_SR_S);
	case SH4_OP_SETT: PUT(SrOr, 0, 0, SH4_SR_T);
	case SH4_OP_NOP:
	case SH4_OP_OCBI:
	case SH4_OP_OCBP:
	case SH4_OP_OCBWB: PUT(Nop, 0, 0, 0);
	case SH4_OP_PREF: PUT(Pref, n, 0, 0);
	case SH4_OP_MOVCAL: PUT(StoreL, n, 0, 0);
	// The control and system registers are registers like the others
	case SH4_OP_LDCGBR: PUT(Move, gbr, n, 0);
	case SH4_OP_LDCVBR: PUT(Move, BLOCK_REG(vbr), n, 0);
	case SH4_OP_LDCSSR: PUT(Move, BLOCK_REG(ssr), n, 0);
	case SH4_OP_LDCSPC: PUT(Move, BLOCK_REG(spc), n, 0);
	case SH4_OP_LDCDBR: PUT(Move, BLOCK_REG(dbr), n, 0);
	case SH4_OP_LDCBANK: PUT(Move, BLOCK_REG(rbank) + (m & 7), n, 0);
	case SH4_OP_LDSMACH: PUT(Move, BLOCK_REG(mach), n, 0);
	case SH4_OP_LDSMACL: PUT(Move, BLOCK_REG(macl), n, 0);
	case SH4_OP_LDSPR: PUT(Move, BLOCK_REG(pr), n, 0);
	case SH4_OP_LDSFPUL: PUT(Move, BLOCK_REG(fpul), n, 0);
	case SH4_OP_LDCMGBR: PUT(LoadLP, gbr, n, 0);
	case SH4_OP_LDCMVBR: PUT(LoadLP, BLOCK_REG(vbr), n, 0);
	case SH4_OP_LDCMSSR: PUT(LoadLP, BLOCK_REG(ssr), n, 0);
	case SH4_OP_LDCMSPC: PUT(LoadLP, BLOCK_REG(spc), n, 0);
	case SH4_OP_LDCMDBR: PUT(LoadLP, BLOCK_REG(dbr), n, 0);
	case SH4_OP_LDCMBANK: PUT(LoadLP, BLOCK_REG(rbank) + (m & 7), n, 0);
	case SH4_OP_LDSMMACH: PUT(LoadLP, BLOCK_REG(mach), n, 0);
	case SH4_OP_LDSMMACL: PUT(LoadLP, BLOCK_REG(macl), n, 0);
	case SH4_OP_LDSMPR: PUT(LoadLP, BLOCK_REG(pr), n, 0);
	case SH4_OP_LDSMFPUL: PUT(LoadLP, BLOCK_REG(fpul), n, 0);
	case SH4_OP_STCSR: PUT(StcSr, n, 0, 0);
	case SH4_OP_STCGBR: PUT(Move, n, gbr, 0);
	case SH4_OP_STCVBR: PUT(Move, n, BLOCK_REG(vbr), 0);
	case SH4_OP_STCSSR: PUT(Move, n, BLOCK_REG(ssr), 0);
	case SH4_OP_STCSPC: PUT(Move, n, BLOCK_REG(spc), 0);
	case SH4_OP_STCSGR: PUT(Move, n, BLOCK_REG(sgr), 0);
	case SH4_OP_STCDBR: PUT(Move, n, BLOCK_REG(dbr), 0);
	case SH4_OP_STCBANK: PUT(Move, n, BLOCK_REG(rbank) + (m & 7), 0);
	case SH4_OP_STSMACH: PUT(Move, n, BLOCK_REG(mach), 0);
	case SH4_OP_STSMACL: PUT(Move, n, BLOCK_REG(macl), 0);
	case SH4_OP_STSPR: PUT(Move, n, BLOCK_REG(pr), 0);
	case SH4_OP_STSFPSCR: PUT(Move, n, BLOCK_REG(fpscr), 0);
	case SH4_OP_STSFPUL: PUT(Move, n, BLOCK_REG(fpul), 0);
	case SH4_OP_STCMSR: PUT(StoreSrM, n, 0, 0);
	case SH4_OP_STCMGBR: PUT(StoreLM, n, gbr, 0);
	case SH4_OP_STCMVBR: PUT(StoreLM, n, BLOCK_REG(vbr), 0);
	case SH4_OP_STCMSSR: PUT(StoreLM, n, BLOCK_REG(ssr), 0);
	case SH4_OP_STCMSPC: PUT(StoreLM, n, BLOCK_REG(spc), 0);
	case SH4_OP_STCMSGR: PUT(StoreLM, n, BLOCK_REG(sgr), 0);
	case SH4_OP_STCMDBR: PUT(StoreLM, n, BLOCK_REG(dbr), 0);
	case SH4_OP_STCMBANK: PUT(StoreLM, n, BLOCK_REG(rbank) + (m & 7), 0);
	case SH4_OP_STSMMACH: PUT(StoreLM, n, BLOCK_REG(mach), 0);
	case SH4_OP_STSMMACL: PUT(StoreLM, n, BLOCK_REG(macl), 0);
	case SH4_OP_STSMPR: PUT(StoreLM, n, BLOCK_REG(pr), 0);
	case SH4_OP_STSMFPSCR: PUT(StoreLM, n, BLOCK_REG(fpscr), 0);
	case SH4_OP_STSMFPUL: PUT(StoreLM, n, BLOCK_REG(fpul), 0);
	// The FPU's moves
	case SH4_OP_FLDI0: PUT(Const, fr + n, 0, 0);
	case SH4_OP_FLDI1: PUT(Const, fr + n, 0, 0x3F800000);
	case SH4_OP_FLDS: PUT(Move, BLOCK_REG(fpul), fr + n, 0);
	case SH4_OP_FSTS: PUT(Move, fr + n, BLOCK_REG(fpul), 0);
	case SH4_OP_FMOV:
		if (sz) {
			PUT(MoveD, pn, pm, 0);
		}
		PUT(Move, fr + n, fr + m, 0);
	case SH4_OP_FMOVLD:
		if (sz) {
			PUT(LoadD, pn, m, 0);
		}
		PUT(LoadL, fr + n, m, 0);
	case SH4_OP_FMOVLD0:
		if (sz) {
			PUT(LoadD0, pn, m, 0);
		}
		PUT(LoadL0, fr + n, m, 0);
	case SH4_OP_FMOVLDP:
		if (sz) {
			PUT(LoadDP, pn, m, 0);
		}
		PUT(LoadLP, fr + n, m, 0);
	case SH4_OP_FMOVST:
		if (sz) {
			PUT(StoreD, n, pm, 0);
		}
		PUT(StoreL, n, fr + m, 0);
	case SH4_OP_FMOVST0:
		if (sz) {
			PUT(StoreD0, n, pm, 0);
		}
		PUT(StoreL0, n, fr + m, 0);
	case SH4_OP_FMOVSTM:
		if (sz) {
			PUT(StoreDM, n, pm, 0);
		}
		PUT(StoreLM, n, fr + m, 0);
	case SH4_OP_FABS: PUT(AndI, fr + n, 0, 0x7FFFFFFF);
	case SH4_OP_FNEG: PUT(XorI, fr + n, 0, 0x80000000);
	case SH4_OP_FRCHG: PUT(FrChg, 0, 0, 0);
	case SH4_OP_FSCHG:
		if (slot) {
			return false;
		}
		K->mode ^= SH4_FPSCR_SZ;
		PUT(FsChg, 0, 0, 0);
	default: break;
	}
	// The FPU's arithmetic, while it can't take an exception. (Anything else left is dcRun()'s: LDC to SR,
	// TRAPA, SLEEP, LDTLB.)
	if (!(K->mode & BLOCK_MODE_PLAIN)) {
		return false;
	}
	switch (id) {
	case SH4_OP_FADD:
		if (lean) {
			PUT(LeanAdd, fr + n, fr + m, 0);
		}
		*extra = pr ? 5 : 0;
		PUT(FADD, 0, 0, op);
	case SH4_OP_FSUB:
		if (lean) {
			PUT(LeanSub, fr + n, fr + m, 0);
		}
		*extra = pr ? 5 : 0;
		PUT(FSUB, 0, 0, op);
	case SH4_OP_FMUL:
		if (lean) {
			PUT(LeanMul, fr + n, fr + m, 0);
		}
		*extra = pr ? 5 : 0;
		PUT(FMUL, 0, 0, op);
	case SH4_OP_FDIV:
		if (lean) {
			PUT(LeanDiv, fr + n, fr + m, 0);
		}
		*extra = pr ? 13 : 0;
		PUT(FDIV, 0, 0, op);
	case SH4_OP_FSQRT:
		if (lean) {
			PUT(LeanSqrt, fr + n, 0, 0);
		}
		*extra = pr ? 13 : 0;
		PUT(FSQRT, 0, 0, op);
	case SH4_OP_FMAC:
		if (lean) {
			PUT(LeanMac, fr + n, fr + m, 0);
		}
		PUT(FMAC, 0, 0, op);
	case SH4_OP_FSRRA:
		if (lean) {
			PUT(LeanSrra, fr + n, 0, 0);
		}
		PUT(FSRRA, 0, 0, op);
	case SH4_OP_FIPR:
		if (lean) {
			PUT(LeanIpr, fr + (n & 12), fr + ((n & 3) << 2), 0);
		}
		PUT(FIPR, 0, 0, op);
	case SH4_OP_FTRV:
		if (lean) {
			PUT(LeanTrv, fr + (n & 12), 0, 0);
		}
		PUT(FTRV, 0, 0, op);
	case SH4_OP_FCMPEQ: PUT(FCMPEQ, 0, 0, op);
	case SH4_OP_FCMPGT: PUT(FCMPGT, 0, 0, op);
	case SH4_OP_FLOAT: PUT(FLOAT, 0, 0, op);
	case SH4_OP_FTRC: PUT(FTRC, 0, 0, op);
	case SH4_OP_FCNVSD: PUT(FCNVSD, 0, 0, op);
	case SH4_OP_FCNVDS: PUT(FCNVDS, 0, 0, op);
	case SH4_OP_FSCA: PUT(FSCA, 0, 0, op);
	default: return false;
	}
#undef PUT
}

// A branch, its slot with it; false when it is dcRun()'s. The slot's routine is noted at the branch, where
// an exception in it returns to, and comes first unless it may change what the branch looks at.
static bool blockBranch(struct BlockMaker* K, uint32_t pc, uint32_t op, unsigned id, const uint8_t* code) {
	unsigned const n = (op >> 8) & 15, own = sh4OpInfo[id].clocks;
	uint32_t const near = pc + 4 + ((uint32_t) (int32_t) (int8_t) op << 1);
	uint32_t const far = pc + 4 + ((uint32_t) ((int32_t) (op << 20) >> 20) << 1);
	if (id == SH4_OP_BF || id == SH4_OP_BT) {
		blockPut(K, id == SH4_OP_BF ? blockEndBf : blockEndBt, K->clocks + own, K->index + 1, near);
		K->clocks += own + 1;
		return true;
	}
	uint16_t slotOp;
	memcpy(&slotOp, code + 2, 2);
	unsigned const slot = sh4OpOf[slotOp], sn = (slotOp >> 8) & 15, sm = (slotOp >> 4) & 15;
	bool const calls = id == SH4_OP_BSR || id == SH4_OP_BSRF || id == SH4_OP_JSR;
	bool latched = false;
	if (calls && blockUsesPr(slot)) {
		return false;
	}
	switch (id) {
	case SH4_OP_BFS:
	case SH4_OP_BTS: latched = !blockKeepsT(slot); break;
	case SH4_OP_RTS: latched = blockUsesPr(slot); break;
	case SH4_OP_JMP:
	case SH4_OP_JSR: latched = !n || sn == n || sm == n; break;  // (a slot may write R0 without naming it)
	case SH4_OP_BRAF:
	case SH4_OP_BSRF: latched = true; break;
	case SH4_OP_BRA:
	case SH4_OP_BSR: break;
	default: return false;  // RTE
	}
	struct BlockMaker const was = *K;
	if (latched) {
		if (id == SH4_OP_BFS || id == SH4_OP_BTS) {
			blockPut(K, id == SH4_OP_BFS ? blockLatchBf : blockLatchBt, 0, K->index + 2, near);
		} else {
			blockPut(K, blockLatchTo, 0, id == SH4_OP_RTS ? BLOCK_REG(pr) : n, id == SH4_OP_BRAF || id == SH4_OP_BSRF ? pc + 4 : 0);
		}
	}
	unsigned extra;
	K->at = K->clocks + own + sh4OpInfo[slot].clocks;
	if (!blockDecode(K, pc + 2, slotOp, slot, true, &extra)) {
		*K = was;
		return false;
	}
	unsigned const clocks = K->clocks + own + sh4OpInfo[slot].clocks + extra;
	if (latched) {
		blockPut(K, calls ? blockEndCallLatched : blockEndLatched, clocks, 0, pc + 4);
	} else {
		switch (id) {
		case SH4_OP_BFS: blockPut(K, blockEndBfs, clocks, K->index + 2, near); break;
		case SH4_OP_BTS: blockPut(K, blockEndBts, clocks, K->index + 2, near); break;
		case SH4_OP_BRA: blockPut(K, blockEndGo, clocks, 0, far); break;
		case SH4_OP_BSR: blockPut(K, blockEndCall, clocks, K->index + 2, far); break;
		case SH4_OP_JSR: blockPut(K, blockEndCallTo, clocks, n, pc + 4); break;
		default: blockPut(K, blockEndTo, clocks, id == SH4_OP_RTS ? BLOCK_REG(pr) : n, 0); break;
		}
	}
	K->clocks = clocks;
	return true;
}

static void blocksFlush(struct DC* dc) {
	struct Blocks* B = dc->blocks;
	for (unsigned page = 0; page < BLOCK_PAGES; ++page) {
		if (B->used[page]) {
			memset(dc->ramCode + (page << (BLOCK_PAGE - 2)), 0, 1u << (BLOCK_PAGE - 2));
		}
	}
	memset(B->used, 0, sizeof(B->used));
	memset(B->entries, 0, sizeof(B->entries));
	B->seenSpace = ~0u;  // (none: a state loaded has its own TLB)
	memset(B->pages, 0, sizeof(B->pages));
	memset(B->hash, 0, sizeof(B->hash));
	B->opCount = B->blockCount = 0;
	B->from = NULL;
}

// The TLB, PTEH or MMUCR was written, often with nothing in it that an entry found depends on
static void blocksTlbChanged(struct DC* dc) {
	struct Blocks* B = dc->blocks;
	const struct SH4* S = &dc->cpu;
	uint32_t const space = (S->pteh & 0xFF) | (S->mmucr & SH4_MMUCR_SV);
	if (space != B->seenSpace || memcmp(S->utlb, B->seenTlb, sizeof(B->seenTlb))) {
		B->seenSpace = space;
		memcpy(B->seenTlb, S->utlb, sizeof(B->seenTlb));
		memset(B->entries, 0, sizeof(B->entries));
	}
}

static inline uint32_t blockHash(uint32_t pc, uint32_t mode) {
	return ((pc >> 1) ^ (pc >> 17) ^ (mode >> 6) ^ mode) & (BLOCK_HASH - 1);
}

static __attribute__((noinline)) struct Block* blockMake(struct DC* dc, uint32_t pc, uint32_t at, uint32_t mode) {
	struct Blocks* B = dc->blocks;
	uint32_t ramAt;
	const uint8_t* code = blockCode(dc, at, &ramAt);
	if (!code) {
		return NULL;
	}
	if (B->blockCount == BLOCK_COUNT || B->opCount + 2 * BLOCK_MAX > BLOCK_OPS) {
		blocksFlush(dc);
	}
	bool const inRam = ramAt != ~0u;
	bool const mapped = (mode & BLOCK_MODE_MMU) && sh4Translated(pc);
	uint32_t room = (inRam ? dc->ramMask + 1 - ramAt : DC_BIOS_SIZE - (at & 0x1FFFFFFF)) / 2;
	if (mapped && room > (0x400 - (pc & 0x3FF)) / 2) {
		room = (0x400 - (pc & 0x3FF)) / 2;  // (the smallest page)
	}
	struct BlockMaker K = { .dc = dc, .o = B->ops + B->opCount, .note = B->notes + B->opCount, .mode = mode, .pc = pc, .last = ramAt, .inRam = inRam, .mapped = mapped };
	const union BlockOp* first = K.o;
	unsigned i = 0;
	if (mapped) {
		blockPut(&K, blockFetch, 0, 0, at & 0x1FFFFFFF);
	}
	for (;;) {
		K.index = i;
		if (i >= BLOCK_MAX || K.clocks >= BLOCK_CLOCKS || i + 2 > room) {
			// (with none in it, the last of the memory: dcRun()'s)
			blockPut(&K, i ? blockEndGo : blockStep, K.clocks, 0, pc + 2 * i);
			break;
		}
		uint16_t op;
		memcpy(&op, code + 2 * i, 2);
		unsigned const id = sh4OpOf[op];
		if ((id >= SH4_OP_BF && id <= SH4_OP_RTS) || id == SH4_OP_RTE) {
			if (blockBranch(&K, pc + 2 * i, op, id, code + 2 * i)) {
				i += id == SH4_OP_BF || id == SH4_OP_BT ? 1 : 2;
			} else {
				blockPut(&K, blockStep, 0, 0, 0);
				i += 2;
			}
			break;
		}
		if ((id == SH4_OP_LDSFPSCR || id == SH4_OP_LDSMFPSCR) && !(mode & BLOCK_MODE_NO_FPU)) {
			if (id == SH4_OP_LDSFPSCR) {
				blockPut(&K, blockLdsFpscr, (op >> 8) & 15, 0, 0);
			} else {
				blockPut(&K, blockLdsMFpscr, 0, (op >> 8) & 15, 0);
			}
			K.clocks += sh4OpInfo[id].clocks;
			K.index = ++i;
			blockPut(&K, blockEndMode, K.clocks, 0, pc + 2 * i);
			break;
		}
		if (id == SH4_OP_LDCSR && !(mode & BLOCK_MODE_USER)) {
			blockPut(&K, blockLdcSr, (op >> 8) & 15, 0, 0);
			K.clocks += sh4OpInfo[id].clocks;
			K.index = ++i;
			blockPut(&K, blockEndSr, K.clocks, (mode & BLOCK_MODE_NO_FPU) != 0, pc + 2 * i);
			break;
		}
		unsigned extra;
		K.at = K.clocks + sh4OpInfo[id].clocks;
		if (!blockDecode(&K, pc + 2 * i, op, id, false, &extra)) {
			blockPut(&K, blockStep, 0, 0, 0);
			++i;
			break;
		}
		K.clocks += sh4OpInfo[id].clocks + extra;
		++i;
	}
	*K.o++ = (union BlockOp) { .link = { NULL, NULL } };
	B->opCount = (uint32_t) (K.o - B->ops);
	struct Block* b = &B->blocks[B->blockCount++];
	*b = (struct Block) { .pc = pc, .at = at, .clocks = K.clocks, .ops = first, .mode = mode, .first = ramAt };
	struct Block** head = &B->hash[blockHash(pc, mode)];
	b->hashNext = *head;
	*head = b;
	if (inRam) {
		uint32_t const end = ramAt + 2 * (i ? i : 1) - 1;
		b->last = (K.last | 3) > end ? K.last | 3 : end;
		for (uint32_t word = ramAt >> 2; word <= end >> 2; ++word) {
			dc->ramCode[word] = BLOCK_CODE;
		}
		// (a block and its constants reach into the next page at the most)
		unsigned const pages[2] = { ramAt >> BLOCK_PAGE, b->last >> BLOCK_PAGE };
		for (unsigned k = 0; k < (pages[0] == pages[1] ? 1u : 2u); ++k) {
			B->used[pages[k]] = true;
			b->pageNext[k] = B->pages[pages[k]];
			B->pages[pages[k]] = b;
		}
	}
	return b;
}

// RAM that blocks were made from is written (dcWrite()), size bytes at an address of any kind: the blocks
// made from it go
static __attribute__((noinline)) void blocksWritten(struct DC* dc, uint32_t address, uint32_t size) {
	struct Blocks* B = dc->blocks;
	uint32_t const from = (address & dc->ramMask) & ~3u, to = ((address & dc->ramMask) + size - 1) | 3;
	unsigned const page = from >> BLOCK_PAGE;
	struct Block** at = &B->pages[page];
	while (*at) {
		struct Block* b = *at;
		unsigned const k = b->first >> BLOCK_PAGE != page;
		if (b->pc != BLOCK_NOWHERE && b->first <= to && b->last >= from) {
			struct Block** h = &B->hash[blockHash(b->pc, b->mode)];
			while (*h != b) {
				h = &(*h)->hashNext;
			}
			*h = b->hashNext;
			b->pc = BLOCK_NOWHERE;
		}
		if (b->pc == BLOCK_NOWHERE) {
			*at = b->pageNext[k];  // (its other page lets it go when it is next looked through)
		} else {
			at = &b->pageNext[k];
		}
	}
	for (uint32_t word = from >> 2; word <= to >> 2; ++word) {
		dc->ramCode[word] = 0;
	}
}

static inline struct Block* blockFind(struct DC* dc, uint32_t pc, uint32_t at, uint32_t mode) {
	struct Block* b = dc->blocks->hash[blockHash(pc, mode)];
	while (b && (b->pc != pc || b->mode != mode || b->at != at)) {
		b = b->hashNext;
	}
	return b ? b : blockMake(dc, pc, at, mode);
}

// ---- Loops that wait

// Where the RAM or the boot ROM holds what is at a bus address, or NULL for anywhere else
static inline uint8_t* blockWaitPlace(struct DC* dc, uint32_t address) {
	return address >> 26 == 3 ? dc->ram + (address & dc->ramMask) : address < DC_BIOS_SIZE ? dc->bios + address : NULL;
}

static inline bool blockWaitHolds(struct DC* dc, const struct BlockSeen* seen) {
	uint32_t value = 0;
	memcpy(&value, blockWaitPlace(dc, seen->address), seen->size);
	return value == seen->value;
}

static void blockWaitOther(struct DC* dc) {
	dc->blocks->waitBad = true;
}

// An access: a read, or a write (before it is made), which must leave what was there
static void blockWaitSaw(struct DC* dc, uint32_t address, unsigned size, uint32_t value) {
	struct Blocks* B = dc->blocks;
	struct BlockWait* w = &B->wait;
	if (w->count == BLOCK_WAIT_SEEN || !blockWaitPlace(dc, address)) {
		B->waitBad = true;
		return;
	}
	w->seen[w->count] = (struct BlockSeen) { address, size, size == 4 ? value : value & ((1u << (8 * size)) - 1) };
	B->waitBad |= !blockWaitHolds(dc, &w->seen[w->count]);
	++w->count;
}

static inline void blockWaitSkip(struct DC* dc, uint32_t clocks) {
	uint64_t const skipped = (dc->cpu.nextEvent - 1 - dc->cpu.cycles) / clocks * clocks;
	dc->cpu.cycles += skipped;
	dc->blocks->waited += skipped;
}

// Goes on with dcRun() to see whether the CPU is in such a loop, and keeps it if so.
static __attribute__((noinline)) void blockWaitLook(struct DC* dc) {
	struct SH4* S = &dc->cpu;
	struct Blocks* B = dc->blocks;
	struct BlockWait* w = &B->wait;
	uint32_t const runs = dc->eventRuns;
	uint64_t from = S->cycles;
	w->regs = S->regs;
	w->mmucr = S->mmucr;
	w->count = 0;
	B->waitBad = false;
	dc->idleProbing = true;
	for (int i = 0; i < BLOCK_WAIT_STEPS; ++i) {
		uint32_t const pc = S->regs.pc;
		if (((S->mmucr & SH4_MMUCR_AT) && sh4Translated(pc)) || !blockWaitPlace(dc, pc & 0x1FFFFFFF) || S->cycles >= S->nextEvent) {
			break;
		}
		// The instruction, and a branch's slot with it
		bool waits = true;
		for (uint32_t at = pc & 0x1FFFFFFF;; at += 2) {
			uint32_t const op = (uint16_t) dcRead(dc, at, 2);
			unsigned const id = sh4OpOf[op];
			blockWaitSaw(dc, at, 2, op);
			waits = waits && id != SH4_OP_PREF && id != SH4_OP_LDTLB && id != SH4_OP_SLEEP;
			if (!(sh4OpInfo[id].flags & SH4_F_DELAYED) || at != (pc & 0x1FFFFFFF)) {
				break;
			}
		}
		if (!waits) {
			break;
		}
		dcRun(dc);
		// (An exception ends it too: while SR.BL is set, one resets the CPU, and with it its timers.)
		if (dc->eventRuns != runs || S->sleeping || dc->resetPending || (S->regs.sr & SH4_SR_BL)) {
			break;
		}
		if (S->regs.pc != w->regs.pc) {
			continue;
		}
		if (!B->waitBad && S->mmucr == w->mmucr && !memcmp(&S->regs, &w->regs, sizeof(w->regs))) {
			w->clocks = (uint32_t) (S->cycles - from);
			w->level = S->interruptLevel;
			struct BlockWait* kept = &B->waits[(w->regs.pc >> 1) % BLOCK_WAITS];
			memcpy(kept, w, offsetof(struct BlockWait, seen) + w->count * sizeof(w->seen[0]));
			if (S->cycles < S->nextEvent) {
				blockWaitSkip(dc, w->clocks);
			}
			B->waitFails = B->waitRest = 0;
			dc->idleProbing = false;
			return;
		}
		// From here once more: the first time round may have changed what the next ones don't
		from = S->cycles;
		w->regs = S->regs;
		w->mmucr = S->mmucr;
		w->count = 0;
		B->waitBad = false;
	}
	dc->idleProbing = false;
	B->waitFails += B->waitFails < 6;
	B->waitRest = (1u << B->waitFails) - 1;
}

// After an event: whether the CPU is where such a loop is known, all it depends on being the same. Then the times
// round that end before the next event are skipped. Now and then one is looked for.
static inline void blockWait(struct DC* dc) {
	struct SH4* S = &dc->cpu;
	struct Blocks* B = dc->blocks;
	B->waitRuns = dc->eventRuns;
	const struct BlockWait* w = &B->waits[(S->regs.pc >> 1) % BLOCK_WAITS];
	if (w->clocks && w->regs.pc == S->regs.pc && w->mmucr == S->mmucr && w->level == S->interruptLevel && !memcmp(&S->regs, &w->regs, sizeof(w->regs))) {
		uint32_t i = 0;
		while (i < w->count && blockWaitHolds(dc, &w->seen[i])) {
			++i;
		}
		if (i == w->count) {
			blockWaitSkip(dc, w->clocks);
			B->waitFails = B->waitRest = 0;
			return;
		}
	}
	if (B->waitRest) {
		--B->waitRest;
	} else if (!(S->regs.sr & SH4_SR_BL)) {
		blockWaitLook(dc);
	}
}

// Runs to the end of the field, or dc->limit
static void blocksRun(struct DC* dc, uint64_t fields) {
	struct SH4* S = &dc->cpu;
	struct Blocks* B = dc->blocks;
	B->from = NULL;
	while (dc->holly.fields == fields && S->cycles < dc->limit) {
		struct Block** from = B->from;
		B->from = NULL;
		if (S->cycles < S->nextEvent && !S->sleeping && ((S->regs.sr & SH4_SR_MD) || S->regs.pc < 0x80000000) && !blockTakes(S->interruptLevel, S->regs.sr)) {
			if (dc->eventRuns != B->waitRuns) {
				blockWait(dc);
				continue;
			}
			uint32_t const made = B->blockCount;
			dc->blockFloor = !(S->regs.sr & SH4_SR_MD) ? 0xFFFFFFFF : S->mmucr & SH4_MMUCR_AT ? 0x80000000 : 0;
			uint32_t const pc = S->regs.pc;
			uint32_t at, offset, data;
			struct Block* b = dcJitCodeAddress(dc, pc, &at, &offset, &data) ? blockFind(dc, pc, at, blockMode(S)) : NULL;
			if (b && S->cycles + b->clocks < S->nextEvent) {
				if (from && B->blockCount >= made) {  // (else all the blocks went, and the link with them)
					*from = b;
				}
				b->ops->run(dc, b->ops, dc->ram, S->regs.sr);
				dcEvents(dc);
				if (!B->stepNext) {
					continue;
				}
				B->stepNext = false;
			}
		}
		dcRun(dc);
	}
}

static bool blocksInit(struct DC* dc) {
	dc->blocks = dc->blocks ? dc->blocks : calloc(1, sizeof(*dc->blocks));
	return dc->blocks != NULL;
}

static void blocksDeinit(struct DC* dc) {
	if (dc->blocks) {
		blocksFlush(dc);
		free(dc->blocks);
		dc->blocks = NULL;
	}
}

#undef W
#undef F
#undef OP
#undef NEXT
#undef STEP
#undef READ
#undef WRITE
#undef RMW
#undef GO
#undef PAST
#undef FPU_OP
#undef RN
#undef RM
#undef R0
#undef IMM
#undef SET_T
