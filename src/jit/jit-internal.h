/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARQDC_JIT_INTERNAL_H
#define ARQDC_JIT_INTERNAL_H

#include "jit.h"

// The recompiler's own structures (blocks, links, code maps, idle loops) and what jit.c and the
// backends share. The names are arqGBA's.

// The AICA's ARM core (arm.h, which dc.h brings in) has a struct Inst and enum InstKind of its own; the
// recompiler's keep arqGBA's names in its source and are renamed underneath.
#define Inst JitInst
#define InstKind JitInstKind
#define I_ALU JIT_I_ALU
#define I_MEM JIT_I_MEM
#define I_BRANCH JIT_I_BRANCH
#define I_EXEC JIT_I_EXEC
#define I_SYSTEM JIT_I_SYSTEM
#define I_STEP JIT_I_STEP
#define I_KINDS JIT_I_KINDS

// The SH-4's instructions, numbered as the interpreter numbers them (sh4/sh4.inc), with its flags.
enum {
	SH4_OP_ILLEGAL,
#define SH4_OP(name, code, clocks, flags) SH4_OP_##name,
#include "sh4/sh4-ops.h"
#undef SH4_OP
	SH4_OPS
};
enum { SH4_F_DELAYED = 1, SH4_F_JUMP = 2, SH4_F_PCREL = 4, SH4_F_PRIV = 8, SH4_F_FPU = 16 };

// What the recompiler does with an instruction.
enum InstKind {
	// Registers only, compiled
	I_ALU,
	// A load or store, compiled with the memory routines
	I_MEM,
	// A branch, the end of a block; a delayed one's slot follows it in the block
	I_BRANCH,
	// Run on the exact CPU's sh4Execute(), with compiled code on either side (jitHelperExecute)
	I_EXEC,
	// An FPU move (FMOV and its loads and stores, FLDI0, FLDI1, FLDS, FSTS, LDS and STS FPUL, FSCHG) or
	// PREF: compiled, with FPSCR.SZ looked at as it runs, and left to sh4Execute() as I_EXEC is when
	// SR.FD is set (or a pair's address isn't a multiple of 8, or PREF sends a store queue)
	I_FPU,
	// Writes SR: run on the exact CPU, compiled code going on after it unless the exact CPU has to
	// take over (jitHelperSystem)
	I_SYSTEM,
	// Left to the exact CPU: compiled code leaves before it (RTE, TRAPA, SLEEP, what is illegal)
	I_STEP,
	I_KINDS,
};

// A decoded instruction.
struct Inst {
	uint32_t address;
	uint16_t opcode;
	// SH4_OP_*, its sh4-ops.h flags and clocks, and an InstKind
	uint8_t id;
	uint8_t flags;
	uint8_t clocks;
	uint8_t kind;
	uint8_t n;
	uint8_t m;
	// The immediate, sign-extended as the instruction uses it; a displacement, scaled
	int32_t imm;
	// A branch's target, when it doesn't come from a register; a PC-relative load's address
	uint32_t target;
	// A load or store: its size, and whether it loads
	uint8_t size;
	bool load;
	// A delayed branch (its slot is the next instruction), and an instruction in one's slot
	bool delayed;
	bool slot;
	// Compiled for user mode (SR.MD clear)
	bool user;
};

enum {
	MAX_BLOCK_INSTS = 64,
	// The code memory's stretches come from it in slots of this size (jit-layout.h's STRETCH)
	JIT_SLOT = 1 << 20,
	LOOKUP_BITS = 16,
	LOOKUP_SIZE = 1 << LOOKUP_BITS,
	// The code memory: an eighth of the host's RAM (jit.c: codeSizeFor), from CODE_SIZE_MIN to
	// CODE_SIZE, as arqGBA's. A full code memory reclaims the slot least in use (jitReclaimSlot)
	// rather than throwing all the code away.
	CODE_SIZE = 32 << 20,
	CODE_SIZE_MIN = 16 << 20,
	MARKS_PER_MIB = 8,
	BLOCK_HASH_SIZE = 1 << 16,
	SITE_CACHE_SIZE = 1024,
};

// How the compiled code covering a word of RAM depends on it. SH-4 code is all 16-bit, as arqGBA's
// Thumb code is, and is compiled in as arqGBA compiles Thumb code: there are no patchable or checked
// words (arqGBA's CODE_MAP_PATCHABLE and CODE_MAP_CHECKED, which its ARM code alone uses), and no
// words past a block that a pipeline has already fetched (CODE_MAP_TAIL).
enum {
	CODE_MAP_BAKED = 1,
};

enum ExitReason {
	// Stopped at an instruction boundary inside a block; exitPc is valid.
	EXIT_CHECK,
	// An indirect branch target wasn't in the lookup table.
	EXIT_LOOKUP,
	// A direct branch that isn't linked yet; exitLink is the link to patch.
	EXIT_LINK,
	// Stopped before an instruction compiled code leaves to the exact CPU.
	EXIT_STEP,
	// The exact CPU ran an instruction for compiled code and left the state as it is.
	EXIT_EXACT,
};

// Keys combine the address with the mode: bit 0 is set for user mode (SR.MD clear).
static inline uint32_t blockKey(uint32_t pc, bool user) {
	return pc | user;
}

static inline uint32_t lookupHash(uint32_t key) {
	return (key ^ (key >> 13)) & (LOOKUP_SIZE - 1);
}

struct LookupEntry {
	uint32_t key;
	uint32_t pad;
	void* entry;
};

struct Block;

struct Link {
	uint8_t* site;
	uint8_t* stub;
	uint32_t targetKey;
	// Leaves a block's check for its careful copy, at an instruction index.
	bool careful;
	int index;
	struct Block* from;
	struct Block* to;
	struct Link* nextIncoming;
};

struct PageNode {
	struct Block* block;
	struct PageNode* next;
};

// A compiled run of guest instructions, entered at its first.
struct Block {
	// The idle span (see jit.c) this block lies in, plus one, or 0. Worked out again when the spans
	// change.
	uint16_t idleSpan;
	// Times an event fell inside it before it had a careful copy (jit.c: CAREFUL_AFTER), counted
	// from the frame in firesFrom.
	uint8_t checkFires;
	uint32_t firesFrom;
	uint32_t idleSpanGen;
	// The guest addresses it runs from and to, and its mode
	uint32_t pc;
	uint32_t end;
	bool user;
	// Compiled from a page the MMU translates (MMUCR.AT): its code is at pc + delta (an untranslated
	// address), which holds only while the TLB still maps its page there. Such blocks are listed
	// (mappedNext, mappedPrev) and go when a TLB change touches their page (pageMask: the bits that
	// name it), or the ASID changes and the page isn't shared.
	bool mapped, shared;
	uint32_t delta, pageMask;
	struct Block* mappedNext;
	struct Block* mappedPrev;
	// In the dispatcher's direct-mapped table
	bool cached;
	// Cleared once the code it was compiled from has changed; then nothing links or dispatches to
	// it.
	bool valid;
	// Whether this is a careful copy, which checks for events before each instruction and runs
	// them there. Entries are where each instruction's code starts (NULL for a delay slot's).
	bool careful;
	// A block's careful copy, and the copy's block
	struct Block* twin;
	uint8_t** entries;
	// Instructions in it
	int count;
	// The memory it was compiled from, and the offsets there of its first word and the end of its
	// instructions (stop: the end of what it depends on, the same on the SH-4).
	int codeKind;
	uint32_t start;
	uint32_t bodyStop;
	uint32_t stop;
	// Its host code
	uint8_t* entry;
	// Where its cold code starts
	uint8_t* cold;
	// Jumps into it from other blocks, and its own jumps out
	struct Link* incoming;
	struct Link* out;
	int outCount;
	// Its calls out to C, in the order they were emitted
	struct Site* sites;
	int siteCount;
	int siteCap;
	// Its accesses through the fast map, in the order they were emitted: each one's instruction and
	// its way through the memory routine, as bytes from entry
	struct FastSite* fastSites;
	int fastCount;
	int fastCap;
	// The hash chain, and the list of every block
	struct Block* hashNext;
	struct Block* allNext;
	struct Block* allPrev;
	// Blocks from RAM keep a copy of their code, so they can come back when that code is copied in
	// again.
	uint8_t* bytes;
	// Removed blocks from RAM wait on this list in case the same code returns.
	struct Block* dormantNext;
	// Compiled as an idle loop's head, with the check that leaves for the run loop at its start.
	bool idleHead;
	// The bytes of code it took, body and cold code, for choosing a slot to reclaim
	uint32_t codeBytes;
	// A careful copy's block, for as long as that block keeps it
	struct Block* parent;
	// Going away with a slot of the code memory being reclaimed
	bool evicting;
};

// The memories code can run from. Blocks are kept per kind.
enum CodeKind {
	CODE_NONE,
	// Area 0's boot ROM
	CODE_BIOS,
	// Area 3's RAM, 16 MB mirrored
	CODE_RAM,
	CODE_KINDS,
};

// Where a memory access in compiled code came from, so a slow path can find the guest PC.
struct Site {
	// Bytes from the block's entry to the call's return address.
	uint32_t offset;
	// The instruction's address, and the one an exception taken in it returns to: its own, or for a
	// delay slot its branch's.
	uint32_t pc;
	uint32_t at;
};

// An access through the fast map. One that faults (an address the map doesn't hold) has its code made
// a jump to its way through the memory routine (backendFastPatch()), which it takes from then on.
struct FastSite {
	int32_t access;
	int32_t slow;
};

// The last sites looked up, by return address.
struct SiteCacheEntry {
	const uint8_t* ret;
	uint32_t pc;
	uint32_t at;
};

// A loop the CPU was seen going round twice the same way: from the same state back to it, in the
// same number of cycles, with the second time reading and writing just as the first. As long as
// what it reads before writing is unchanged, each time round is the same until an event comes.
enum {
	IDLE_LOOPS = 32,
	IDLE_READS = 16,
	// The instructions a probe follows looking for two times round.
	IDLE_PROBE_STEPS = 128,
	// Each time round's reads and writes of memory that can change.
	IDLE_ACCESSES = 32,
	IDLE_SPANS = 256,
	IDLE_HEADS = 32,
	// Events landing in a loop this many times in a frame make its head an idle head; a head where
	// this many probes skipped nothing stops being one.
	IDLE_NOMINATE = 16,
	IDLE_GIVE_UP = 64,
	// A waiting loop spans at most this many bytes of code.
	IDLE_SPAN_BYTES = 1024,
};

// Whether compiled code for the block with this key starts by checking for events since the run
// loop last looked at it as an idle loop's head.
bool jitIsIdleHead(const struct Jit*, uint32_t key);

// The CPU state a time round starts from: all the registers a program sees.
struct IdleState {
	struct SH4Regs regs;
};

struct IdleRead {
	uint32_t address;
	uint32_t value;
	int size;
};

struct IdleAccess {
	uint32_t address;
	uint32_t value;
	int size;
	bool write;
};

struct IdleLoop {
	bool valid;
	struct IdleState start;
	int32_t period;
	// What a time round reads without having written it first, and what it writes.
	int reads;
	struct IdleRead read[IDLE_READS];
	int writes;
	struct IdleRead write[IDLE_READS];
};

// A waiting loop with a count: each time round the same but for one count going up or down by 1,
// in some registers and at most one word of RAM, that it only copies, adds constants to, keeps in
// that word and compares. Times round can be skipped while none of its comparisons would come out
// differently, which leaves the time round that ends the wait to run.
enum {
	IDLE_COUNTS = 8,
	IDLE_COUNT_TESTS = 8,
	// The instructions of a second time round kept to follow the count through.
	IDLE_COUNT_STEPS = 96,
};

struct IdleCountTest {
	// Equal to `with`, or which side of `with` (a threshold, up to 1 << 32) the count plus `offset`
	// is on; signed comparisons put the count's top bit the other way first.
	bool equal;
	bool sign;
	bool side;
	uint32_t offset;
	uint32_t with;
	uint64_t threshold;
};

struct IdleCount {
	bool valid;
	// The registers but the count's.
	struct IdleState start;
	int32_t period;
	// The registers holding the count at the start of a time round, and what each holds above it;
	// the word of RAM holding it (when memory is 4), or the register the count is (base).
	uint16_t mask;
	uint32_t offset[16];
	uint32_t memory;
	int base;
	uint32_t step;
	int tests;
	struct IdleCountTest test[IDLE_COUNT_TESTS];
	int reads;
	struct IdleRead read[IDLE_READS];
	int writes;
	struct IdleRead write[IDLE_READS];
};

// The counts arqGBA keeps for each word of work RAM, kept here for each 64 KB of the RAM that code
// has been compiled from (for all 16 MB they would take 28 MB).
enum {
	SMC_PAGE_SHIFT = 16,
	SMC_PAGES = DC_RAM_MAX >> SMC_PAGE_SHIFT,
	SMC_PAGE_WORDS = 1 << (SMC_PAGE_SHIFT - 2),
};
struct SmcPage {
	// The word last compiled there, and rewrites that changed it, each soon after the one before,
	// with the frame of the last one.
	uint32_t smcWord[SMC_PAGE_WORDS];
	uint8_t smcShapes[SMC_PAGE_WORDS];
	uint16_t smcShapeFrame[SMC_PAGE_WORDS];
};

struct Jit {
	struct DC* dc;
	struct IdleLoop idleLoops[IDLE_LOOPS];
	int idleNext;
	struct IdleCount idleCounts[IDLE_COUNTS];
	int idleCountNext;
	// Each loop's and count's start PC while it is valid, else 1 (no PC), for idleCheck() to look
	// through without reading the entries themselves
	uint32_t idleLoopPc[IDLE_LOOPS];
	uint32_t idleCountPc[IDLE_COUNTS];
	// Each loop's idleHash() of its start, to pass over those whose start can't be the state now, and
	// the loop idleCheck() last skipped, tried first
	uint32_t idleLoopHash[IDLE_LOOPS];
	int idleLoopLast;
	// Arrivals at a head whose registers differ each time: a probe for a count, put off after each
	// failure.
	struct {
		uint32_t pc;
		uint8_t wait;
		uint8_t fails;
	} idleCountSeen[64];
	// A count probe's second time round: each instruction, the registers before it, and its first
	// and last reads and writes logged.
	struct {
		uint16_t op;
		uint8_t from, to;
		uint32_t r[16];
	} idleCountStep[IDLE_COUNT_STEPS];
	// Loops compiled code may go round: from a block ending in a branch back to an earlier block
	// (the head) through that branch, as block keys, with how many times events ran in one of their
	// blocks.
	struct {
		uint32_t head;
		uint32_t end;
		uint32_t hits;
		uint32_t frame;
	} idleSpans[IDLE_SPANS];
	int idleSpanNext;
	// Changes whenever a span is added, so blocks know to look up their span again.
	uint32_t idleSpanGen;
	// Heads compiled to leave for the run loop once events have run since it last looked
	// (idleCheck), with the probes made at each, the times round skipped there, and the frame it was
	// made a head or last skipped in.
	struct {
		uint32_t key;
		uint32_t probes;
		uint32_t skips;
		uint32_t frame;
	} idleHeads[IDLE_HEADS];
	// Heads that never skipped, which aren't made heads again until a flush.
	uint32_t idleRejected[IDLE_HEADS];
	int idleRejectedNext;

	// While probing: which time round it is (1 or 2), each one's accesses, and whether anything
	// rules the loop out.
	int idleLap;
	int idleAccesses[2];
	struct IdleAccess idleAccess[2][IDLE_ACCESSES];
	bool idleBad;
	// Arrivals by a hash of their state. A probe is made only at a state seen before, since an idle
	// loop comes round again and again; a failed probe puts off the next one at that state.
	struct {
		uint32_t hash;
		uint8_t wait;
		uint8_t fails;
	} idleSeen[256];
	// The code memory in slots of JIT_SLOT bytes from codeStart, each the stretches jit-layout.h
	// lays out in it: the unit a full code memory reclaims (jitReclaimSlot). In each, its blocks in
	// the order of their bodies, and those with cold code in its order, to find the block a return
	// address is in.
	struct CodeSlot {
		struct Block** hot;
		size_t hotCount;
		size_t hotCap;
		struct Block** cold;
		size_t coldCount;
		size_t coldCap;
		// Bytes of the code of its blocks still in use
		uint64_t live;
	}* slots;
	int slotCount;
	// The slot the stretch being filled is in, and the block whose careful copy is being compiled,
	// whose slot isn't reclaimed under it.
	int currentSlot;
	const struct Block* pinned;
	// For a slot being reclaimed: its blocks, and the pages they were listed on
	struct Block** evicted;
	int evictedCount;
	int evictedCap;
	uint32_t* evictPages;
	int evictPageCount;
	int evictPageCap;
	// Bumped whenever compiled code goes away (a flush or a reclaimed slot), so the run loop knows
	// what it held on to may be gone.
	uint64_t codeEpoch;
	uint64_t reclaims;
	// Bytes of compiled code in use, and the most there has been (ARQDC_STATS)
	uint64_t liveBytes;
	uint64_t peakLiveBytes;
	// Sites found from their return addresses, valid until a flush reuses the code memory.
	struct SiteCacheEntry siteCache[SITE_CACHE_SIZE];
	uint8_t* code;
	uint8_t* codeEnd;
	size_t codeSize;
	uint8_t* codeStart;
	uint8_t* codeNext;
	// The end of the bodies' part of the stretch being filled, the cold cursor and the end of its
	// part.
	uint8_t* hotEnd;
	uint8_t* coldNext;
	uint8_t* coldEnd;
	struct LookupEntry* lookup;
	struct Block* hash[BLOCK_HASH_SIZE];
	struct Block* dormant[BLOCK_HASH_SIZE];
	struct Block* allBlocks;
	// The valid blocks from pages the MMU translates, and the TLB, ASID and MMUCR they were compiled
	// under (a TLB change compares against these to find the blocks it touches)
	struct Block* mappedBlocks;
	uint32_t seenTlb[68][2];
	uint32_t seenAsid, seenMmucr;
	struct PageNode** pages[CODE_KINDS];
	uint32_t pageCount[CODE_KINDS];
	// The rewrite counts of the RAM code has been compiled from, by 64 KB (NULL where none has).
	struct SmcPage* smc[SMC_PAGES];

	bool flushRequested;
	// Instructions the exact CPU still has to run after compiled code left, and a clock it runs
	// until.
	int steps;
	uint64_t stepUntil;
	bool stepping;
	// The frame the run loop runs to the end of (dc->frames), and the video's fields when it began.
	uint32_t frame;
	uint64_t fields;

	// Shared routines
	int (*enter)(struct DC*, void* entry);
	uint8_t* exitRoutine;
	uint8_t* spillRoutine;
	uint8_t* reloadRoutine;
	// Indirect branches: the target address in the routine's register, in privileged and in user
	// mode
	uint8_t* dispatchPrivileged;
	uint8_t* dispatchUser;
	uint8_t* dispatchKey;
	// The dispatch routine's miss path, the key still where the routine takes it: an empty or dropped
	// lookup entry points here, so a key equal to the empty mark (~0u) leaves for the run loop rather
	// than jumping through a stale or null pointer.
	uint8_t* lookupMiss;
	// The shared tail of the exit stubs, for backends that use one.
	uint8_t* exitLinkRoutine;
	uint8_t* sendRoutine;  // a store queue into the tile accelerator's queue (AArch64)
	// The memory routines, by MemKind: with RAM inline in privileged mode, and all through the
	// exact CPU's checks in user mode.
	uint8_t* memRoutines[6];
	uint8_t* userMemRoutines[6];
	// With MMUCR.AT set: privileged code's routines, through dc->jitMmuMap (NULL where the backend has
	// none: the exact CPU runs everything then).
	uint8_t* mmuMemRoutines[6];
	// The same for code compiled for user mode with MMUCR.AT set
	uint8_t* mmuUserMemRoutines[6];
	// MMUCR.AT as the code in the code memory was compiled for, and the pages of dc->jitMmuMap filled
	// (all of it when mmuFilledCount is past the list).
	bool mmuCompiled;
	// The block being compiled, when the MMU translates its page: its first address, where its code
	// is (pc + delta) and its page's offset bits, for jitPlainRead()
	bool compileMapped;
	uint32_t compilePc, compileDelta, compileOffset;
	uint32_t mmuFilled[1024];
	uint32_t mmuFilledCount;

	uint64_t compiled;
	// Code bytes: block bodies, cold code, and parts of stretches left unused.
	uint64_t hotBytes, coldBytes, wastedBytes;
	// Careful copies (all cold code) among them.
	uint64_t carefulCompiles, carefulBytes;
	// carefulBytes when the code memory was last emptied (CAREFUL_SHARE)
	uint64_t carefulAtFlush;
	// Events that fell in a block stepped through instead, before it earned a careful copy.
	uint64_t carefulPutOff;
	// Block starts stepped through instead of compiled, being met for the first time; how many times
	// each (by lookup slot) has been; and the straight line being stepped through.
	uint64_t deferred;
	uint8_t seenCount[LOOKUP_SIZE];
	uint32_t coldPc;
	// Where the CPU comes back to at a point no branch chose: after the exact CPU has stepped up to
	// an event (midResume), or from an interrupt (irqReturn, ~0 when none is pending).
	bool midResume;
	uint32_t irqReturn;
	bool coldUser;
	int coldLeft;
	uint8_t* hotMark;
	// Where the code memory's stretches and their parts begin (jit-layout.h), in address order: from
	// each mark's start up to the next mark, code at or past its hotEnd is cold code. freshNext: the
	// code memory no stretch has taken yet.
	struct StretchMark {
		uint8_t* start;
		uint8_t* hotEnd;
	}* marks;
	int markCount;
	int markCap;
	uint8_t* freshNext;
	uint8_t* coldMark;
	uint64_t flushes;
	uint64_t invalidations;
	uint64_t revived;
	uint64_t stepped;
	// Changing writes to words compiled code covers.
	uint64_t codeWrites;
	uint64_t flushReasons[2];
	uint64_t exits[5];
	uint64_t carefulSteps;
	uint64_t midSteps;
	uint64_t faults;
	// The fast map's 4 GB (dc->jitFast), and its accesses made slow by a fault
	uint8_t* fast;
	// The same with only P1 and P2 in it, which the MMU never translates: dc->jitFast with MMUCR.AT set
	uint8_t* fastMmu;
	uint64_t fastFaults;
};

enum MemKind {
	MEM_LOAD32,
	MEM_LOADS16,
	MEM_LOADS8,
	MEM_STORE32,
	MEM_STORE16,
	MEM_STORE8,
};

// Bytes moved by each kind of memory routine.
static inline int accessSize(int kind) {
	switch (kind) {
	case MEM_LOAD32:
	case MEM_STORE32:
		return 4;
	case MEM_LOADS16:
	case MEM_STORE16:
		return 2;
	default:
		return 1;
	}
}

int codeKindOf(struct DC*, uint32_t address);

void jitRecordSite(struct Block*, uint32_t offset, uint32_t pc, uint32_t at);
void jitRecordFast(struct Block*, const uint8_t* access, const uint8_t* slow);
// With ARQDC_PERFMAP set, names generated code for perf in /tmp/perf-<pid>.map.
void jitNameCode(const void* start, const void* end, const char* name);
void jitNameBlock(const struct Block*, const void* bodyEnd, const void* cold, const void* end);
uint32_t jitSlowAccess(struct DC*, int kind, uint32_t address, uint32_t value);
// Whether a PC-relative load reads memory that only code writes (the boot ROM, RAM), and so
// compiles to a plain read of it: where, from the machine's struct.
bool jitPlainRead(struct DC*, uint32_t address, int size, int32_t* offset);

// Backend
bool backendInit(struct Jit*);
bool backendCompile(struct Jit*, struct Block*, struct Inst* insts, int count);
void backendPatchJump(uint8_t* site, const void* target);
// Called when the code memory is empty again (at start and after a flush); codeNext is where blocks
// begin.
void backendReset(struct Jit*);
// Whether the address is in the part of the code memory kept for cold code.
bool backendColdSide(const struct Jit*, const uint8_t* p);
// Makes an access through the fast map that faulted go its slow way, and returns where the host
// continues now.
uint8_t* backendFastPatch(uint8_t* access, uint8_t* slow);
// For jit-layout.h when the code memory is full: empties the slot whose compiled code is least in
// use and returns it, or NULL when none can go (then the caller flushes). Only called while
// compiling, when no compiled code is running.
uint8_t* jitReclaimSlot(struct Jit*);

// Decodes the instruction at address for compiling in the given mode; slot: in a delayed branch's
// slot.
void jitDecode(struct DC*, struct Inst*, uint32_t address, uint16_t opcode, bool user, bool slot);

bool jitStepOnly(const struct Inst*);
// Writes SR; compiled as a call to jitHelperSystem.
bool jitSystem(const struct Inst*);

// Runtime helpers called from generated code
// Runs an instruction (address bit 0: in a delay slot) on the exact CPU. Returns ~0 to go on, or the
// block key to go on at after an exception.
uint32_t jitHelperExecute(struct DC*, uint32_t opcode, uint32_t address);
// jitHelperSystem's return value for the exact CPU taking over at the next instruction.
#define JIT_EXACT (~1u)
uint32_t jitHelperSystem(struct DC*, uint32_t opcode, uint32_t address);
uint32_t jitHelperStepOne(struct DC*, uint32_t pc);
enum {
	CAREFUL_RUN,
	CAREFUL_STEP,
	CAREFUL_LEAVE,
};
int jitHelperCareful(struct DC*, const struct Block*);
void jitHelperCodeWrite(struct DC*, uint32_t address);

// The machine's side (dc.c), where the interpreter is.
// One instruction on the exact CPU with what the machine does around it (dcRunFrame's step).
void dcJitStep(struct DC*);
// What the machine and the CPU's modules do at an instruction boundary where they are due: the
// machine's events after the last instruction, the modules' before the next. Returns whether any ran.
bool dcJitBoundary(struct DC*);
// Only the machine's events due after an instruction.
void dcJitEvents(struct DC*);
// sh4Execute(): false when it took an exception.
bool dcJitExecute(struct DC*, uint32_t pc, uint16_t op, bool slot);
bool dcJitExecuteId(struct DC*, uint32_t pc, uint16_t op, unsigned id, bool slot);
// The helper for an FPU arithmetic instruction, NULL for any other: uint32_t (*)(struct DC*, uint32_t op,
// uint32_t pc), returning ~0, or after an exception jitFaultKey().
const void* dcJitFpuHelper(unsigned id);
bool dcJitPref(struct DC*, uint32_t op, uint32_t pc, bool slot);
// PREF sending a store queue, from compiled code (not in a delay slot): ~0, or the block to go to.
uint32_t jitHelperPref(struct DC* dc, uint32_t opcode, uint32_t address);
// The key of the block an exception left the CPU at.
uint32_t jitFaultKey(struct DC*);
uint16_t dcJitFetch(struct DC*, uint32_t pc);
bool dcJitCodeAddress(struct DC*, uint32_t pc, uint32_t* at, uint32_t* offset, uint32_t* data);
// A data access's checks without the exception: false where the exact CPU would take one.
bool dcJitDataOk(struct DC*, uint32_t address, int size, bool write);
uint32_t dcJitTranslate(struct DC*, uint32_t* address, int size, bool write);
bool dcJitTranslated(uint32_t pc);
uint32_t dcJitRead(struct DC*, uint32_t address, int size);
void dcJitWrite(struct DC*, uint32_t address, int size, uint32_t value);
// Whether the CPU takes an interrupt before its next instruction.
bool dcJitInterruptDue(struct DC*);
// The interpreter's table of instructions.
unsigned dcJitOpId(uint16_t op);
unsigned dcJitOpClocks(unsigned id);
unsigned dcJitOpFlags(unsigned id);

#endif
