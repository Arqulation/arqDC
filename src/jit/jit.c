/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE  // REG_RIP
#include "jit-internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#if defined(__linux__) && (defined(__aarch64__) || defined(__x86_64__))
#include <signal.h>
#include <ucontext.h>
#define JIT_FASTMEM 1
#endif

// Settings from the environment for finding faults, read as the first machine starts: ARQDC_SMCLOG
// logs writes to compiled code, ARQDC_DUMP=<directory> writes each block's host code there for
// disassembly, ARQDC_PERFMAP writes a perf map, ARQDC_STEP=<hex mask of InstKind bits> leaves those
// kinds to the exact CPU too, to find which one compiled code gets wrong, ARQDC_CODE_MB=n gives n MiB
// of code memory (to make slots be reclaimed often in tests), ARQDC_NO_RECLAIM flushes a full code
// memory instead, and ARQDC_STATS prints the counts when the recompiler is freed.
static struct {
	bool read;
	bool smcLog;
	const char* dumpDir;
	FILE* perfMap;
	int stepMask;
	int codeMb;
	bool noReclaim;
} debug;

static void readDebugSettings(void) {
	if (debug.read) {
		return;
	}
	debug.read = true;
	debug.smcLog = getenv("ARQDC_SMCLOG") != NULL;
	debug.dumpDir = getenv("ARQDC_DUMP");
	debug.stepMask = getenv("ARQDC_STEP") ? (int) strtol(getenv("ARQDC_STEP"), NULL, 16) : 0;
	debug.codeMb = getenv("ARQDC_CODE_MB") ? (int) strtol(getenv("ARQDC_CODE_MB"), NULL, 10) : 0;
	debug.noReclaim = getenv("ARQDC_NO_RECLAIM") != NULL;
	if (getenv("ARQDC_PERFMAP")) {
		char path[64];
		snprintf(path, sizeof(path), "/tmp/perf-%d.map", (int) getpid());
		debug.perfMap = fopen(path, "w");
	}
}

// The recompiler's machine-independent side: blocks and how they are found and linked,
// self-modifying code, the run loop that switches between compiled code and the exact CPU, idle
// loops, and the helpers compiled code calls. The backends in x64/ and a64/ emit the code.

enum {
	PAGE_SHIFT = 8,
};

static const uint32_t codeKindSpan[CODE_KINDS] = {
	[CODE_BIOS] = DC_BIOS_SIZE,
	[CODE_RAM] = DC_RAM_MAX,
};

// Which memory an address's code lives in: the boot ROM in area 0 (whose upper half repeats the
// lower), or the RAM in area 3, by the address's 29 physical bits. Blocks are indexed by this kind and
// by their offset within it, so all mirrors of a memory map to one place.
int codeKindOf(struct DC* dc, uint32_t address) {
	(void) dc;
	if (address >= 0xE0000000) {
		return CODE_NONE;
	}
	uint32_t physical = address & 0x1FFFFFFF;
	switch (physical >> 26) {
	case 0:
		return (physical & 0x01FFFFFF) < DC_BIOS_SIZE ? CODE_BIOS : CODE_NONE;
	case 3:
		return CODE_RAM;
	default:
		return CODE_NONE;
	}
}

// The RAM's mask (16 MB, or a NAOMI's 32), as the machine the recompiler was made for has it: it's
// made again when the system changes (dcSetSystem())
static uint32_t codeRamMask = DC_RAM_SIZE - 1;

// Returns an address's offset within the memory backing its kind, folding mirrors together.
static uint32_t canonical(int kind, uint32_t address) {
	switch (kind) {
	case CODE_BIOS:
		return address & (DC_BIOS_SIZE - 1);
	case CODE_RAM:
		return address & codeRamMask;
	default:
		return address;
	}
}

// Where the code at an address is in the machine, or NULL.
static const uint8_t* codePointer(struct DC* dc, uint32_t address) {
	int kind = codeKindOf(dc, address);
	switch (kind) {
	case CODE_BIOS:
		return dc->bios + canonical(kind, address);
	case CODE_RAM:
		return dc->ram + canonical(kind, address);
	default:
		return NULL;
	}
}

// Makes compiled code leave at its next check; every instruction that calls out is followed by one.
// The CPU's modules work their next event out again at the next step.
static void yield(struct DC* dc) {
	dc->cpu.nextEvent = dc->cpu.cycles;
}

// Whether the frame the run loop runs has ended: a field of the video, or dcRunFrame()'s limit.
static bool frameOver(struct DC* dc) {
	return dc->holly.fields != dc->jit->fields || dc->cpu.cycles >= dc->limit;
}

// The CPU's mode, as block keys have it.
static bool userMode(struct DC* dc) {
	return !(dc->cpu.regs.sr & SH4_SR_MD);
}

// Blocks are found by key: the address, with the mode in its low bit.
static uint32_t hashBlock(uint32_t key) {
	return ((key ^ (key >> 16)) * 0x9E3779B1u >> 16) & (BLOCK_HASH_SIZE - 1);
}

// Returns the block starting at a key, or NULL.
static struct Block* findBlock(struct Jit* jit, uint32_t key) {
	struct Block* block = jit->hash[hashBlock(key)];
	for (; block; block = block->hashNext) {
		if (blockKey(block->pc, block->user) == key) {
			return block;
		}
	}
	return NULL;
}

// A valid block (not a careful copy) whose instructions run through pc, other than one starting
// there.
static const struct Block* blockWithin(struct Jit* jit, uint32_t pc, bool user) {
	for (uint32_t back = 1; back < MAX_BLOCK_INSTS && back * 2 <= pc; ++back) {
		const struct Block* block = findBlock(jit, blockKey(pc - back * 2, user));
		if (block && block->valid && !block->careful && block->end > pc) {
			return block;
		}
	}
	return NULL;
}

// A map with one byte per word of RAM, saying how compiled code depends on that word.
static uint8_t* codeMapFor(struct DC* dc, int kind) {
	return kind == CODE_RAM ? dc->ramCode : NULL;
}

enum {
	SPLIT_THRESHOLD = 2,
	// Shape changes up to this many frames apart still count together (arqGBA's figure).
	REWRITE_FRAMES = 1200,
};

// The rewrite counts for the 64 KB of RAM an offset is in, made the first time code is compiled
// there; NULL for memory that isn't RAM, or when there was no memory for them.
static struct SmcPage* smcPage(struct Jit* jit, int kind, uint32_t offset, bool make) {
	if (kind != CODE_RAM) {
		return NULL;
	}
	struct SmcPage** page = &jit->smc[offset >> SMC_PAGE_SHIFT];
	if (!*page && make) {
		*page = calloc(1, sizeof(**page));
	}
	return *page;
}

static uint32_t smcIndex(uint32_t offset) {
	return (offset & ((1u << SMC_PAGE_SHIFT) - 1)) >> 2;
}

// The word of code at an offset in RAM.
static uint32_t ramWord(struct DC* dc, uint32_t offset) {
	uint32_t word;
	memcpy(&word, dc->ram + (offset & (dc->ramMask & ~3u)), 4);
	return word;
}

// Notes the words a block covers as they are now, so a write that changes one can be told from one
// that writes what is there.
static void noteWords(struct Jit* jit, const struct Block* block) {
	for (uint32_t offset = block->start & ~3u; offset < block->stop; offset += 4) {
		struct SmcPage* page = smcPage(jit, block->codeKind, offset, true);
		if (page) {
			page->smcWord[smcIndex(offset)] = ramWord(jit->dc, offset);
		}
	}
}

// How a block depends on a word it covers: its bits are compiled in.
static void markWords(uint8_t* map, struct Block* block, uint32_t from, uint32_t to) {
	(void) block;
	for (uint32_t offset = from; offset < to; offset += 4) {
		map[offset >> 2] = CODE_MAP_BAKED;
		if (offset < 32) {
			// (RAM's start again after its end, for a run of stores checked at once: emitRunCheck())
			map[(codeRamMask + 1 + offset) >> 2] = CODE_MAP_BAKED;
		}
	}
}

// Blocks are also listed by the guest memory pages they cover, so a write can find the blocks it
// lands in without looking at all of them.
static void addPages(struct Jit* jit, struct Block* block) {
	int kind = block->codeKind;
	if (!jit->pages[kind]) {
		return;
	}
	for (uint32_t page = block->start >> PAGE_SHIFT; page <= (block->stop - 1) >> PAGE_SHIFT; ++page) {
		struct PageNode* node = malloc(sizeof(*node));
		node->block = block;
		node->next = jit->pages[kind][page];
		jit->pages[kind][page] = node;
	}
	uint8_t* map = codeMapFor(jit->dc, kind);
	if (map) {
		markWords(map, block, block->start & ~3u, block->stop);
	}
}

// Points jumps into a block that is going away back at their stubs, which look the target up.
static void unlinkIncoming(struct Block* block) {
	for (struct Link* link = block->incoming; link; link = link->nextIncoming) {
		backendPatchJump(link->site, link->stub);
		link->to = NULL;
	}
	block->incoming = NULL;
}

// Also takes a block that is going away off the lists of the blocks it jumps to.
static void removeOutgoing(struct Block* block) {
	for (int i = 0; i < block->outCount; ++i) {
		struct Link* link = &block->out[i];
		if (!link->to) {
			continue;
		}
		// Points the exit back at its stub, so a revived block links afresh.
		backendPatchJump(link->site, link->stub);
		struct Link** prev = &link->to->incoming;
		while (*prev && *prev != link) {
			prev = &(*prev)->nextIncoming;
		}
		if (*prev) {
			*prev = link->nextIncoming;
		}
		link->to = NULL;
	}
}

// Counts a block's code in its slot's bytes in use, or no longer.
static void countLive(struct Jit* jit, const struct Block* block, bool live) {
	if (!jit->slotCount || !block->entry || block->entry < jit->codeStart) {
		return;
	}
	struct CodeSlot* slot = &jit->slots[(size_t) (block->entry - jit->codeStart) / JIT_SLOT];
	uint64_t const bytes = live ? block->codeBytes : (slot->live < block->codeBytes ? slot->live : block->codeBytes);
	slot->live = live ? slot->live + bytes : slot->live - bytes;
	jit->liveBytes = live ? jit->liveBytes + bytes : jit->liveBytes - (jit->liveBytes < bytes ? jit->liveBytes : bytes);
	if (jit->liveBytes > jit->peakLiveBytes) {
		jit->peakLiveBytes = jit->liveBytes;
	}
}

// An empty lookup entry: no key a branch makes but ~0u, and that one reaches the miss path.
static void emptyLookup(struct Jit* jit, struct LookupEntry* entry) {
	entry->key = ~0u;
	entry->entry = jit->lookupMiss;
}

// Makes a block unreachable: no jump leads to it and no lookup finds it. Its code stays in place
// until its slot is reclaimed or the code memory flushed, since the CPU may be inside it.
static void removeBlock(struct Jit* jit, struct Block* block) {
	if (!block->valid) {
		return;
	}
	block->valid = false;
	if (block->mapped && (block->mappedPrev || jit->mappedBlocks == block)) {
		*(block->mappedPrev ? &block->mappedPrev->mappedNext : &jit->mappedBlocks) = block->mappedNext;
		if (block->mappedNext) {
			block->mappedNext->mappedPrev = block->mappedPrev;
		}
		block->mappedNext = block->mappedPrev = NULL;
	}
	countLive(jit, block, false);
	unlinkIncoming(block);
	removeOutgoing(block);
	if (block->twin) {
		removeBlock(jit, block->twin);
		block->twin->parent = NULL;
		block->twin = NULL;
	}
	uint32_t key = blockKey(block->pc, block->user);
	if (block->cached) {
		struct Block** prev = &jit->hash[hashBlock(key)];
		while (*prev && *prev != block) {
			prev = &(*prev)->hashNext;
		}
		if (*prev) {
			*prev = block->hashNext;
		}
		struct LookupEntry* entry = &jit->lookup[lookupHash(key)];
		if (entry->key == key && entry->entry == block->entry) {
			emptyLookup(jit, entry);
		}
		if (block->bytes) {
			uint32_t h = hashBlock(key);
			block->dormantNext = jit->dormant[h];
			jit->dormant[h] = block;
		}
	}
}

// Frees every block and list, for a flush or at shutdown.
static void freeAll(struct Jit* jit) {
	for (int kind = 0; kind < CODE_KINDS; ++kind) {
		if (!jit->pages[kind]) {
			continue;
		}
		for (uint32_t page = 0; page < jit->pageCount[kind]; ++page) {
			struct PageNode* node = jit->pages[kind][page];
			while (node) {
				struct PageNode* next = node->next;
				free(node);
				node = next;
			}
			jit->pages[kind][page] = NULL;
		}
	}
	struct Block* block = jit->allBlocks;
	while (block) {
		struct Block* next = block->allNext;
		free(block->sites);
		free(block->fastSites);
		free(block->bytes);
		free(block->out);
		free(block->entries);
		free(block);
		block = next;
	}
	jit->allBlocks = NULL;
	jit->mappedBlocks = NULL;
	memset(jit->hash, 0, sizeof(jit->hash));
	memset(jit->dormant, 0, sizeof(jit->dormant));
}

// A site is a place in a block's code that calls out to C, with the guest PC that goes with it.
// Compiled code keeps the PC nowhere, so a helper that needs it finds its site by its return
// address.
void jitRecordSite(struct Block* block, uint32_t offset, uint32_t pc, uint32_t at) {
	if (block->siteCount == block->siteCap) {
		block->siteCap = block->siteCap ? block->siteCap * 2 : 8;
		block->sites = realloc(block->sites, block->siteCap * sizeof(*block->sites));
	}
	block->sites[block->siteCount++] = (struct Site) { offset, pc, at };
}

void jitRecordFast(struct Block* block, const uint8_t* access, const uint8_t* slow) {
	if (block->fastCount == block->fastCap) {
		block->fastCap = block->fastCap ? block->fastCap * 2 : 8;
		block->fastSites = realloc(block->fastSites, block->fastCap * sizeof(*block->fastSites));
	}
	block->fastSites[block->fastCount++] = (struct FastSite) { (int32_t) (access - block->entry), (int32_t) (slow - block->entry) };
}

// Puts a block in its slot's lists, in the order of its body and of its cold code: always the last
// so far within a stretch, but a stretch laid out in another's room for bodies puts cold code below
// code already there (jit-layout.h). A block whose body is in the cold code (a careful copy) is found
// by that alone.
static void insertRange(struct Block*** list, size_t* count, size_t* cap, struct Block* block, bool cold) {
	if (*count == *cap) {
		*cap = *cap ? *cap * 2 : 256;
		*list = realloc(*list, *cap * sizeof(**list));
	}
	size_t at = *count;
	while (at && (cold ? (*list)[at - 1]->cold > block->cold : (*list)[at - 1]->entry > block->entry)) {
		--at;
	}
	memmove(&(*list)[at + 1], &(*list)[at], (*count - at) * sizeof(**list));
	(*list)[at] = block;
	++*count;
}

static void addRanges(struct Jit* jit, struct Block* block) {
	if (!block->cold || !backendColdSide(jit, block->entry)) {
		struct CodeSlot* slot = &jit->slots[(size_t) (block->entry - jit->codeStart) / JIT_SLOT];
		insertRange(&slot->hot, &slot->hotCount, &slot->hotCap, block, false);
	}
	if (block->cold) {
		struct CodeSlot* slot = &jit->slots[(size_t) (block->cold - jit->codeStart) / JIT_SLOT];
		insertRange(&slot->cold, &slot->coldCount, &slot->coldCap, block, true);
	}
}

// The block whose code (body or cold code) is the last to start at or below p in p's slot, or NULL
// (in the shared routines, below the slots, there is none).
static struct Block* blockHolding(struct Jit* jit, const uint8_t* p) {
	if (p < jit->codeStart || (size_t) (p - jit->codeStart) / JIT_SLOT >= (size_t) jit->slotCount) {
		return NULL;
	}
	struct CodeSlot* slot = &jit->slots[(size_t) (p - jit->codeStart) / JIT_SLOT];
	bool coldSide = slot->coldCount && backendColdSide(jit, p);
	struct Block** ranges = coldSide ? slot->cold : slot->hot;
	size_t lo = 0;
	size_t hi = coldSide ? slot->coldCount : slot->hotCount;
	if (!hi) {
		return NULL;
	}
	while (hi - lo > 1) {
		size_t mid = (lo + hi) / 2;
		if ((coldSide ? ranges[mid]->cold : ranges[mid]->entry) <= p) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return ranges[lo];
}

// Sets the PC (and where an exception taken now returns to) to their values at the site the current
// helper was called from.
static void syncSite(struct DC* dc) {
	struct Jit* jit = dc->jit;
	if (!dc->jitRunning || !dc->siteValid || !jit->allBlocks) {
		return;
	}
	dc->siteValid = false;
	uint8_t* ret = dc->siteReturn;
	struct SiteCacheEntry* cached = &jit->siteCache[((uintptr_t) ret >> 2) & (SITE_CACHE_SIZE - 1)];
	if (cached->ret == ret) {
		dc->cpu.regs.pc = cached->pc;
		dc->cpu.at = cached->at;
		return;
	}
	struct Block* block = blockHolding(jit, ret);
	if (!block) {
		return;
	}
	uint32_t offset = ret - block->entry;
	// Sites are recorded in code order.
	int first = 0;
	int last = block->siteCount - 1;
	while (first <= last) {
		int mid = (first + last) / 2;
		struct Site* site = &block->sites[mid];
		if (site->offset < offset) {
			first = mid + 1;
		} else if (site->offset > offset) {
			last = mid - 1;
		} else {
			dc->cpu.regs.pc = site->pc;
			dc->cpu.at = site->at;
			cached->ret = ret;
			cached->pc = site->pc;
			cached->at = site->at;
			return;
		}
	}
}

// For C code reached from compiled code that needs the guest PC to be right.
void jitSyncPc(struct DC* dc) {
	if (dc->jit) {
		syncSite(dc);
	}
}

// The boot ROM and RAM change only by stores, which the code map watches, or for the boot ROM not at
// all; a PC-relative load from them reads them as it runs, without the memory routines.
bool jitPlainRead(struct DC* dc, uint32_t address, int size, int32_t* offset) {
	if (address & (uint32_t) (size - 1)) {
		return false;
	}
	// (in a block from a page the MMU translates, only its own page, which the block's mapping holds)
	const struct Jit* jit = dc->jit;
	if (jit->compileMapped) {
		if ((address ^ jit->compilePc) & ~jit->compileOffset) {
			return false;
		}
		address += jit->compileDelta;
	}
	switch (codeKindOf(dc, address)) {
	case CODE_BIOS:
		if (offset) {
			*offset = (int32_t) (offsetof(struct DC, bios) + canonical(CODE_BIOS, address));
		}
		return true;
	case CODE_RAM:
		if (offset) {
			*offset = (int32_t) (offsetof(struct DC, ram) + canonical(CODE_RAM, address));
		}
		return true;
	default:
		return false;
	}
}

static void slotFailed(struct DC* dc, uint32_t branch);

// The instruction running now: its branch's, for a delay slot. (Where its code is, in a page the MMU
// translates.)
static uint32_t currentInstruction(struct DC* dc) {
	uint32_t at = dc->cpu.at, code, offset, data;
	return (dc->cpu.mmucr & 1) && dcJitCodeAddress(dc, at, &code, &offset, &data) ? code : at;
}

// The MMU's pages for compiled code (dc->jitMmuMap): for each 4 KB page of the guest's 4 GB that an
// access translated through the UTLB lately, its physical page with bit 0 for a privileged read and
// bit 1 for a privileged write that the UTLB lets through without an exception (bits 2 and 3: a user
// mode read and write, where the entry holds in user mode too). The MMU routines
// translate through it inline and count the UTLB search the exact CPU would make; anything the map
// doesn't hold goes the slow way, which translates through the UTLB itself and fills the map. Any
// change to the TLB, PTEH or MMUCR empties it.
enum { MMU_READ = 1, MMU_WRITE = 2, MMU_USER_READ = 4, MMU_USER_WRITE = 8 };

// Puts a block from a page the MMU translates on the list a TLB change looks through.
static void listMapped(struct Jit* jit, struct Block* block) {
	if (!block->mapped) {
		return;
	}
	block->mappedPrev = NULL;
	block->mappedNext = jit->mappedBlocks;
	if (jit->mappedBlocks) {
		jit->mappedBlocks->mappedPrev = block;
	}
	jit->mappedBlocks = block;
}

// The blocks from pages the MMU translates whose mapping a TLB change may have touched go (dormant, so
// they come back where the page is mapped the same again): those in the pages of each entry that
// changed, before or after, or the unshared ones when the ASID changed, or all of them when MMUCR.SV
// or AT did. The TLB, ASID and MMUCR are kept to compare against next time. (An ITLB entry the CPU
// copied from the UTLB, as it does on an ITLB miss, maps nothing the UTLB didn't.)
static bool touches(const struct Block* block, uint32_t address, uint32_t data) {
	static const uint32_t offsets[4] = { 0x3FF, 0xFFF, 0xFFFF, 0xFFFFF };
	if (!(data & 0x100)) {
		return false;
	}
	return !((block->pc ^ address) & block->pageMask & ~offsets[(data >> 6 & 2) | (data >> 4 & 1)] & 0xFFFFFC00u);
}

static bool inUtlb(const struct SH4* S, uint32_t address, uint32_t data) {
	for (int i = 0; i < 64; ++i) {
		if (S->utlb[i].address == address && S->utlb[i].data == data) {
			return true;
		}
	}
	return false;
}

static void dropMapped(struct DC* dc) {
	struct Jit* jit = dc->jit;
	const struct SH4* S = &dc->cpu;
	uint32_t changed[136][2];
	int count = 0;
	bool all = ((S->mmucr ^ jit->seenMmucr) & 0x101) != 0;
	bool asid = ((S->pteh ^ jit->seenAsid) & 0xFF) != 0;
	for (int i = 0; i < 68; ++i) {
		const struct SH4Tlb* e = i < 64 ? &S->utlb[i] : &S->itlb[i - 64];
		uint32_t* seen = jit->seenTlb[i];
		if (seen[0] == e->address && seen[1] == e->data) {
			continue;
		}
		if (i < 64 || !inUtlb(S, seen[0], seen[1])) {
			changed[count][0] = seen[0];
			changed[count++][1] = seen[1];
		}
		if (i < 64 || !inUtlb(S, e->address, e->data)) {
			changed[count][0] = e->address;
			changed[count++][1] = e->data;
		}
		seen[0] = e->address;
		seen[1] = e->data;
	}
	jit->seenMmucr = S->mmucr;
	jit->seenAsid = S->pteh & 0xFF;
	if (!count && !all && !asid) {
		return;
	}
	struct Block* block = jit->mappedBlocks;
	while (block) {
		struct Block* next = block->mappedNext;
		bool drop = all || (asid && !block->shared);
		for (int i = 0; i < count && !drop; ++i) {
			drop = touches(block, changed[i][0], changed[i][1]);
		}
		if (drop) {
			// (its careful copy, the next on the list perhaps, goes with it)
			while (next && next == block->twin) {
				next = next->mappedNext;
			}
			removeBlock(jit, block);
		}
		block = next;
	}
}

void jitTlbChanged(struct DC* dc) {
	struct Jit* jit = dc->jit;
	if (dc->jitMmuMap) {
		if (jit->mmuFilledCount > sizeof(jit->mmuFilled) / sizeof(jit->mmuFilled[0])) {
			memset(dc->jitMmuMap, 0, ((size_t) 1 << 20) * sizeof(uint32_t));
		} else {
			for (uint32_t i = 0; i < jit->mmuFilledCount; ++i) {
				dc->jitMmuMap[jit->mmuFilled[i]] = 0;
			}
		}
		jit->mmuFilledCount = 0;
	}
	// Code compiled with MMUCR.AT the other way goes.
	if ((bool) (dc->cpu.mmucr & 1) != jit->mmuCompiled) {
		jit->flushRequested = true;
	}
	dropMapped(dc);
}

// A slow access with MMUCR.AT set, which dcJitDataOk() passed: translated as the exact CPU does, and
// its page put in the map when the map can hold it (a page of 4 KB or more, to RAM). User mode's rights
// go in too where user mode would match the entry: filled in user mode, or a shared page, or with
// MMUCR.SV clear (privileged mode then matches ASIDs as user mode does).
static void mmuAccess(struct DC* dc, uint32_t* address, int size, bool write) {
	struct Jit* jit = dc->jit;
	uint32_t va = *address;
	uint32_t data = dcJitTranslate(dc, address, size, write);
	if (!data || !jit->mmuMemRoutines[0] || !((data >> 7 & 1) | (data >> 4 & 1)) || ((*address >> 26) & 7) != 3) {
		return;
	}
	if (!dc->jitMmuMap) {
		dc->jitMmuMap = calloc((size_t) 1 << 20, sizeof(uint32_t));
		if (!dc->jitMmuMap) {
			return;
		}
	}
	uint32_t page = va >> 12, pr = (data >> 5) & 3;
	if (!dc->jitMmuMap[page]) {
		if (jit->mmuFilledCount < sizeof(jit->mmuFilled) / sizeof(jit->mmuFilled[0])) {
			jit->mmuFilled[jit->mmuFilledCount] = page;
		}
		++jit->mmuFilledCount;
	}
	uint32_t bits = MMU_READ | ((pr & 1) && (data & 4) ? MMU_WRITE : 0);
	if (userMode(dc) || (data & 2) || !(dc->cpu.mmucr & 0x100)) {
		bits |= ((pr & 2) ? MMU_USER_READ : 0) | (pr == 3 && (data & 4) ? MMU_USER_WRITE : 0);
	}
	uint32_t old = dc->jitMmuMap[page];
	if (!((old ^ *address) & 0xFFFFF000u)) {
		bits |= old & 0xFu;
	}
	dc->jitMmuMap[page] = (*address & 0xFFFFF000u) | bits;
}

// Handles a compiled load or store that left the inline path. An access the exact CPU would take an
// exception for isn't made: compiled code leaves before the instruction (its branch, for a delay
// slot), taking off what it counted for them, and the exact CPU runs it again and takes the
// exception.
uint32_t jitSlowAccess(struct DC* dc, int kind, uint32_t address, uint32_t value) {
	struct SH4* S = &dc->cpu;
	int size = accessSize(kind);
	dc->siteValid = true;
	// (privileged, with MMUCR.AT clear, an aligned access can't fault: sh4DataWouldFault() is false)
	bool plain = (S->regs.sr & SH4_SR_MD) && !(S->mmucr & 1) && !(address & (uint32_t) (size - 1));
	if (!plain && !dcJitDataOk(dc, address, size, kind >= MEM_STORE32)) {
		syncSite(dc);
		uint32_t at = S->at;
		S->cycles -= dcJitOpClocks(dcJitOpId(dcJitFetch(dc, at)));
		if (S->regs.pc != at) {
			S->cycles -= dcJitOpClocks(dcJitOpId(dcJitFetch(dc, S->regs.pc)));
		}
		if (S->regs.pc != at) {
			slotFailed(dc, at);
		}
		dc->exitPc = blockKey(at, userMode(dc));
		dc->jitFault = true;
		++dc->jit->faults;
		dc->siteValid = false;
		return 0;
	}
	if (S->mmucr & 1) {
		mmuAccess(dc, &address, size, kind >= MEM_STORE32);
	}
	uint32_t result = 0;
	if (kind >= MEM_STORE32) {
		dcJitWrite(dc, address, size, value);
	} else {
		result = dcJitRead(dc, address, size);
	}
	// A register write can raise an interrupt the CPU takes before its next instruction, or reset the
	// machine.
	if (dcJitInterruptDue(dc) || dc->resetPending || dc->jit->flushRequested) {
		yield(dc);
	}
	dc->siteValid = false;
	return result;
}

// Throws all compiled code away and starts again from the bottom of the code memory.
void jitFlush(struct DC* dc) {
	struct Jit* jit = dc->jit;
	freeAll(jit);
	jit->mmuCompiled = dc->cpu.mmucr & 1;
	dc->jitFast = jit->mmuCompiled ? jit->fastMmu : jit->fast;
	for (int i = 0; i < jit->slotCount; ++i) {
		jit->slots[i].hotCount = 0;
		jit->slots[i].coldCount = 0;
		jit->slots[i].live = 0;
	}
	jit->liveBytes = 0;
	++jit->codeEpoch;
	for (int i = 0; i < LOOKUP_SIZE; ++i) {
		emptyLookup(jit, &jit->lookup[i]);
	}
	memset(dc->ramCode, 0, sizeof(dc->ramCode));
	jit->codeNext = jit->codeStart;
	backendReset(jit);
	memset(jit->siteCache, 0, sizeof(jit->siteCache));
	memset(jit->idleLoops, 0, sizeof(jit->idleLoops));
	memset(jit->idleCounts, 0, sizeof(jit->idleCounts));
	for (int i = 0; i < IDLE_LOOPS; ++i) {
		jit->idleLoopPc[i] = 1;
	}
	for (int i = 0; i < IDLE_COUNTS; ++i) {
		jit->idleCountPc[i] = 1;
	}
	memset(jit->idleCountSeen, 0, sizeof(jit->idleCountSeen));
	memset(jit->idleSpans, 0, sizeof(jit->idleSpans));
	memset(jit->idleHeads, 0, sizeof(jit->idleHeads));
	memset(jit->idleRejected, 0, sizeof(jit->idleRejected));
	++jit->idleSpanGen;
	jit->midResume = false;
	jit->irqReturn = ~0u;
	jit->carefulAtFlush = jit->carefulBytes;
	++jit->flushes;
}

static int slotOf(const struct Jit* jit, const uint8_t* p) {
	return (int) ((size_t) (p - jit->codeStart) / JIT_SLOT);
}

// Adds a block to those going away with a slot, once.
static void evictBlock(struct Jit* jit, struct Block* block) {
	if (block->evicting) {
		return;
	}
	if (jit->evictedCount == jit->evictedCap) {
		jit->evictedCap = jit->evictedCap ? jit->evictedCap * 2 : 1024;
		jit->evicted = realloc(jit->evicted, (size_t) jit->evictedCap * sizeof(*jit->evicted));
	}
	block->evicting = true;
	jit->evicted[jit->evictedCount++] = block;
}

// Takes a block going away off a slot's list it is on (one in another slot than the one reclaimed,
// with its careful copy or the block it copies).
static void dropRange(struct Block** list, size_t* count, const struct Block* block) {
	for (size_t i = 0; i < *count; ++i) {
		if (list[i] == block) {
			memmove(&list[i], &list[i + 1], (*count - i - 1) * sizeof(*list));
			--*count;
			return;
		}
	}
}

// Takes the blocks going away off the pages they were listed on, a page at a time, and marks the
// words they covered again from the blocks still there.
static void dropPages(struct Jit* jit) {
	jit->evictPageCount = 0;
	for (int i = 0; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		int kind = block->codeKind;
		if (!jit->pages[kind] || block->stop <= block->start) {
			continue;
		}
		for (uint32_t page = block->start >> PAGE_SHIFT; page <= (block->stop - 1) >> PAGE_SHIFT && page < jit->pageCount[kind]; ++page) {
			if (jit->evictPageCount == jit->evictPageCap) {
				jit->evictPageCap = jit->evictPageCap ? jit->evictPageCap * 2 : 256;
				jit->evictPages = realloc(jit->evictPages, (size_t) jit->evictPageCap * sizeof(*jit->evictPages));
			}
			jit->evictPages[jit->evictPageCount++] = (uint32_t) kind << 24 | page;
		}
	}
	for (int i = 0; i < jit->evictPageCount; ++i) {
		uint32_t const at = jit->evictPages[i];
		bool seen = false;
		for (int j = 0; j < i && !seen; ++j) {
			seen = jit->evictPages[j] == at;
		}
		if (seen) {
			continue;
		}
		int const kind = (int) (at >> 24);
		uint32_t const page = at & 0xFFFFFF;
		uint32_t const base = page << PAGE_SHIFT;
		uint32_t const top = base + (1 << PAGE_SHIFT);
		uint32_t from = top;
		uint32_t to = base;
		struct PageNode** prev = &jit->pages[kind][page];
		while (*prev) {
			struct PageNode* node = *prev;
			struct Block* block = node->block;
			if (block->evicting) {
				uint32_t f = block->start & ~3u;
				from = f < from ? (f < base ? base : f) : from;
				to = block->stop > to ? (block->stop > top ? top : block->stop) : to;
				*prev = node->next;
				free(node);
				continue;
			}
			prev = &node->next;
		}
		uint8_t* map = codeMapFor(jit->dc, kind);
		if (!map || from >= to) {
			continue;
		}
		memset(&map[from >> 2], 0, (to - from + 3) >> 2);
		for (struct PageNode* node = jit->pages[kind][page]; node; node = node->next) {
			uint32_t f = node->block->start & ~3u;
			uint32_t t = node->block->stop;
			f = f < from ? from : f;
			t = t > to ? to : t;
			if (f < t) {
				markWords(map, node->block, f, t);
			}
		}
	}
}

// Throws away every block with code in a slot, with its careful copy or the block it copies, so
// nothing leads into the slot any more and it can be laid out again. Jumps into those blocks from
// others are pointed back at their stubs, as when a block's code changes. The slot's lists hold
// all its blocks, removed ones too, so only those are looked at.
static void evictSlot(struct Jit* jit, int victim) {
	struct CodeSlot* const slot = &jit->slots[victim];
	jit->evictedCount = 0;
	for (size_t i = 0; i < slot->hotCount; ++i) {
		evictBlock(jit, slot->hot[i]);
	}
	for (size_t i = 0; i < slot->coldCount; ++i) {
		evictBlock(jit, slot->cold[i]);
	}
	int const inSlot = jit->evictedCount;
	// A block and its careful copy go together: each points at the other.
	for (int i = 0; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		if (block->twin) {
			evictBlock(jit, block->twin);
		}
		if (block->parent) {
			evictBlock(jit, block->parent);
		}
	}
	for (int i = 0; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		removeBlock(jit, block);
		// Off the dormant list it may wait on
		struct Block** prev = &jit->dormant[hashBlock(blockKey(block->pc, block->user))];
		while (*prev && *prev != block) {
			prev = &(*prev)->dormantNext;
		}
		if (*prev) {
			*prev = block->dormantNext;
		}
	}
	// The slot's lists empty, and those of the few blocks from other slots that go with them
	slot->hotCount = 0;
	slot->coldCount = 0;
	slot->live = 0;
	for (int i = inSlot; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		struct CodeSlot* other = &jit->slots[slotOf(jit, block->entry)];
		dropRange(other->hot, &other->hotCount, block);
		if (block->cold) {
			other = &jit->slots[slotOf(jit, block->cold)];
			dropRange(other->cold, &other->coldCount, block);
		}
	}
	dropPages(jit);
	for (int i = 0; i < jit->evictedCount; ++i) {
		struct Block* block = jit->evicted[i];
		if (block->allPrev) {
			block->allPrev->allNext = block->allNext;
		} else {
			jit->allBlocks = block->allNext;
		}
		if (block->allNext) {
			block->allNext->allPrev = block->allPrev;
		}
		free(block->sites);
		free(block->fastSites);
		free(block->bytes);
		free(block->out);
		free(block->entries);
		free(block);
	}
	// Whatever else still points into the slot's code
	uint8_t* const lo = jit->codeStart + (size_t) victim * JIT_SLOT;
	uint8_t* const hi = lo + JIT_SLOT;
	for (int i = 0; i < LOOKUP_SIZE; ++i) {
		uint8_t* entry = jit->lookup[i].entry;
		if (entry >= lo && entry < hi) {
			emptyLookup(jit, &jit->lookup[i]);
		}
	}
	memset(jit->siteCache, 0, sizeof(jit->siteCache));
	++jit->reclaims;
	++jit->codeEpoch;
	jit->evictedCount = 0;
}

// The code memory is full: the slot whose blocks still in use take the fewest bytes is emptied, as
// a game that keeps compiling leaves most of the code memory to blocks thrown away since. Neither
// the slot being filled nor that of a block whose careful copy is being compiled can go.
uint8_t* jitReclaimSlot(struct Jit* jit) {
	int const used = (int) ((size_t) (jit->freshNext - jit->codeStart) / JIT_SLOT);
	// ARQDC_NO_RECLAIM: a full code memory is flushed, to compare
	if (debug.noReclaim || used < 2 || used > jit->slotCount) {
		return NULL;
	}
	int pinned = -1;
	int pinnedCold = -1;
	if (jit->pinned) {
		pinned = slotOf(jit, jit->pinned->entry);
		pinnedCold = jit->pinned->cold ? slotOf(jit, jit->pinned->cold) : -1;
	}
	int victim = -1;
	for (int i = 0; i < used; ++i) {
		if (i == jit->currentSlot || i == pinned || i == pinnedCold) {
			continue;
		}
		if (victim < 0 || jit->slots[i].live < jit->slots[victim].live) {
			victim = i;
		}
	}
	if (victim < 0) {
		return NULL;
	}
	evictSlot(jit, victim);
	return jit->codeStart + (size_t) victim * JIT_SLOT;
}

size_t jitCodeUsed(struct DC* dc, size_t* size) {
	struct Jit* jit = dc->jit;
	if (size) {
		*size = jit ? jit->codeSize : 0;
	}
	// (past every stretch laid out: the bodies' cursor can be below cold code already there)
	return jit ? (size_t) ((jit->freshNext ? jit->freshNext : jit->codeNext) - jit->codeStart) : 0;
}

// Forgets what has been learned about which code rewrites itself, as after a reset.
void jitForgetRewrites(struct DC* dc) {
	struct Jit* jit = dc->jit;
	for (int i = 0; i < SMC_PAGES; ++i) {
		if (jit->smc[i]) {
			memset(jit->smc[i]->smcShapes, 0, sizeof(jit->smc[i]->smcShapes));
		}
	}
}

// Whether any block covers the page an address is in.
bool jitCovers(struct DC* dc, uint32_t address) {
	struct Jit* jit = dc->jit;
	int kind = codeKindOf(dc, address);
	if (!jit || !jit->pages[kind]) {
		return false;
	}
	return jit->pages[kind][canonical(kind, address) >> PAGE_SHIFT] != NULL;
}

// Removes the blocks whose instructions overlap [start, stop). Returns true if one of them holds
// currentOffset.
static bool removeBlocks(struct DC* dc, int kind, uint32_t start, uint32_t stop, uint32_t currentOffset) {
	struct Jit* jit = dc->jit;
	bool current = false;
	uint8_t* map = codeMapFor(dc, kind);
	for (uint32_t page = start >> PAGE_SHIFT; page <= (stop - 1) >> PAGE_SHIFT && page < jit->pageCount[kind]; ++page) {
		uint32_t base = page << PAGE_SHIFT;
		uint32_t top = base + (1 << PAGE_SHIFT);
		// The part of the page the dropped blocks covered.
		uint32_t dirtyFrom = top;
		uint32_t dirtyTo = base;
		struct PageNode** prev = &jit->pages[kind][page];
		while (*prev) {
			struct PageNode* node = *prev;
			struct Block* block = node->block;
			if (block->valid && block->start < stop && block->bodyStop > start) {
				if (currentOffset >= block->start && currentOffset < block->bodyStop) {
					current = true;
				}
				removeBlock(jit, block);
			}
			if (!block->valid) {
				uint32_t from = block->start & ~3u;
				if (from < dirtyFrom) {
					dirtyFrom = from < base ? base : from;
				}
				if (block->stop > dirtyTo) {
					dirtyTo = block->stop > top ? top : block->stop;
				}
				*prev = node->next;
				free(node);
				continue;
			}
			prev = &node->next;
		}
		// Words there stay marked while a remaining block still covers them.
		if (map && dirtyFrom < dirtyTo) {
			memset(&map[dirtyFrom >> 2], 0, (dirtyTo - dirtyFrom + 3) >> 2);
			for (struct PageNode* node = jit->pages[kind][page]; node; node = node->next) {
				uint32_t from = node->block->start & ~3u;
				uint32_t to = node->block->stop;
				from = from < dirtyFrom ? dirtyFrom : from;
				to = to > dirtyTo ? dirtyTo : to;
				if (from < to) {
					markWords(map, node->block, from, to);
				}
			}
		}
	}
	return current;
}

// Called when guest memory in [address, address + size) changes: the blocks compiled from it are
// removed. If the running block is one of them, compiled code is made to leave at its next check.
void jitInvalidate(struct DC* dc, uint32_t address, uint32_t size) {
	struct Jit* jit = dc->jit;
	int kind = codeKindOf(dc, address);
	if (!jit || !jit->pages[kind]) {
		return;
	}
	uint32_t start = canonical(kind, address);
	++jit->codeWrites;
	syncSite(dc);
	uint32_t current = dc->jitRunning ? canonical(kind, currentInstruction(dc)) : ~0u;
	if (removeBlocks(dc, kind, start, start + size, current) && dc->jitRunning) {
		// The running block changed under itself, so leave at the next instruction boundary.
		yield(dc);
	}
}

// Called when a store changes a RAM word the map marks. Rewrites are counted, and later compiles
// decide by that count: a word the game keeps rewriting gets a block of its own. A write of what is
// there already needs nothing done; anything else removes the blocks compiled from the word.
static void wordWritten(struct DC* dc, int kind, uint32_t address) {
	struct Jit* jit = dc->jit;
	uint8_t* map = codeMapFor(dc, kind);
	uint32_t offset = canonical(kind, address & ~3u);
	if (!map || !map[offset >> 2]) {
		return;
	}
	struct SmcPage* page = smcPage(jit, kind, offset, false);
	uint32_t index = smcIndex(offset);
	uint32_t now = ramWord(dc, offset);
	if (page && now == page->smcWord[index]) {
		return;
	}
	uint32_t old = page ? page->smcWord[index] : 0;
	++jit->codeWrites;
	syncSite(dc);
	if (page) {
		// A game reloading code here now and then isn't rewriting it as it runs.
		uint16_t frame = (uint16_t) dc->frames;
		if ((uint16_t) (frame - page->smcShapeFrame[index]) > REWRITE_FRAMES) {
			page->smcShapes[index] = 0;
		}
		page->smcShapeFrame[index] = frame;
		if (page->smcShapes[index] < 255) {
			++page->smcShapes[index];
		}
		page->smcWord[index] = now;
	}
	++jit->invalidations;
	if (debug.smcLog) {
		static int logged;
		if (logged++ < 30) {
			fprintf(stderr, "write %08X: %08X -> %08X\n", address, old, now);
		}
	}
	uint32_t current = dc->jitRunning ? canonical(kind, currentInstruction(dc)) : ~0u;
	if (removeBlocks(dc, kind, offset, offset + 4, current) && dc->jitRunning) {
		yield(dc);
	}
}

// Called for every write to a RAM word the code map marks: the exact CPU's, a DMA's, or compiled
// code's through the memory routines' slow path.
void jitCodeWritten(struct DC* dc, uint32_t address, int size) {
	if (!dc->jit) {
		return;
	}
	int kind = codeKindOf(dc, address);
	if (kind != CODE_RAM) {
		jitInvalidate(dc, address & ~3u, size < 4 ? 4 : (uint32_t) size);
		return;
	}
	for (uint32_t word = address & ~3u; word < address + (uint32_t) size; word += 4) {
		wordWritten(dc, kind, word);
	}
}

// Called from compiled stores, after the store, when the code map flags the word.
void jitHelperCodeWrite(struct DC* dc, uint32_t address) {
	dc->siteValid = true;
	syncSite(dc);
	wordWritten(dc, codeKindOf(dc, address), address);
	dc->siteValid = false;
}

// Enters a block in the hash table, and in the small direct-mapped table the dispatcher tries
// first.
static void registerBlock(struct Jit* jit, struct Block* block) {
	uint32_t key = blockKey(block->pc, block->user);
	uint32_t h = hashBlock(key);
	block->hashNext = jit->hash[h];
	jit->hash[h] = block;
	struct LookupEntry* entry = &jit->lookup[lookupHash(key)];
	entry->key = key;
	entry->entry = block->entry;
	addPages(jit, block);
	listMapped(jit, block);
}

// Whether the game keeps changing a word into other instructions as it runs.
static bool reshaped(struct Jit* jit, int kind, uint32_t address) {
	uint32_t offset = canonical(kind, address);
	struct SmcPage* page = smcPage(jit, kind, offset, false);
	return page && page->smcShapes[smcIndex(offset)] >= SPLIT_THRESHOLD;
}

// Rewritten code gets blocks of its own that are thrown away when it changes, as arqGBA's rewritten
// Thumb code does.
static bool alone(struct Jit* jit, int kind, uint32_t address) {
	return reshaped(jit, kind, address);
}

// A block whose code was copied away and back again doesn't need recompiling.
static struct Block* revive(struct DC* dc, uint32_t key, bool mapped, uint32_t delta) {
	struct Jit* jit = dc->jit;
	struct Block** prev = &jit->dormant[hashBlock(key)];
	for (; *prev; prev = &(*prev)->dormantNext) {
		struct Block* block = *prev;
		if (blockKey(block->pc, block->user) != key || block->mapped != mapped || block->delta != delta) {
			continue;
		}
		// A head's check left in a block that is no longer one would leave at its start forever.
		if (block->idleHead != jitIsIdleHead(jit, key)) {
			continue;
		}
		const uint8_t* code = codePointer(dc, block->pc + block->delta);
		if (!code || memcmp(code, block->bytes, block->bodyStop - block->start)) {
			continue;
		}
		*prev = block->dormantNext;
		block->valid = true;
		countLive(jit, block, true);
		noteWords(jit, block);
		registerBlock(jit, block);
		++jit->revived;
		return block;
	}
	return NULL;
}

// The block ends where a mirror or the memory would wrap, so its range stays contiguous.
static uint32_t mirrorMask(int kind) {
	return kind == CODE_RAM ? codeRamMask : codeKindSpan[kind] - 1;
}

// Decodes an instruction for compiling: what it is, its operands, and what the recompiler does with
// it.
void jitDecode(struct DC* dc, struct Inst* in, uint32_t address, uint16_t opcode, bool user, bool slot) {
	(void) dc;
	unsigned id = dcJitOpId(opcode);
	memset(in, 0, sizeof(*in));
	in->address = address;
	in->opcode = opcode;
	in->id = (uint8_t) id;
	in->flags = (uint8_t) dcJitOpFlags(id);
	in->clocks = (uint8_t) dcJitOpClocks(id);
	in->n = (opcode >> 8) & 15;
	in->m = (opcode >> 4) & 15;
	in->slot = slot;
	in->user = user;
	in->delayed = in->flags & SH4_F_DELAYED;
	int32_t simm = (int8_t) opcode;
	int32_t uimm = opcode & 0xFF;
	int32_t disp4 = opcode & 15;
	in->kind = I_EXEC;
	switch (id) {
	case SH4_OP_MOVI:
	case SH4_OP_ADDI:
	case SH4_OP_CMPIM:
		in->imm = simm;
		in->kind = I_ALU;
		break;
	case SH4_OP_ANDI:
	case SH4_OP_ORI:
	case SH4_OP_XORI:
	case SH4_OP_TSTI:
		in->imm = uimm;
		in->kind = I_ALU;
		break;
	case SH4_OP_MOVA:
		in->target = ((address + 4) & ~3u) + (uint32_t) uimm * 4;
		in->kind = I_ALU;
		break;
	case SH4_OP_MOV:
	case SH4_OP_MOVT:
	case SH4_OP_SWAPB:
	case SH4_OP_SWAPW:
	case SH4_OP_XTRCT:
	case SH4_OP_ADD:
	case SH4_OP_ADDC:
	case SH4_OP_ADDV:
	case SH4_OP_CMPEQ:
	case SH4_OP_CMPHS:
	case SH4_OP_CMPGE:
	case SH4_OP_CMPHI:
	case SH4_OP_CMPGT:
	case SH4_OP_CMPPZ:
	case SH4_OP_CMPPL:
	case SH4_OP_CMPSTR:
	case SH4_OP_DIV0S:
	case SH4_OP_DIV0U:
	case SH4_OP_DIV1:
	case SH4_OP_DMULS:
	case SH4_OP_DMULU:
	case SH4_OP_DT:
	case SH4_OP_EXTSB:
	case SH4_OP_EXTSW:
	case SH4_OP_EXTUB:
	case SH4_OP_EXTUW:
	case SH4_OP_MULL:
	case SH4_OP_MULSW:
	case SH4_OP_MULUW:
	case SH4_OP_NEG:
	case SH4_OP_NEGC:
	case SH4_OP_SUB:
	case SH4_OP_SUBC:
	case SH4_OP_SUBV:
	case SH4_OP_AND:
	case SH4_OP_NOT:
	case SH4_OP_OR:
	case SH4_OP_TST:
	case SH4_OP_XOR:
	case SH4_OP_ROTL:
	case SH4_OP_ROTR:
	case SH4_OP_ROTCL:
	case SH4_OP_ROTCR:
	case SH4_OP_SHAD:
	case SH4_OP_SHAL:
	case SH4_OP_SHAR:
	case SH4_OP_SHLD:
	case SH4_OP_SHLL:
	case SH4_OP_SHLR:
	case SH4_OP_SHLL2:
	case SH4_OP_SHLR2:
	case SH4_OP_SHLL8:
	case SH4_OP_SHLR8:
	case SH4_OP_SHLL16:
	case SH4_OP_SHLR16:
	case SH4_OP_CLRMAC:
	case SH4_OP_CLRS:
	case SH4_OP_CLRT:
	case SH4_OP_SETS:
	case SH4_OP_SETT:
	case SH4_OP_LDCGBR:
	case SH4_OP_LDSMACH:
	case SH4_OP_LDSMACL:
	case SH4_OP_LDSPR:
	case SH4_OP_NOP:
	case SH4_OP_OCBI:
	case SH4_OP_OCBP:
	case SH4_OP_OCBWB:
	case SH4_OP_STCGBR:
	case SH4_OP_STSMACH:
	case SH4_OP_STSMACL:
	case SH4_OP_STSPR:
	case SH4_OP_STCSR:
		in->kind = I_ALU;
		break;
	case SH4_OP_MOVWPC:
		in->target = address + 4 + (uint32_t) uimm * 2;
		in->size = 2;
		in->load = true;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVLPC:
		in->target = ((address + 4) & ~3u) + (uint32_t) uimm * 4;
		in->size = 4;
		in->load = true;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVBS:
	case SH4_OP_MOVBM:
	case SH4_OP_MOVBS0:
		in->size = 1;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVWS:
	case SH4_OP_MOVWM:
	case SH4_OP_MOVWS0:
		in->size = 2;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVLS:
	case SH4_OP_MOVLM:
	case SH4_OP_MOVLS0:
	case SH4_OP_MOVCAL:
	case SH4_OP_STCMGBR:
	case SH4_OP_STSMMACH:
	case SH4_OP_STSMMACL:
	case SH4_OP_STSMPR:
		in->size = 4;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVBL:
	case SH4_OP_MOVBP:
	case SH4_OP_MOVBL0:
		in->size = 1;
		in->load = true;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVWL:
	case SH4_OP_MOVWP:
	case SH4_OP_MOVWL0:
		in->size = 2;
		in->load = true;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVLL:
	case SH4_OP_MOVLP:
	case SH4_OP_MOVLL0:
	case SH4_OP_LDCMGBR:
	case SH4_OP_LDSMMACH:
	case SH4_OP_LDSMMACL:
	case SH4_OP_LDSMPR:
		in->size = 4;
		in->load = true;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVBS4:
		in->imm = disp4;
		in->size = 1;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVWS4:
		in->imm = disp4 * 2;
		in->size = 2;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVLS4:
		in->imm = disp4 * 4;
		in->size = 4;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVBL4:
		in->imm = disp4;
		in->size = 1;
		in->load = true;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVWL4:
		in->imm = disp4 * 2;
		in->size = 2;
		in->load = true;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVLL4:
		in->imm = disp4 * 4;
		in->size = 4;
		in->load = true;
		in->kind = I_MEM;
		break;
	case SH4_OP_MOVBSG:
	case SH4_OP_MOVWSG:
	case SH4_OP_MOVLSG:
	case SH4_OP_MOVBLG:
	case SH4_OP_MOVWLG:
	case SH4_OP_MOVLLG: {
		static const uint8_t sizes[3] = { 1, 2, 4 };
		unsigned which = (id - SH4_OP_MOVBSG) % 3;
		in->size = sizes[which];
		in->imm = uimm * in->size;
		in->load = id >= SH4_OP_MOVBLG;
		in->kind = I_MEM;
		break;
	}
	case SH4_OP_FMOVLD:
	case SH4_OP_FMOVLD0:
	case SH4_OP_FMOVLDP:
		in->load = true;
		in->size = 4;
		in->kind = I_FPU;
		break;
	case SH4_OP_FMOVST:
	case SH4_OP_FMOVSTM:
	case SH4_OP_FMOVST0:
		in->size = 4;
		in->kind = I_FPU;
		break;
	case SH4_OP_FMOV:
	case SH4_OP_FLDI0:
	case SH4_OP_FLDI1:
	case SH4_OP_FLDS:
	case SH4_OP_FSTS:
	case SH4_OP_LDSFPUL:
	case SH4_OP_STSFPUL:
	case SH4_OP_FSCHG:
	case SH4_OP_FRCHG:
	case SH4_OP_PREF:
	case SH4_OP_FABS:
	case SH4_OP_FNEG:
	case SH4_OP_FADD:
	case SH4_OP_FSUB:
	case SH4_OP_FMUL:
	case SH4_OP_FDIV:
	case SH4_OP_FCMPEQ:
	case SH4_OP_FCMPGT:
	case SH4_OP_FMAC:
	case SH4_OP_FSQRT:
	case SH4_OP_FLOAT:
	case SH4_OP_FTRC:
	case SH4_OP_FCNVSD:
	case SH4_OP_FCNVDS:
	case SH4_OP_FIPR:
	case SH4_OP_FTRV:
	case SH4_OP_FSCA:
	case SH4_OP_FSRRA:
		in->kind = I_FPU;
		break;
	case SH4_OP_BF:
	case SH4_OP_BT:
	case SH4_OP_BFS:
	case SH4_OP_BTS:
		in->target = address + 4 + (uint32_t) simm * 2;
		in->kind = I_BRANCH;
		break;
	case SH4_OP_BRA:
	case SH4_OP_BSR:
		in->target = address + 4 + ((uint32_t) ((int32_t) ((uint32_t) opcode << 20) >> 20) << 1);
		in->kind = I_BRANCH;
		break;
	case SH4_OP_BRAF:
	case SH4_OP_BSRF:
	case SH4_OP_JMP:
	case SH4_OP_JSR:
	case SH4_OP_RTS:
		in->kind = I_BRANCH;
		break;
	case SH4_OP_LDCSR:
	case SH4_OP_LDCMSR:
		in->kind = I_SYSTEM;
		break;
	case SH4_OP_ILLEGAL:
	case SH4_OP_RTE:
	case SH4_OP_TRAPA:
	case SH4_OP_SLEEP:
		in->kind = I_STEP;
		break;
	default:
		break;
	}
	// What is illegal here is the exact CPU's to raise: a privileged instruction in user mode, and
	// in a delay slot a branch or anything that reads the PC.
	if ((user && (in->flags & SH4_F_PRIV)) || (slot && (in->flags & (SH4_F_DELAYED | SH4_F_JUMP | SH4_F_PCREL)))) {
		in->kind = I_STEP;
	}
	if (debug.stepMask & (1 << in->kind)) {
		in->kind = I_STEP;
	}
}

// parent: for a block's careful copy, the block itself, whose instructions it compiles the same
// way.
static void idleSpan(struct Jit* jit, const struct Block* block, const struct Inst* last);
static void idleNominate(struct Jit* jit, uint32_t key);
static void idleHeadCount(struct Jit* jit, uint32_t pc, bool probe);

// A block's last unit: a branch, or what is left to the exact CPU or writes SR.
static bool endsBlock(const struct Inst* in) {
	return in->kind == I_BRANCH || in->kind == I_STEP || in->kind == I_SYSTEM;
}

// Whether a delayed branch's slot is compiled with it: what is compiled inline or run by
// jitHelperExecute. Anything else leaves the pair to the exact CPU.
static bool slotCompiled(const struct Inst* slot) {
	return slot->kind == I_ALU || slot->kind == I_MEM || slot->kind == I_EXEC || slot->kind == I_FPU;
}

static struct Block* compileBlock(struct DC* dc, uint32_t pc, bool user, const struct Block* parent) {
	bool careful = parent != NULL;
	uint32_t limit = careful ? parent->end : 0;
	struct Jit* jit = dc->jit;
	struct Inst insts[MAX_BLOCK_INSTS];
	// Where the code is: pc + delta, in a page that ends where the MMU's page does (offset), when it
	// translates pc
	uint32_t at, offset, data;
	if (!dcJitCodeAddress(dc, pc, &at, &offset, &data)) {
		return NULL;
	}
	bool mapped = (dc->cpu.mmucr & 1) && dcJitTranslated(pc);
	uint32_t delta = at - pc;
	if (careful && (parent->mapped != mapped || parent->delta != delta)) {
		return NULL;
	}
	int kind = codeKindOf(dc, at);
	uint32_t mask = mirrorMask(kind);
	int count = 0;
	uint32_t address = pc;
	// A delayed branch's slot follows it in the block, so there is always room for one more.
	while (count < MAX_BLOCK_INSTS - 1) {
		struct Inst* in = &insts[count];
		jitDecode(dc, in, address, dcJitFetch(dc, address + delta), user, false);
		++count;
		address += 2;
		if (in->kind == I_BRANCH && in->delayed) {
			struct Inst* slot = &insts[count];
			bool here = codeKindOf(dc, address + delta) == kind && !((address ^ pc) & ~mask) && !((address ^ pc) & ~offset);
			if (here) {
				jitDecode(dc, slot, address, dcJitFetch(dc, address + delta), user, true);
			}
			if (!here || !slotCompiled(slot)) {
				in->kind = I_STEP;
			} else {
				++count;
				address += 2;
			}
		}
		if (endsBlock(in)) {
			break;
		}
		if (codeKindOf(dc, address + delta) != kind || ((address ^ pc) & ~mask) || ((address ^ pc) & ~offset) || address == limit) {
			break;
		}
		if (!careful && (address & 3) == 0 && (alone(jit, kind, address + delta) || alone(jit, kind, address + delta - 4))) {
			break;
		}
	}
	uint32_t end = pc + (uint32_t) count * 2;

	struct Block* block = calloc(1, sizeof(*block));
	if (!block) {
		return NULL;
	}
	block->pc = pc;
	block->end = end;
	block->user = user;
	block->mapped = mapped;
	block->delta = delta;
	block->shared = (data & 2) != 0;
	block->pageMask = ~offset;
	block->careful = careful;
	block->count = count;
	block->codeKind = kind;
	block->start = canonical(kind, at);
	block->bodyStop = block->start + (uint32_t) count * 2;
	block->stop = block->bodyStop;
	noteWords(jit, block);
	block->valid = true;
	block->idleHead = jitIsIdleHead(jit, blockKey(pc, user));
	if (careful) {
		block->entries = calloc((size_t) count, sizeof(*block->entries));
	}

	// A full code memory reclaims a slot to make room, but not the one the block this copies is in.
	jit->pinned = parent;
	jit->compileMapped = mapped;
	jit->compilePc = pc;
	jit->compileDelta = delta;
	jit->compileOffset = offset;
	bool const compiled = backendCompile(jit, block, insts, count);
	jit->compileMapped = false;
	jit->pinned = NULL;
	if (!compiled) {
		free(block->sites);
		free(block->fastSites);
		free(block->out);
		free(block->entries);
		free(block);
		return NULL;
	}
	int last = count - 1;
	if (last > 0 && insts[last].slot) {
		--last;
	}
	// (no waiting loops looked for in a mapped page: they peek at memory by the addresses they read)
	if (!mapped) {
		idleSpan(jit, block, &insts[last]);
	}
	addRanges(jit, block);
	countLive(jit, block, true);
	block->allNext = jit->allBlocks;
	block->allPrev = NULL;
	if (jit->allBlocks) {
		jit->allBlocks->allPrev = block;
	}
	jit->allBlocks = block;
	if (careful) {
		// A careful copy is reached only from its block's checks, but is thrown away with the code
		// like any block.
		addPages(jit, block);
	} else {
		block->cached = true;
		if (kind == CODE_RAM) {
			block->bytes = malloc(block->bodyStop - block->start);
			if (block->bytes) {
				memcpy(block->bytes, codePointer(dc, at), block->bodyStop - block->start);
			}
		}
		registerBlock(jit, block);
	}
	++jit->compiled;
	if (debug.dumpDir) {
		char path[512];
		snprintf(path, sizeof(path), "%s/%08X%s%s.bin", debug.dumpDir, pc, user ? "u" : "p", careful ? "c" : "");
		FILE* f = fopen(path, "wb");
		if (f) {
			const uint8_t* stop = block->cold && backendColdSide(jit, block->entry) ? jit->coldNext : jit->codeNext;
			fwrite(block->entry, 1, (size_t) (stop - block->entry), f);
			fclose(f);
		}
	}
	return block;
}

// With ARQDC_PERFMAP set, writes each piece of compiled code's address and name to a perf map
// file, so a profile shows guest blocks by address.
void jitNameCode(const void* start, const void* end, const char* name) {
	FILE* const map = debug.perfMap;
	if (map && end > start) {
		fprintf(map, "%lx %lx %s\n", (unsigned long) (uintptr_t) start, (unsigned long) ((const uint8_t*) end - (const uint8_t*) start), name);
		fflush(map);
	}
}

// A block's two pieces: its body and its cold part.
void jitNameBlock(const struct Block* block, const void* bodyEnd, const void* cold, const void* end) {
	char name[32];
	snprintf(name, sizeof(name), "b%08X%s%s", block->pc, block->user ? "u" : "p", block->careful ? "c" : "");
	jitNameCode(block->entry, bodyEnd, name);
	strcat(name, ".cold");
	jitNameCode(cold, end, name);
}

enum {
	// Times a block's start is stepped through before it's compiled (arqGBA's figure).
	COMPILE_AFTER = 2,
	// The same once the frame has used up its time for compiling, on hosts that budget it (arqGBA's
	// 3DS build; none of arqDC's yet).
	COMPILE_AFTER_BUSY = 4,
};

// Whether compiling has used up its time in this frame.
static bool compileBusy(void) {
	return false;
}

// Times a block's start is stepped through before it's compiled, as things are.
static int compileAfter(void) {
	return compileBusy() ? COMPILE_AFTER_BUSY : COMPILE_AFTER;
}

// Returns the block for a PC: an existing one, one brought back unchanged from before a rewrite, or
// a new one.
static struct Block* getBlock(struct DC* dc, uint32_t pc, bool user) {
	struct Jit* jit = dc->jit;
	uint32_t key = blockKey(pc, user);
	// (a block from a page the MMU translates holds while its page is mapped where it was; else it goes,
	// for one from where the page is now)
	uint32_t at, offset, data;
	if (!dcJitCodeAddress(dc, pc, &at, &offset, &data)) {
		return NULL;
	}
	bool mapped = (dc->cpu.mmucr & 1) && dcJitTranslated(pc);
	struct Block* block = findBlock(jit, key);
	if (block && (block->mapped != mapped || block->delta != at - pc)) {
		removeBlock(jit, block);
		block = NULL;
	}
	if (block) {
		return block;
	}
	block = revive(dc, key, mapped, at - pc);
	if (block) {
		return block;
	}
	// Code met for the first times is stepped through, and compiled when it comes round again: much
	// of what a game runs as it loads runs once, and compiling costs as much as stepping through a
	// block a hundred times. The exact CPU then steps to the end of the block without looking each
	// instruction up.
	uint8_t* seen = &jit->seenCount[lookupHash(key)];
	if (*seen < compileAfter()) {
		++*seen;
		++jit->deferred;
		jit->coldPc = pc;
		jit->coldUser = user;
		jit->coldLeft = MAX_BLOCK_INSTS;
		return NULL;
	}
	block = compileBlock(dc, pc, user, NULL);
	if (!block) {
		++jit->flushReasons[1];
		jitFlush(dc);
		block = compileBlock(dc, pc, user, NULL);
	}
	return block;
}

enum {
	// Events that fall inside a block, within CAREFUL_FRAMES frames, before it gets a careful copy,
	// and the share of the code memory careful copies may take between flushes (arqGBA's figures).
	CAREFUL_AFTER = 8,
	CAREFUL_FRAMES = 60,
	CAREFUL_SHARE = 3,
};

// Whether careful copies have taken their share of the code memory since it was last emptied.
static bool carefulFull(const struct Jit* jit) {
	return jit->carefulBytes - jit->carefulAtFlush > jit->codeSize / CAREFUL_SHARE;
}

// Returns a block's careful copy, compiled the first time one of its checks fires, or NULL if
// there's no room before the next flush.
static struct Block* twinOf(struct DC* dc, struct Block* block) {
	if (block->twin && !block->twin->valid) {
		block->twin->parent = NULL;
		block->twin = NULL;
	}
	if (!block->twin) {
		block->twin = compileBlock(dc, block->pc, block->user, block);
		if (block->twin) {
			block->twin->parent = block;
		}
	}
	return block->twin;
}

// Patches a block's exit to jump straight to its target, now that the target exists.
static void linkExit(struct Jit* jit, struct Link* link, struct Block* target) {
	(void) jit;
	if (!link->from->valid || link->to || !target->valid) {
		return;
	}
	if (link->careful && (link->index >= target->count || !target->entries[link->index])) {
		return;
	}
	link->to = target;
	link->nextIncoming = target->incoming;
	target->incoming = link;
	backendPatchJump(link->site, link->careful ? target->entries[link->index] : target->entry);
}

// Whether there is memory at a PC to compile from: the boot ROM or RAM, at an address the CPU can
// fetch from in its mode.
static bool compilable(struct DC* dc, uint32_t pc, bool user) {
	if ((pc & 1) || (user && pc >= 0x80000000)) {
		return false;
	}
	// With MMUCR.AT set, all code is the exact CPU's where the backend has no MMU routines; code at an
	// address the MMU translates is compiled from where its page is mapped now, if the fetch wouldn't
	// take an exception.
	if (dc->cpu.mmucr & 1) {
		uint32_t offset, data;
		if (!dc->jit->mmuMemRoutines[0] || !dcJitCodeAddress(dc, pc, &pc, &offset, &data)) {
			return false;
		}
	}
	return codeKindOf(dc, pc) != CODE_NONE;
}

// Compiled code assumes nothing waits at the instruction boundary it starts at: no interrupt to
// take, no reset, the CPU awake.
static bool compiledMayRun(struct DC* dc, uint32_t pc, bool user) {
	return !dc->cpu.sleeping && !dc->resetPending && !dcJitInterruptDue(dc) && compilable(dc, pc, user);
}

// One instruction on the exact CPU, with the events around it. An interrupt it takes comes back to
// where it was taken: compiled code is not compiled from there when the CPU gets back (jitRunLoop).
static void step(struct DC* dc) {
	struct SH4* S = &dc->cpu;
	uint32_t spc = S->regs.spc;
	bool blocked = S->regs.sr & SH4_SR_BL;
	dcJitStep(dc);
	if (!blocked && (S->regs.sr & SH4_SR_BL) && S->regs.spc != spc && S->regs.pc - S->regs.vbr - 0x600 < 0x100) {
		dc->jit->irqReturn = S->regs.spc;
	}
}

// Idle loops.

// What a waiting loop may read: RAM and the boot ROM, whose contents only the CPU and DMA change.
static bool idleReadable(struct DC* dc, uint32_t address, int size) {
	(void) size;
	return codeKindOf(dc, address) != CODE_NONE;
}

static uint32_t idlePeek(struct DC* dc, uint32_t address, int size) {
	int kind = codeKindOf(dc, address);
	const uint8_t* p = (kind == CODE_RAM ? dc->ram : dc->bios) + canonical(kind, address);
	switch (size) {
	case 4: {
		uint32_t v;
		memcpy(&v, p, 4);
		return v;
	}
	case 2: {
		uint16_t v;
		memcpy(&v, p, 2);
		return v;
	}
	default:
		return *p;
	}
}

static bool idleOverlaps(const struct IdleRead* a, uint32_t address, int size) {
	return address < a->address + (uint32_t) a->size && a->address < address + (uint32_t) size;
}

// Each time round's reads and writes, in order; the two times round must match.
static void idleLog(struct DC* dc, uint32_t address, int size, uint32_t value, bool write) {
	struct Jit* jit = dc->jit;
	int lap = jit->idleLap - 1;
	if (lap < 0) {
		return;
	}
	if (jit->idleAccesses[lap] == IDLE_ACCESSES) {
		jit->idleBad = true;
		return;
	}
	jit->idleAccess[lap][jit->idleAccesses[lap]++] = (struct IdleAccess) { address & (uint32_t) -size, value, size, write };
}

void jitIdleRead(struct DC* dc, uint32_t address, int size, uint32_t value) {
	if (!idleReadable(dc, address, size)) {
		dc->jit->idleBad = true;
		return;
	}
	// The boot ROM doesn't change.
	if (codeKindOf(dc, address) == CODE_RAM) {
		idleLog(dc, address, size, value, false);
	}
}

// Writes go to RAM.
void jitIdleWrite(struct DC* dc, uint32_t address, uint32_t value, int size) {
	if (codeKindOf(dc, address) != CODE_RAM) {
		dc->jit->idleBad = true;
		return;
	}
	if (size < 4) {
		value &= (1u << (size * 8)) - 1;
	}
	idleLog(dc, address, size, value, true);
}

void jitIdleOther(struct DC* dc) {
	if (dc->jit) {
		dc->jit->idleBad = true;
	}
}

// From the second time round: what it reads without having written it first, to check on arrival,
// and what each address it writes is left holding, to write when skipping.
static bool idleSummarize(struct Jit* jit, struct IdleLoop* loop) {
	const struct IdleAccess* log = jit->idleAccess[1];
	int count = jit->idleAccesses[1];
	loop->reads = 0;
	loop->writes = 0;
	for (int i = 0; i < count; ++i) {
		struct IdleRead access = { log[i].address, log[i].value, log[i].size };
		if (log[i].write) {
			int w = 0;
			while (w < loop->writes && !(loop->write[w].address == access.address && loop->write[w].size == access.size)) {
				++w;
			}
			for (int o = 0; o < loop->writes; ++o) {
				// A narrower or wider write over another would need the two merged, which isn't
				// handled.
				if (o != w && idleOverlaps(&loop->write[o], access.address, access.size)) {
					return false;
				}
			}
			if (w == loop->writes) {
				if (loop->writes == IDLE_READS) {
					return false;
				}
				++loop->writes;
			}
			loop->write[w] = access;
			continue;
		}
		bool own = false;
		for (int w = 0; w < loop->writes && !own; ++w) {
			own = idleOverlaps(&loop->write[w], access.address, access.size);
		}
		if (own) {
			continue;
		}
		if (loop->reads == IDLE_READS) {
			return false;
		}
		loop->read[loop->reads++] = access;
	}
	return true;
}

// What a time round depends on: the registers, but for the other bank and those an exception saves
// to (SSR, SPC, SGR, DBR), which an interrupt taken between times round changes and which only
// the instructions idleHiddenOp names see.
static void idleCapture(struct DC* dc, struct IdleState* s) {
	memcpy(&s->regs, &dc->cpu.regs, sizeof(s->regs));
	memset(s->regs.rbank, 0, sizeof(s->regs.rbank));
	s->regs.ssr = s->regs.spc = s->regs.sgr = s->regs.dbr = 0;
}

// STC and LDC of the other bank's registers, SSR, SPC, SGR and DBR, and RTE: a loop with one isn't
// taken for a waiting loop.
static bool idleHiddenOp(uint16_t op) {
	switch (op & 0xF08F) {
	case 0x0082:
	case 0x4083:
	case 0x408E:
	case 0x4087:
		return true;
	}
	switch (op & 0xF0FF) {
	case 0x0032: case 0x0042: case 0x003A: case 0x00FA:
	case 0x4033: case 0x4043: case 0x4032: case 0x40F2:
	case 0x403E: case 0x404E: case 0x403A: case 0x40FA:
	case 0x4037: case 0x4047: case 0x4036: case 0x40F6:
		return true;
	}
	return op == 0x002B;
}

static uint32_t idleHash(const struct IdleState* s) {
	uint32_t words[sizeof(*s) / 4];
	memcpy(words, s, sizeof(words));
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < sizeof(*s) / 4; ++i) {
		h = (h ^ words[i]) * 16777619u;
	}
	return h;
}

// Skips the times round that end before the next event: their writes are made and their cycles
// counted.
static void idleSkip(struct DC* dc, const struct IdleLoop* loop) {
	struct SH4* S = &dc->cpu;
	int64_t room = (int64_t) (S->nextEvent - S->cycles);
	if (room <= loop->period) {
		return;
	}
	for (int i = 0; i < loop->writes; ++i) {
		const struct IdleRead* w = &loop->write[i];
		dcJitWrite(dc, w->address, w->size, w->value);
	}
	int64_t add = (room - 1) / loop->period * loop->period;
	S->cycles += (uint64_t) add;
}

// Goes round from here twice with the exact CPU; it's a loop if the two times round match.
static void idleProbe(struct DC* dc, const struct IdleState* start) {
	struct Jit* jit = dc->jit;
	struct SH4* S = &dc->cpu;
	uint32_t runs = dc->eventRuns;
	uint64_t from = S->cycles;
	int32_t period = 0;
	bool user = userMode(dc);
	struct IdleState now;
	jit->idleLap = 1;
	jit->idleAccesses[0] = 0;
	jit->idleAccesses[1] = 0;
	jit->idleBad = false;
	dc->idleProbing = true;
	bool found = false;
	int indirect = 0;
	for (int i = 0; i < IDLE_PROBE_STEPS && !jit->idleBad; ++i) {
		uint16_t op = (uint16_t) dcJitFetch(dc, S->regs.pc);
		if (idleHiddenOp(op)) {
			jit->idleBad = true;
			break;
		}
		if (jit->idleLap == 2) {
			unsigned id = dcJitOpId(op);
			indirect += id == SH4_OP_JMP || id == SH4_OP_JSR || id == SH4_OP_RTS || id == SH4_OP_BRAF || id == SH4_OP_BSRF;
		}
		step(dc);
		if (dc->eventRuns != runs || S->sleeping || dc->resetPending || ((S->regs.sr ^ start->regs.sr) & (SH4_SR_MD | SH4_SR_RB | SH4_SR_BL))) {
			break;
		}
		if (!compilable(dc, S->regs.pc, user)) {
			break;
		}
		if (S->regs.pc != start->regs.pc) {
			continue;
		}
		idleCapture(dc, &now);
		if (memcmp(&now, start, sizeof(now))) {
			continue;
		}
		if (jit->idleLap == 1) {
			period = (int32_t) (S->cycles - from);
			from = S->cycles;
			jit->idleLap = 2;
			continue;
		}
		// A loop with no indirect branch costs compiled code little to go round, less than leaving
		// for the run loop after each event would.
		found = !jit->idleBad && indirect && (int32_t) (S->cycles - from) == period && jit->idleAccesses[0] == jit->idleAccesses[1];
		for (int a = 0; a < jit->idleAccesses[0] && found; ++a) {
			const struct IdleAccess* x = &jit->idleAccess[0][a];
			const struct IdleAccess* y = &jit->idleAccess[1][a];
			found = x->address == y->address && x->value == y->value && x->size == y->size && x->write == y->write;
		}
		break;
	}
	dc->idleProbing = false;
	jit->idleLap = 0;
	uint32_t hash = idleHash(start);
	unsigned slot = hash & 255;
	struct IdleLoop* loop = &jit->idleLoops[jit->idleNext];
	// One that reads or writes more than a loop's summary holds backs off like one not found.
	if (found && period > 0 && !idleSummarize(jit, loop)) {
		loop->valid = false;
		jit->idleLoopPc[loop - jit->idleLoops] = 1;
		found = false;
	}
	if (!found || period <= 0) {
		if (jit->idleSeen[slot].fails < 6) {
			++jit->idleSeen[slot].fails;
		}
		jit->idleSeen[slot].wait = (uint8_t) ((1 << jit->idleSeen[slot].fails) - 1);
		return;
	}
	jit->idleSeen[slot].fails = 0;
	jit->idleNext = (jit->idleNext + 1) % IDLE_LOOPS;
	loop->valid = true;
	loop->start = *start;
	jit->idleLoopPc[loop - jit->idleLoops] = start->regs.pc;
	jit->idleLoopHash[loop - jit->idleLoops] = hash;
	loop->period = period;
	// A loop found where compiled code doesn't stop (one that waits in the functions it calls, out of
	// its span, where the events land) becomes a head: compiled code then stops at its start for the
	// skip after each event.
	uint32_t key = blockKey(start->regs.pc, user);
	if (!jitIsIdleHead(jit, key)) {
		idleNominate(jit, key);
	}
}

bool jitIsIdleHead(const struct Jit* jit, uint32_t key) {
	for (int i = 0; i < IDLE_HEADS; ++i) {
		if (jit->idleHeads[i].key == key) {
			return true;
		}
	}
	return false;
}

// When recompiled, a block takes on or drops the start of an idle loop's head.
static void idleRecompile(struct Jit* jit, uint32_t key) {
	struct Block* block = findBlock(jit, key);
	if (block) {
		removeBlock(jit, block);
	}
}

// Counted waits (struct IdleCount).

// How many values in a row from x, going by step (1 or -1), compare to `test` as x does, up to
// 1 << 32.
static uint64_t idleCountRun(const struct IdleCountTest* t, uint32_t x, uint32_t step) {
	const uint64_t all = 1ull << 32;
	if (t->equal) {
		if (x == t->with) {
			return 1;
		}
		return step == 1 ? (uint32_t) (t->with - x) : (uint32_t) (x - t->with);
	}
	uint64_t u = t->sign ? x ^ 0x80000000u : x;
	uint64_t th = t->threshold;
	if (th == 0 || th == all) {
		return all;
	}
	if (u >= th) {
		return step == 1 ? 0xFFFFFFFFu - u + 1 : u - th + 1;
	}
	return step == 1 ? th - u : u + 1;
}

static bool idleCountSide(const struct IdleCountTest* t, uint32_t x) {
	if (t->equal) {
		return x == t->with;
	}
	uint64_t u = t->sign ? x ^ 0x80000000u : x;
	return u >= t->threshold;
}

// A comparison of the count at x with a value that stays put: equal (tst, dt, cmp/eq), or one of
// the ordered ones as a threshold on one side of which the count is.
static bool idleCountCompare(struct IdleCount* cl, uint32_t base, uint32_t x, bool equal, bool sign, uint64_t threshold, uint32_t with) {
	if (cl->tests == IDLE_COUNT_TESTS) {
		return false;
	}
	struct IdleCountTest* t = &cl->test[cl->tests++];
	t->equal = equal;
	t->sign = sign;
	t->offset = x - base;
	t->with = with;
	t->threshold = threshold;
	t->side = idleCountSide(t, x);
	return true;
}

// Follows the count through the second time round's instructions: false at any use of it other
// than copying it, adding a constant, keeping it in its word, or comparing it with a fixed value.
static bool idleCountFollow(struct Jit* jit, struct IdleCount* cl, int steps, uint32_t base, bool hasMemory) {
	uint16_t taint = cl->mask;
	cl->tests = 0;
	for (int i = 0; i < steps; ++i) {
		uint16_t op = jit->idleCountStep[i].op;
		const uint32_t* r = jit->idleCountStep[i].r;
		int n = (op >> 8) & 15;
		int m = (op >> 4) & 15;
		bool tn = taint >> n & 1;
		bool tm = taint >> m & 1;
		bool t0 = taint & 1;
		// The reads and writes of this instruction, and whether one is of the count's word.
		bool atCount = false;
		bool other = false;
		for (int a = jit->idleCountStep[i].from; a < jit->idleCountStep[i].to; ++a) {
			const struct IdleAccess* x = &jit->idleAccess[1][a];
			if (hasMemory && x->address < cl->memory + 4 && cl->memory < x->address + (uint32_t) x->size) {
				if (x->address != cl->memory || x->size != 4) {
					return false;
				}
				atCount = true;
			} else {
				other = true;
			}
		}
		if (atCount && other) {
			return false;
		}
		unsigned hi = op >> 12;
		unsigned lo = op & 15;
		if (hi == 0x6 && lo == 0x3) {
			// MOV Rm,Rn
			taint = (uint16_t) ((taint & ~(1u << n)) | (tm << n));
		} else if (hi == 0x7 || (hi == 0x8 && (n == 0x9 || n == 0xB || n == 0xD || n == 0xF)) || hi == 0xA || hi == 0xB) {
			// ADD #imm,Rn; BT, BF, BRA, BSR, which read no register.
		} else if (hi == 0xE || hi == 0x9) {
			// MOV #imm,Rn; MOV.W @(disp,PC),Rn: a value that stays put.
			taint = (uint16_t) (taint & ~(1u << n));
		} else if (hi == 0x3 && lo == 0xC) {
			// ADD Rm,Rn
			if (tm) {
				return false;
			}
		} else if ((op & 0xF0FF) == 0x4010) {
			// DT Rn
			if (tn && !idleCountCompare(cl, base, r[n] - 1, true, false, 0, 0)) {
				return false;
			}
		} else if (hi == 0x2 && lo == 0x8) {
			// TST Rm,Rn: only of the count with itself.
			if (tn || tm) {
				if (n != m || !idleCountCompare(cl, base, r[n], true, false, 0, 0)) {
					return false;
				}
			}
		} else if ((op & 0xFF00) == 0x8800) {
			// CMP/EQ #imm,R0
			if (t0 && !idleCountCompare(cl, base, r[0], true, false, 0, (uint32_t) (int8_t) (op & 0xFF))) {
				return false;
			}
		} else if (hi == 0x3 && (lo == 0x0 || lo == 0x2 || lo == 0x3 || lo == 0x6 || lo == 0x7)) {
			// CMP/EQ, CMP/HS, CMP/GE, CMP/HI, CMP/GT Rm,Rn: Rn against Rm.
			if (tn && tm) {
				return false;
			}
			if (tn || tm) {
				uint32_t x = tn ? r[n] : r[m];
				uint32_t with = tn ? r[m] : r[n];
				bool sign = lo == 0x3 || lo == 0x7;
				uint64_t w = sign ? with ^ 0x80000000u : with;
				// Rn >= Rm, Rn > Rm (Rn >= Rm + 1) with the count as Rn; Rm >= Rn (Rn < Rm + 1) or
				// Rm > Rn (Rn < Rm) with it as Rm.
				bool strict = lo == 0x6 || lo == 0x7;
				uint64_t th = tn ? w + strict : w + !strict;
				if (!idleCountCompare(cl, base, x, lo == 0x0, sign, th, with)) {
					return false;
				}
			}
		} else if ((op & 0xF0FF) == 0x4011 || (op & 0xF0FF) == 0x4015) {
			// CMP/PZ, CMP/PL Rn
			if (tn && !idleCountCompare(cl, base, r[n], false, true, (op & 0xFF) == 0x11 ? 0x80000000u : 0x80000001u, 0)) {
				return false;
			}
		} else if ((hi == 0x6 && (lo == 0x2 || lo == 0x6)) || hi == 0x5 || (hi == 0x0 && lo == 0xE) || hi == 0xD || (op & 0xFF00) == 0xC600) {
			// MOV.L loads: @Rm, @Rm+, @(disp,Rm), @(R0,Rm), @(disp,PC), @(disp,GBR) into R0. The
			// address mustn't come from the count; what's loaded is it when it's from its word.
			bool viaM = hi == 0x6 || hi == 0x5 || hi == 0x0;
			if ((viaM && tm) || (hi == 0x0 && t0) || (hi == 0x6 && lo == 0x6 && n == m)) {
				return false;
			}
			int to = (op & 0xFF00) == 0xC600 ? 0 : n;
			taint = (uint16_t) ((taint & ~(1u << to)) | ((unsigned) atCount << to));
		} else if ((hi == 0x2 && (lo == 0x2 || lo == 0x6)) || hi == 0x1 || (hi == 0x0 && lo == 0x6) || (op & 0xFF00) == 0xC200) {
			// MOV.L stores: Rm to @Rn, @-Rn, @(disp,Rn), @(R0,Rn); R0 to @(disp,GBR). The count goes
			// to its word and nowhere else, which only it is written to.
			bool gbr = (op & 0xFF00) == 0xC200;
			bool from = gbr ? t0 : tm;
			if ((!gbr && tn) || (hi == 0x0 && t0) || from != atCount) {
				return false;
			}
		} else {
			// Anything else mustn't touch the count, in a register (named in either field, or R0)
			// or in its word.
			if (tn || tm || t0 || atCount) {
				return false;
			}
		}
	}
	return taint == cl->mask;
}

static bool idleSameButCount(const struct IdleState* a, const struct IdleState* b, uint16_t mask) {
	for (int r = 0; r < 16; ++r) {
		if (!(mask >> r & 1) && a->regs.r[r] != b->regs.r[r]) {
			return false;
		}
	}
	size_t rest = offsetof(struct SH4Regs, rbank);
	return !memcmp((const uint8_t*) &a->regs + rest, (const uint8_t*) &b->regs + rest, sizeof(a->regs) - rest);
}

// Goes round from here twice with the exact CPU, for a waiting loop with a count.
static void idleCountProbe(struct DC* dc, const struct IdleState* start, unsigned slot) {
	struct Jit* jit = dc->jit;
	struct SH4* S = &dc->cpu;
	uint32_t runs = dc->eventRuns;
	uint64_t from = S->cycles;
	int32_t period = 0;
	bool user = userMode(dc);
	struct IdleState first, second;
	int steps = 0;
	bool done = false;
	jit->idleLap = 1;
	jit->idleAccesses[0] = 0;
	jit->idleAccesses[1] = 0;
	jit->idleBad = false;
	dc->idleProbing = true;
	for (int i = 0; i < IDLE_PROBE_STEPS && !jit->idleBad; ++i) {
		uint16_t op = (uint16_t) dcJitFetch(dc, S->regs.pc);
		if (idleHiddenOp(op)) {
			jit->idleBad = true;
			break;
		}
		if (jit->idleLap == 2) {
			if (steps == IDLE_COUNT_STEPS) {
				break;
			}
			jit->idleCountStep[steps].op = op;
			jit->idleCountStep[steps].from = (uint8_t) jit->idleAccesses[1];
			memcpy(jit->idleCountStep[steps].r, S->regs.r, sizeof(S->regs.r));
		}
		step(dc);
		if (jit->idleLap == 2) {
			jit->idleCountStep[steps++].to = (uint8_t) jit->idleAccesses[1];
		}
		if (dc->eventRuns != runs || S->sleeping || dc->resetPending || ((S->regs.sr ^ start->regs.sr) & (SH4_SR_MD | SH4_SR_RB | SH4_SR_BL))) {
			break;
		}
		if (!compilable(dc, S->regs.pc, user)) {
			break;
		}
		if (S->regs.pc != start->regs.pc) {
			continue;
		}
		if (jit->idleLap == 1) {
			idleCapture(dc, &first);
			period = (int32_t) (S->cycles - from);
			from = S->cycles;
			jit->idleLap = 2;
			continue;
		}
		idleCapture(dc, &second);
		done = (int32_t) (S->cycles - from) == period;
		break;
	}
	dc->idleProbing = false;
	jit->idleLap = 0;
	bool found = false;
	struct IdleCount* cl = &jit->idleCounts[jit->idleCountNext];
	if (done && !jit->idleBad && jit->idleAccesses[0] == jit->idleAccesses[1]) {
		found = true;
		uint32_t step = 0;
		uint16_t mask = 0;
		// The registers the count is in go up or down by the same each time.
		for (int r = 0; r < 16 && found; ++r) {
			uint32_t a = first.regs.r[r] - start->regs.r[r];
			uint32_t b = second.regs.r[r] - first.regs.r[r];
			if (a != b || (a && step && a != step)) {
				found = false;
			} else if (a) {
				step = a;
				mask |= (uint16_t) (1u << r);
			}
		}
		found = found && idleSameButCount(start, &first, mask) && idleSameButCount(&first, &second, mask);
		// And so do the values at its word, the one address whose reads and writes differ.
		bool hasMemory = false;
		uint32_t memory = 0;
		for (int a = 0; a < jit->idleAccesses[0] && found; ++a) {
			const struct IdleAccess* x = &jit->idleAccess[0][a];
			const struct IdleAccess* y = &jit->idleAccess[1][a];
			if (x->address != y->address || x->size != y->size || x->write != y->write) {
				found = false;
			} else if (x->value != y->value) {
				uint32_t d = y->value - x->value;
				if (x->size != 4 || (hasMemory && memory != x->address) || (step && d != step)) {
					found = false;
				}
				hasMemory = true;
				memory = x->address;
				step = d;
			}
		}
		// Each read and write of its word sees the count.
		for (int a = 0; a < jit->idleAccesses[0] && found && hasMemory; ++a) {
			const struct IdleAccess* x = &jit->idleAccess[0][a];
			if (x->address < memory + 4 && memory < x->address + (uint32_t) x->size) {
				found = x->address == memory && x->value != jit->idleAccess[1][a].value;
			}
		}
		found = found && (step == 1 || step == 0xFFFFFFFFu) && (mask || hasMemory);
		// The count: what its word holds at the start of the time round (its first access a read),
		// or else its lowest register.
		uint32_t base = 0;
		int baseReg = -1;
		if (found && hasMemory) {
			found = false;
			for (int a = 0; a < jit->idleAccesses[1]; ++a) {
				const struct IdleAccess* y = &jit->idleAccess[1][a];
				if (y->address == memory) {
					found = !y->write;
					base = y->value;
					break;
				}
			}
		} else if (found) {
			baseReg = __builtin_ctz(mask);
			base = first.regs.r[baseReg];
		}
		if (found) {
			cl->mask = mask;
			cl->memory = memory;
			cl->base = baseReg;
			cl->step = step;
			for (int r = 0; r < 16; ++r) {
				cl->offset[r] = first.regs.r[r] - base;
			}
			found = idleCountFollow(jit, cl, steps, base, hasMemory);
		}
		if (found) {
			// The rest of the reads and writes, as for any waiting loop.
			int kept = 0;
			for (int a = 0; a < jit->idleAccesses[1]; ++a) {
				if (!hasMemory || jit->idleAccess[1][a].address != memory) {
					jit->idleAccess[1][kept++] = jit->idleAccess[1][a];
				}
			}
			jit->idleAccesses[1] = kept;
			struct IdleLoop rest;
			found = idleSummarize(jit, &rest);
			if (found) {
				cl->reads = rest.reads;
				cl->writes = rest.writes;
				memcpy(cl->read, rest.read, sizeof(cl->read));
				memcpy(cl->write, rest.write, sizeof(cl->write));
			}
		}
		if (found) {
			cl->start = first;
			cl->period = period;
			jit->idleCountPc[cl - jit->idleCounts] = cl->valid ? first.regs.pc : 1;
		}
	}
	if (!found) {
		cl->valid = false;
		jit->idleCountPc[cl - jit->idleCounts] = 1;
		if (jit->idleCountSeen[slot].fails < 6) {
			++jit->idleCountSeen[slot].fails;
		}
		jit->idleCountSeen[slot].wait = (uint8_t) ((1 << jit->idleCountSeen[slot].fails) - 1);
		return;
	}
	jit->idleCountSeen[slot].fails = 0;
	cl->valid = true;
	jit->idleCountPc[cl - jit->idleCounts] = cl->start.regs.pc;
	jit->idleCountNext = (jit->idleCountNext + 1) % IDLE_COUNTS;
	uint32_t key = blockKey(start->regs.pc, user);
	if (!jitIsIdleHead(jit, key)) {
		idleNominate(jit, key);
	}
}

// Skips a counted wait's times round up to the next event, or to just before one that would compare
// its count differently. False when no counted wait starts at this state.
static bool idleCountSkip(struct DC* dc, const struct IdleState* now) {
	struct Jit* jit = dc->jit;
	struct SH4* S = &dc->cpu;
	for (int i = 0; i < IDLE_COUNTS; ++i) {
		if (jit->idleCountPc[i] != now->regs.pc) {
			continue;
		}
		const struct IdleCount* cl = &jit->idleCounts[i];
		if (!idleSameButCount(now, &cl->start, cl->mask)) {
			continue;
		}
		uint32_t base = cl->base < 0 ? idlePeek(dc, cl->memory, 4) : now->regs.r[cl->base];
		bool same = true;
		for (int r = 0; r < 16 && same; ++r) {
			same = !(cl->mask >> r & 1) || now->regs.r[r] == base + cl->offset[r];
		}
		for (int r = 0; r < cl->reads && same; ++r) {
			same = idlePeek(dc, cl->read[r].address, cl->read[r].size) == cl->read[r].value;
		}
		if (!same) {
			continue;
		}
		int64_t room = (int64_t) (S->nextEvent - S->cycles);
		if (room <= cl->period) {
			return true;
		}
		uint64_t laps = (uint64_t) (room - 1) / (uint64_t) cl->period;
		for (int t = 0; t < cl->tests && laps; ++t) {
			const struct IdleCountTest* test = &cl->test[t];
			uint32_t x = base + test->offset;
			if (idleCountSide(test, x) != test->side) {
				laps = 0;
			} else {
				uint64_t run = idleCountRun(test, x, cl->step);
				laps = run < laps ? run : laps;
			}
		}
		if (!laps) {
			return true;
		}
		for (int w = 0; w < cl->writes; ++w) {
			dcJitWrite(dc, cl->write[w].address, cl->write[w].size, cl->write[w].value);
		}
		uint32_t moved = (uint32_t) laps * cl->step;
		if (cl->base < 0) {
			dcJitWrite(dc, cl->memory, 4, base + moved);
		}
		for (int r = 0; r < 16; ++r) {
			if (cl->mask >> r & 1) {
				S->regs.r[r] += moved;
			}
		}
		S->cycles += laps * (uint64_t) cl->period;
		idleHeadCount(jit, S->regs.pc, false);
		return true;
	}
	return false;
}

// Counts a probe or a skip at a head; one that keeps probing without ever skipping stops being a
// head.
static void idleHeadCount(struct Jit* jit, uint32_t pc, bool probe) {
	uint32_t key = blockKey(pc, userMode(jit->dc));
	for (int i = 0; i < IDLE_HEADS; ++i) {
		if (jit->idleHeads[i].key != key) {
			continue;
		}
		if (!probe) {
			++jit->idleHeads[i].skips;
			jit->idleHeads[i].frame = jit->frame;
		} else if (++jit->idleHeads[i].probes >= IDLE_GIVE_UP && !jit->idleHeads[i].skips) {
			jit->idleHeads[i].key = 0;
			jit->idleRejected[jit->idleRejectedNext] = key;
			jit->idleRejectedNext = (jit->idleRejectedNext + 1) % IDLE_HEADS;
			idleRecompile(jit, key);
		}
		return;
	}
}

// A block ending in a branch back: a loop that may be idle. arqGBA takes a plain B in cartridge
// code; here a BRA, or a BT or BF (a wait that tests its flag at the bottom), in RAM or the boot ROM.
static void idleSpan(struct Jit* jit, const struct Block* block, const struct Inst* last) {
	bool back = last->id == SH4_OP_BRA || last->id == SH4_OP_BT || last->id == SH4_OP_BF || last->id == SH4_OP_BTS || last->id == SH4_OP_BFS;
	if (last->kind != I_BRANCH || !back || last->target > last->address || last->address - last->target > IDLE_SPAN_BYTES) {
		return;
	}
	uint32_t head = blockKey(last->target, block->user);
	for (int i = 0; i < IDLE_SPANS; ++i) {
		if (jit->idleSpans[i].head == head) {
			return;
		}
	}
	jit->idleSpans[jit->idleSpanNext].head = head;
	jit->idleSpans[jit->idleSpanNext].end = blockKey(last->address, block->user);
	jit->idleSpans[jit->idleSpanNext].hits = 0;
	jit->idleSpans[jit->idleSpanNext].frame = 0;
	jit->idleSpanNext = (jit->idleSpanNext + 1) % IDLE_SPANS;
	++jit->idleSpanGen;
}

// Makes key an idle head, unless it was given up on: in an empty place, or in place of the one that
// has gone longest without a skip (a head just made counts as having skipped then, so it has time to
// be probed before another takes its place).
static void idleNominate(struct Jit* jit, uint32_t key) {
	for (int i = 0; i < IDLE_HEADS; ++i) {
		if (jit->idleRejected[i] == key) {
			return;
		}
	}
	int slot = 0;
	for (int i = 0; i < IDLE_HEADS; ++i) {
		if (!jit->idleHeads[i].key) {
			slot = i;
			break;
		}
		if ((int32_t) (jit->idleHeads[i].frame - jit->idleHeads[slot].frame) < 0) {
			slot = i;
		}
	}
	uint32_t old = jit->idleHeads[slot].key;
	jit->idleHeads[slot].key = key;
	jit->idleHeads[slot].probes = 0;
	jit->idleHeads[slot].skips = 0;
	jit->idleHeads[slot].frame = jit->frame;
	if (old) {
		idleRecompile(jit, old);
	}
	idleRecompile(jit, key);
}

// Called when events ran in compiled code at block. If that happens often enough in a frame within
// a loop's span, its head becomes an idle head, replacing the one that has skipped least.
static void idleNote(struct Jit* jit, const struct Block* constBlock) {
	struct Block* block = (struct Block*) constBlock;
	if (block->idleSpanGen != jit->idleSpanGen) {
		block->idleSpanGen = jit->idleSpanGen;
		block->idleSpan = 0;
		uint32_t key = blockKey(block->pc, block->user);
		for (int i = 0; i < IDLE_SPANS; ++i) {
			uint32_t head = jit->idleSpans[i].head;
			if (head && key >= head && key <= jit->idleSpans[i].end && (key & 1) == (head & 1)) {
				block->idleSpan = (uint16_t) (i + 1);
				break;
			}
		}
	}
	if (!block->idleSpan) {
		return;
	}
	__typeof__(jit->idleSpans[0])* span = &jit->idleSpans[block->idleSpan - 1];
	if (span->frame != jit->frame) {
		span->frame = jit->frame;
		span->hits = 0;
	}
	if (++span->hits != IDLE_NOMINATE || jitIsIdleHead(jit, span->head)) {
		return;
	}
	idleNominate(jit, span->head);
}

// Called at a PC compiled code is about to run from. At a known idle loop's start, skips ahead; at
// an unknown place, probes, unless probes there keep failing. Returns whether the CPU moved on.
static bool idleCheck(struct DC* dc) {
	struct Jit* jit = dc->jit;
	struct SH4* S = &dc->cpu;
	// (a waiting loop's addresses are physical ones: none with MMUCR.AT set)
	if (S->mmucr & 1) {
		return false;
	}
	if (codeKindOf(dc, S->regs.pc) == CODE_NONE || S->nextEvent - S->cycles < 256) {
		return false;
	}
	struct IdleState now;
	bool captured = false;
	uint32_t hash = 0;
	// (any loop whose start is the state now and whose reads read the same goes round as any other
	// such would: the one that matched last is tried first, then the others whose start hashes alike)
	for (int n = -1; n < IDLE_LOOPS; ++n) {
		int i = n < 0 ? jit->idleLoopLast : n;
		if (jit->idleLoopPc[i] != S->regs.pc || (n >= 0 && i == jit->idleLoopLast)) {
			continue;
		}
		const struct IdleLoop* loop = &jit->idleLoops[i];
		if (!captured) {
			idleCapture(dc, &now);
			hash = idleHash(&now);
			captured = true;
		}
		if (jit->idleLoopHash[i] != hash || memcmp(&now, &loop->start, sizeof(now))) {
			continue;
		}
		bool same = true;
		for (int r = 0; r < loop->reads && same; ++r) {
			same = idlePeek(dc, loop->read[r].address, loop->read[r].size) == loop->read[r].value;
		}
		if (same) {
			jit->idleLoopLast = i;
			idleSkip(dc, loop);
			idleHeadCount(jit, S->regs.pc, false);
			return false;
		}
	}
	if (!captured) {
		idleCapture(dc, &now);
		hash = idleHash(&now);
	}
	if (idleCountSkip(dc, &now)) {
		return false;
	}
	unsigned slot = hash & 255;
	if (jit->idleSeen[slot].hash != hash) {
		jit->idleSeen[slot].hash = hash;
		jit->idleSeen[slot].wait = 0;
		jit->idleSeen[slot].fails = 0;
		// Registers that differ each time round may be a count: probed for one at the second
		// arrival here, and put off after each failure.
		unsigned at = (S->regs.pc >> 1) & 63;
		if (jit->idleCountSeen[at].pc != S->regs.pc) {
			jit->idleCountSeen[at].pc = S->regs.pc;
			jit->idleCountSeen[at].wait = 0;
			jit->idleCountSeen[at].fails = 0;
			return false;
		}
		if (jit->idleCountSeen[at].wait) {
			--jit->idleCountSeen[at].wait;
			return false;
		}
		idleHeadCount(jit, S->regs.pc, true);
		idleCountProbe(dc, &now, at);
		return true;
	}
	if (jit->idleSeen[slot].wait) {
		--jit->idleSeen[slot].wait;
		return false;
	}
	idleHeadCount(jit, S->regs.pc, true);
	idleProbe(dc, &now);
	return true;
}

// A state was loaded: what the run loop was in the middle of was before it. (The time it was stepping to
// would be a frame ahead with run-ahead, and the exact CPU would run all of it.)
void jitStateLoaded(struct DC* dc) {
	struct Jit* jit = dc->jit;
	jit->stepping = false;
	jit->steps = 0;
	jit->coldLeft = 0;
	jit->midResume = true;
	jit->irqReturn = ~0u;
}

// Runs compiled code where nothing can happen inside its instructions, and the exact CPU around
// events, interrupts and anything else compiled code leaves to it.
void jitRunLoop(struct DC* dc) {
	struct Jit* jit = dc->jit;
	struct SH4* S = &dc->cpu;
	jit->frame = (uint32_t) dc->frames;
	jit->fields = dc->holly.fields;
	// A careful copy to continue in straight away, entered where its block's check fired.
	void* resume = NULL;
	uint32_t resumeKey = ~0u;
	while (!frameOver(dc)) {
		void* resumeHere = resume;
		resume = NULL;
		if (jit->stepping && S->cycles >= jit->stepUntil) {
			jit->stepping = false;
			jit->midResume = true;
		}
		if (jit->flushRequested) {
			resumeHere = NULL;
			jit->flushRequested = false;
			++jit->flushReasons[0];
			jitFlush(dc);
		}
		// While the MMU translates (MMUCR.AT), the interpreter runs: compiled code takes addresses as
		// they are.
		if (S->sleeping || ((S->mmucr & 1) && !compilable(dc, S->regs.pc, userMode(dc)))) {
			dcJitStep(dc);
			continue;
		}
		uint32_t pc = S->regs.pc;
		bool user = userMode(dc);
		uint32_t key = blockKey(pc, user);
		// An idle head left for this keeps going until events run again, whether looked at or not.
		bool head = jitIsIdleHead(jit, key);
		if (head) {
			dc->idleHeadRuns = dc->eventRuns;
		}
		// The rest of a block met for the first time (getBlock), while it runs on in a straight line.
		if (jit->coldLeft && pc == jit->coldPc && user == jit->coldUser) {
			--jit->coldLeft;
			++jit->stepped;
			step(dc);
			jit->coldPc = S->regs.pc == pc + 2 || S->regs.pc == pc + 4 ? S->regs.pc : ~0u;
			continue;
		}
		jit->coldLeft = 0;
		if (jit->steps || jit->stepping || !compiledMayRun(dc, pc, user)) {
			if (jit->steps) {
				--jit->steps;
			}
			++jit->stepped;
			step(dc);
			continue;
		}
		if (head) {
			bool stepped = idleCheck(dc);
			dc->idleHeadRuns = dc->eventRuns;
			if (stepped) {
				continue;
			}
		}
		struct LookupEntry* cached = &jit->lookup[lookupHash(key)];
		void* entry = resumeHere && resumeKey == key ? resumeHere : cached->key == key ? cached->entry : NULL;
		// Back from an interrupt or an event at whatever instruction it came in: compiled code
		// that covers it carries on to its end on the exact CPU, rather than a block compiled from
		// there.
		bool const mid = jit->midResume || pc == jit->irqReturn;
		jit->midResume = false;
		if (pc == jit->irqReturn) {
			jit->irqReturn = ~0u;
		}
		if (!entry && mid && !findBlock(jit, key)) {
			const struct Block* within = blockWithin(jit, pc, user);
			if (within && within->mapped) {
				uint32_t at, offset, data;
				if (!dcJitCodeAddress(dc, pc, &at, &offset, &data) || within->delta != at - pc) {
					within = NULL;
				}
			}
			// The block's careful copy, if it has one, goes on from any of its instructions but a
			// delay slot.
			const struct Block* twin = within ? within->twin : NULL;
			unsigned const index = within ? (pc - within->pc) / 2 : 0;
			if (twin && twin->valid && index < (unsigned) twin->count && twin->entries[index]) {
				entry = twin->entries[index];
			} else if (within) {
				jit->coldUser = user;
				jit->coldLeft = (int) ((within->end - pc) / 2);
				++jit->stepped;
				++jit->midSteps;
				step(dc);
				jit->coldPc = S->regs.pc == pc + 2 || S->regs.pc == pc + 4 ? S->regs.pc : ~0u;
				continue;
			}
		}
		if (!entry) {
			struct Block* block = getBlock(dc, pc, user);
			if (!block) {
				++jit->stepped;
				step(dc);
				if (jit->coldLeft) {
					--jit->coldLeft;
					jit->coldPc = S->regs.pc == pc + 2 || S->regs.pc == pc + 4 ? S->regs.pc : ~0u;
				}
				continue;
			}
			entry = block->entry;
		}
		// A waiting loop is skipped only after a time round entirely in compiled code.
		dc->idleMark = 0;
		dc->jitRunning = true;
		int reason = jit->enter(dc, entry);
		dc->jitRunning = false;
		dc->siteValid = false;
		++jit->exits[reason];
		// A check stops before the event it saw; the exact CPU runs until that event has happened.
		uint64_t seen = S->nextEvent;
		uint32_t next = dc->exitPc & ~1u;
		if (reason != EXIT_EXACT) {
			S->regs.pc = next;
		}
		dc->jitFault = false;
		// What the machine does after the last instruction compiled code ran, as dcRun() does it.
		dcJitEvents(dc);
		user = userMode(dc);
		switch (reason) {
		case EXIT_CHECK:
			jit->stepUntil = seen;
			jit->stepping = true;
			jit->steps = 1;
			break;
		case EXIT_STEP:
			// An access the exact CPU takes an exception for: it runs the instruction (and its branch,
			// for a delay slot) again. So does what compiled code leaves to it at the end of a block.
			jit->steps = 1;
			break;
		case EXIT_LOOKUP: {
			// Another block took its slot, so it takes the slot back.
			struct Block* target = findBlock(jit, blockKey(next, user));
			if (target) {
				struct LookupEntry* lookup = &jit->lookup[lookupHash(blockKey(next, user))];
				lookup->key = blockKey(next, user);
				lookup->entry = target->entry;
			}
			break;
		}
		case EXIT_LINK: {
			struct Link* link = dc->exitLink;
			if (link->careful) {
				// An event falls inside the instructions after the check, so continue in the
				// careful copy, once events have fallen in the block often enough for one (or
				// there is room for it); the exact CPU steps to the event otherwise.
				struct Block* twin = NULL;
				bool const earned = link->from->twin || (link->from->checkFires >= CAREFUL_AFTER && !compileBusy() && !carefulFull(jit));
				if (!earned) {
					struct Block* from = link->from;
					if (jit->frame - from->firesFrom > CAREFUL_FRAMES) {
						from->checkFires = 0;
						from->firesFrom = jit->frame;
					}
					if (from->checkFires < CAREFUL_AFTER) {
						++from->checkFires;
					}
					++jit->carefulPutOff;
				}
				if (earned && !jit->flushRequested && link->from->valid) {
					// Compiling may flush, or reclaim the code link is in.
					uint64_t epoch = jit->codeEpoch;
					twin = twinOf(dc, link->from);
					if (twin && epoch == jit->codeEpoch && link->index < twin->count && twin->entries[link->index]) {
						linkExit(jit, link, twin);
						if (compiledMayRun(dc, next, user)) {
							resume = twin->entries[link->index];
							resumeKey = blockKey(next, user);
						}
						break;
					}
				}
				jit->stepUntil = seen;
				jit->stepping = true;
				jit->steps = 1;
				break;
			}
			// A block not met yet is left to the run loop, which steps through it the first time.
			if (!jit->flushRequested && compilable(dc, next, user) &&
			    (findBlock(jit, blockKey(next, user)) || jit->seenCount[lookupHash(blockKey(next, user))] >= compileAfter())) {
				uint64_t epoch = jit->codeEpoch;
				struct Block* target = getBlock(dc, next, user);
				if (target && epoch == jit->codeEpoch && blockKey(next, user) == link->targetKey) {
					linkExit(jit, link, target);
				}
			}
			break;
		}
		}
	}
}

// Instructions compiled code leaves to the exact CPU: those its decoder marks (exceptions, RTE,
// SLEEP, what is illegal where it is).
bool jitStepOnly(const struct Inst* in) {
	return in->kind == I_STEP;
}

// Whether an instruction writes SR, which compiled code leaves to the exact CPU.
bool jitSystem(const struct Inst* in) {
	return in->kind == I_SYSTEM;
}

// A delayed branch that sets PR puts it back when its slot takes an exception, as the exact CPU
// does: the exception returns to the branch, which sets it again.
static void slotFailed(struct DC* dc, uint32_t branch) {
	unsigned id = dcJitOpId(dcJitFetch(dc, branch));
	if (id == SH4_OP_BSR || id == SH4_OP_BSRF || id == SH4_OP_JSR) {
		dc->cpu.regs.pr = dc->jitPr;
	}
}

// Runs an instruction compiled code leaves to sh4Execute(), which counts its clocks: opcode carries
// its id (sh4OpOf's, decoded when compiling) in bits 16 up. Returns ~0 to go on, or the block key the
// CPU goes on at after an exception.
uint32_t jitFaultKey(struct DC* dc) {
	return blockKey(dc->cpu.regs.pc, userMode(dc));
}

// PREF sending a store queue, from compiled code (which has counted its clocks): address has bit 0 set
// for a delayed branch's slot, which an exception returns to the branch from, as jitHelperExecute()'s.
uint32_t jitHelperPref(struct DC* dc, uint32_t opcode, uint32_t address) {
	bool slot = address & 1;
	uint32_t pc = address & ~1u;
	if (!dcJitPref(dc, opcode, pc, slot)) {
		if (slot) {
			slotFailed(dc, pc - 2);
		}
		return blockKey(dc->cpu.regs.pc, userMode(dc));
	}
	// as jitHelperExecute(): what the send did may need the exact CPU next
	if (dcJitInterruptDue(dc) || dc->resetPending || dc->jit->flushRequested) {
		yield(dc);
	}
	return ~0u;
}

uint32_t jitHelperExecute(struct DC* dc, uint32_t opcode, uint32_t address) {
	struct SH4* S = &dc->cpu;
	bool slot = address & 1;
	uint32_t pc = address & ~1u;
	if (!dcJitExecuteId(dc, pc, (uint16_t) opcode, opcode >> 16, slot)) {
		if (slot) {
			slotFailed(dc, pc - 2);
		}
		return blockKey(S->regs.pc, userMode(dc));
	}
	// What it did may need the exact CPU next: an interrupt raised, a reset, code changed.
	if (dcJitInterruptDue(dc) || dc->resetPending || dc->jit->flushRequested) {
		yield(dc);
	}
	return ~0u;
}

// Runs an instruction that writes SR on the exact CPU, which counts its clocks. Returns the block
// key to go on at (the mode may have changed), or JIT_EXACT for the exact CPU to take over at the
// next instruction: for an interrupt SR now lets in, or a reset.
uint32_t jitHelperSystem(struct DC* dc, uint32_t opcode, uint32_t address) {
	struct SH4* S = &dc->cpu;
	bool ok = dcJitExecute(dc, address, (uint16_t) opcode, false);
	if (ok && (dcJitInterruptDue(dc) || dc->resetPending || dc->jit->flushRequested)) {
		return JIT_EXACT;
	}
	return blockKey(S->regs.pc, userMode(dc));
}

// Whether compiled code can go on at pc after the exact CPU ran.
static bool continuable(struct DC* dc, uint32_t pc, bool user) {
	return compiledMayRun(dc, pc, user);
}

// Whether compiled code can go on at an instruction boundary in block.
static bool boundaryOk(struct DC* dc, const struct Block* block) {
	struct SH4* S = &dc->cpu;
	return block->valid && !dc->jit->flushRequested && !frameOver(dc) && !dc->resetPending && !S->sleeping && !dcJitInterruptDue(dc);
}

// Whether an interrupt to take is all that stops compiled code going on at a boundary in block. The
// exact CPU then takes it there (jitHelperStepOne), as the run loop would after compiled code left,
// and compiled code carries on in the handler.
static bool onlyInterrupt(struct DC* dc, const struct Block* block) {
	struct SH4* S = &dc->cpu;
	return dcJitInterruptDue(dc) && block->valid && !dc->jit->flushRequested && !frameOver(dc) && !dc->resetPending && !S->sleeping;
}

// A careful copy's check at an instruction boundary in block, which fires when events are due there:
// they run, as the exact CPU runs them between instructions (the machine's after the last, the CPU's
// modules' before the next). Then compiled code goes on, or the exact CPU takes an interrupt and
// compiled code goes on after it, or compiled code leaves.
int jitHelperCareful(struct DC* dc, const struct Block* block) {
	if (frameOver(dc)) {
		return CAREFUL_LEAVE;
	}
	if (dcJitBoundary(dc)) {
		idleNote(dc->jit, block);
	}
	if (boundaryOk(dc, block)) {
		return CAREFUL_RUN;
	}
	return onlyInterrupt(dc, block) ? CAREFUL_STEP : CAREFUL_LEAVE;
}

// Called when compiled code leaves an instruction to the exact CPU, or a careful copy's check finds
// an interrupt to take before the instruction at pc. The exact CPU runs it, and any after it compiled
// code can't, then returns the block key to go on at, or ~0 to leave the state to the run loop.
uint32_t jitHelperStepOne(struct DC* dc, uint32_t pc) {
	struct Jit* jit = dc->jit;
	struct SH4* S = &dc->cpu;
	S->regs.pc = pc;
	dc->jitRunning = false;
	dc->siteValid = false;
	dc->idleMark = 0;
	for (int i = 0; i < 8; ++i) {
		// The run loop returns at the end of a frame, and handles a flush and a sleeping CPU.
		if (S->sleeping || jit->flushRequested || frameOver(dc) || dc->resetPending) {
			return ~0u;
		}
		++jit->carefulSteps;
		step(dc);
		uint32_t next = S->regs.pc;
		bool user = userMode(dc);
		if (!S->sleeping && !jit->flushRequested && !frameOver(dc) && continuable(dc, next, user)) {
			dc->jitRunning = true;
			return blockKey(next, user);
		}
	}
	return ~0u;
}

static void printStats(const struct Jit* jit) {
	fprintf(stderr, "jit: %llu compiled (%llu careful), %llu revived, %llu flushes (%llu requested, %llu full), %llu slots reclaimed\n",
	        (unsigned long long) jit->compiled, (unsigned long long) jit->carefulCompiles, (unsigned long long) jit->revived,
	        (unsigned long long) jit->flushes, (unsigned long long) jit->flushReasons[0], (unsigned long long) jit->flushReasons[1],
	        (unsigned long long) jit->reclaims);
	fprintf(stderr, "jit code: %llu KiB laid out, %llu KiB at most in use, %llu KiB bodies, %llu KiB cold, %llu KiB careful\n",
	        (unsigned long long) (jitCodeUsed(jit->dc, NULL) >> 10), (unsigned long long) (jit->peakLiveBytes >> 10),
	        (unsigned long long) (jit->hotBytes >> 10), (unsigned long long) (jit->coldBytes >> 10), (unsigned long long) (jit->carefulBytes >> 10));
	fprintf(stderr, "jit: %llu code writes, %llu invalidating, %llu faults; exits %llu check %llu lookup %llu link %llu step %llu exact\n",
	        (unsigned long long) jit->codeWrites, (unsigned long long) jit->invalidations, (unsigned long long) jit->faults,
	        (unsigned long long) jit->exits[EXIT_CHECK], (unsigned long long) jit->exits[EXIT_LOOKUP], (unsigned long long) jit->exits[EXIT_LINK],
	        (unsigned long long) jit->exits[EXIT_STEP], (unsigned long long) jit->exits[EXIT_EXACT]);
	fprintf(stderr, "jit: fast map %s, %llu accesses made slow by a fault\n", jit->fast ? "on" : "off", (unsigned long long) jit->fastFaults);
	fprintf(stderr, "jit: %llu instructions stepped (%llu mid-block), %llu by careful checks, %llu block starts put off, %llu careful copies put off\n",
	        (unsigned long long) jit->stepped, (unsigned long long) jit->midSteps, (unsigned long long) jit->carefulSteps,
	        (unsigned long long) jit->deferred, (unsigned long long) jit->carefulPutOff);
}

// An eighth of the RAM the system reports, in whole MiB, from CODE_SIZE_MIN to CODE_SIZE (arqGBA's
// rule). Nothing is in memory until a game fills it.
static size_t codeSizeFor(void) {
	long const pages = sysconf(_SC_PHYS_PAGES);
	long const pageSize = sysconf(_SC_PAGESIZE);
	if (pages <= 0 || pageSize <= 0) {
		return CODE_SIZE_MIN;
	}
	uint64_t const eighth = (uint64_t) pages * (uint64_t) pageSize / 8 & ~(uint64_t) ((1 << 20) - 1);
	return eighth < CODE_SIZE_MIN ? CODE_SIZE_MIN : eighth > CODE_SIZE ? CODE_SIZE : (size_t) eighth;
}

#if JIT_FASTMEM
// The fast map: the guest's 4 GB at jit->fast, inaccessible but for RAM (area 3, each of its four
// mirrors) and the boot ROM (area 0's first 2 MB, read only) at P0's four images and at P1, P2 and P3,
// mapped from the machine's shared memory (dcCreate()). Privileged code compiled with the MMU off
// reaches memory there directly; an access it can't make faults, and the handler makes it go through
// the memory routine from then on. With the MMU on it has a map of P1 and P2 alone (jit->fastMmu).
static struct Jit* faultJit;
static struct sigaction faultOld[2];
static bool faultInstalled;

static void fastFault(int sig, siginfo_t* info, void* context) {
	ucontext_t* uc = context;
	struct Jit* jit = faultJit;
#if defined(__aarch64__)
	uint8_t* pc = (uint8_t*) uc->uc_mcontext.pc;
#else
	uint8_t* pc = (uint8_t*) uc->uc_mcontext.gregs[REG_RIP];
#endif
	struct Block* block = jit ? blockHolding(jit, pc) : NULL;
	if (block) {
		int32_t const access = (int32_t) (pc - block->entry);
		int first = 0;
		int last = block->fastCount - 1;
		while (first <= last) {
			int mid = (first + last) / 2;
			const struct FastSite* site = &block->fastSites[mid];
			if (site->access < access) {
				first = mid + 1;
			} else if (site->access > access) {
				last = mid - 1;
			} else {
				uint8_t* to = backendFastPatch(pc, block->entry + site->slow);
				++jit->fastFaults;
#if defined(__aarch64__)
				uc->uc_mcontext.pc = (uintptr_t) to;
#else
				uc->uc_mcontext.gregs[REG_RIP] = (greg_t) (uintptr_t) to;
#endif
				return;
			}
		}
	}
	struct sigaction* old = &faultOld[sig == SIGBUS];
	if ((old->sa_flags & SA_SIGINFO) && old->sa_sigaction) {
		old->sa_sigaction(sig, info, context);
	} else if (!(old->sa_flags & SA_SIGINFO) && old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
		old->sa_handler(sig);
	} else {
		signal(sig, SIG_DFL);
	}
}

static void fastFree(struct Jit* jit) {
	if (faultJit == jit) {
		faultJit = NULL;
		// Each handler goes back only while it is still ours: a frontend can replace either, and this
		// code can be unloaded right after.
		const int signals[2] = { SIGSEGV, SIGBUS };
		for (int i = 0; faultInstalled && i < 2; ++i) {
			struct sigaction now;
			if (!sigaction(signals[i], NULL, &now) && (now.sa_flags & SA_SIGINFO) && now.sa_sigaction == fastFault) {
				sigaction(signals[i], &faultOld[i], NULL);
			}
		}
		faultInstalled = false;
	}
	if (jit->fast) {
		munmap(jit->fast, (size_t) 1 << 32);
		jit->fast = NULL;
	}
	if (jit->fastMmu) {
		munmap(jit->fastMmu, (size_t) 1 << 32);
		jit->fastMmu = NULL;
	}
	jit->dc->jitFast = NULL;
}

// A fast map with RAM and the boot ROM in the segments (512 MB each) from first to last, or NULL.
static uint8_t* fastMap(struct DC* dc, uint32_t first, uint32_t last) {
	uint8_t* map = mmap(NULL, (size_t) 1 << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (map == MAP_FAILED) {
		return NULL;
	}
	off_t const ram = (off_t) (dc->memOffset + offsetof(struct DC, ram));
	off_t const bios = (off_t) (dc->memOffset + offsetof(struct DC, bios));
	bool ok = true;
	for (uint32_t segment = first; segment <= last && ok; ++segment) {
		uint8_t* const at = map + ((size_t) segment << 29);
		uint32_t size = dc->ramMask + 1;
		for (uint32_t mirror = 0; mirror < (64u << 20) / size && ok; ++mirror) {
			ok = mmap(at + 0x0C000000 + mirror * size, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, dc->memFd, ram) != MAP_FAILED;
		}
		ok = ok && mmap(at, DC_BIOS_SIZE, PROT_READ, MAP_SHARED | MAP_FIXED, dc->memFd, bios) != MAP_FAILED;
	}
	if (!ok) {
		munmap(map, (size_t) 1 << 32);
		return NULL;
	}
	return map;
}

static void fastCreate(struct DC* dc, struct Jit* jit) {
	if (dc->memFd < 0 || faultJit) {
		return;
	}
	jit->fast = fastMap(dc, 0, 6);
	bool ok = jit->fast != NULL;
	if (ok) {
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = fastFault;
		sa.sa_flags = SA_SIGINFO | SA_NODEFER;
		sigemptyset(&sa.sa_mask);
		if (!sigaction(SIGSEGV, &sa, &faultOld[0])) {
			faultInstalled = !sigaction(SIGBUS, &sa, &faultOld[1]);
			if (!faultInstalled) {
				sigaction(SIGSEGV, &faultOld[0], NULL);
			}
		}
		ok = faultInstalled;
	}
	if (!ok) {
		fastFree(jit);
		return;
	}
	faultJit = jit;
	jit->fastMmu = fastMap(dc, 4, 5);
	dc->jitFast = jit->fast;
}
#endif

// Maps the code memory, writable and executable, and has the backend emit its shared routines.
bool jitInit(struct DC* dc) {
	readDebugSettings();
	struct Jit* jit = calloc(1, sizeof(*jit));
	if (!jit) {
		return false;
	}
	jit->dc = dc;
	codeRamMask = dc->ramMask;
	dc->jit = jit;
	dc->jitCodeMap = dc->ramCode;
	jit->irqReturn = ~0u;
#if JIT_FASTMEM
	fastCreate(dc, jit);
#endif
	jit->codeSize = codeSizeFor();
	if (debug.codeMb >= 4 && (size_t) debug.codeMb << 20 < jit->codeSize) {
		jit->codeSize = (size_t) debug.codeMb << 20;
	}
	jit->code = mmap(NULL, jit->codeSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (jit->code == MAP_FAILED) {
		free(jit);
		dc->jit = NULL;
		return false;
	}
	jit->codeEnd = jit->code + jit->codeSize;
	jit->markCap = (int) (jit->codeSize >> 20) * MARKS_PER_MIB;
	jit->marks = calloc((size_t) jit->markCap, sizeof(*jit->marks));
	jit->lookup = calloc(LOOKUP_SIZE, sizeof(*jit->lookup));
	if (!jit->marks || !jit->lookup) {
		jitDeinit(dc);
		return false;
	}
	for (int i = 0; i < LOOKUP_SIZE; ++i) {
		jit->lookup[i].key = ~0u;
	}
	dc->lookup = jit->lookup;
	for (int kind = 0; kind < CODE_KINDS; ++kind) {
		if (codeKindSpan[kind]) {
			jit->pageCount[kind] = codeKindSpan[kind] >> PAGE_SHIFT;
			jit->pages[kind] = calloc(jit->pageCount[kind], sizeof(struct PageNode*));
			if (!jit->pages[kind]) {
				jitDeinit(dc);
				return false;
			}
		}
	}
	jit->codeNext = jit->code;
	if (!backendInit(jit)) {
		jitDeinit(dc);
		return false;
	}
	jit->codeStart = jit->codeNext;
	jit->slotCount = (int) ((size_t) (jit->codeEnd - jit->codeStart) / JIT_SLOT);
	jit->slots = calloc((size_t) (jit->slotCount ? jit->slotCount : 1), sizeof(*jit->slots));
	if (!jit->slots) {
		jitDeinit(dc);
		return false;
	}
	// The miss path exists now
	for (int i = 0; i < LOOKUP_SIZE; ++i) {
		emptyLookup(jit, &jit->lookup[i]);
	}
	memset(dc->ramCode, 0, sizeof(dc->ramCode));
	backendReset(jit);
	return true;
}

// Frees everything jitInit and compiling allocated.
void jitDeinit(struct DC* dc) {
	struct Jit* jit = dc->jit;
	if (!jit) {
		return;
	}
	if (getenv("ARQDC_STATS")) {
		printStats(jit);
	}
	freeAll(jit);
	free(dc->jitMmuMap);
	dc->jitMmuMap = NULL;
	for (int kind = 0; kind < CODE_KINDS; ++kind) {
		free(jit->pages[kind]);
	}
	for (int i = 0; i < SMC_PAGES; ++i) {
		free(jit->smc[i]);
	}
	free(jit->lookup);
	free(jit->marks);
	for (int i = 0; i < jit->slotCount; ++i) {
		free(jit->slots[i].hot);
		free(jit->slots[i].cold);
	}
	free(jit->slots);
	free(jit->evicted);
	free(jit->evictPages);
	if (jit->code && jit->code != MAP_FAILED) {
		munmap(jit->code, jit->codeSize);
	}
#if JIT_FASTMEM
	fastFree(jit);
#endif
	free(jit);
	dc->jit = NULL;
	dc->lookup = NULL;
	memset(dc->ramCode, 0, sizeof(dc->ramCode));
}
