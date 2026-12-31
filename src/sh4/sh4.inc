/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The SH-4 interpreter: every instruction as section 9 of the SH-4 Software Manual describes it, the
// exceptions of section 5, the FPU of section 6, the store queues and the cache and TLB controller's
// registers, with the other on-chip modules in sh4mod.inc. An instruction takes the clocks of its issue
// (section 9's execution states); the pipeline's stalls, the caches as caches and the MMU's translation
// are not here yet.
//
// The includer defines, before including this:
//   SH4_FETCH(S, address)                       an instruction (16 bits)
//   SH4_READ8/16/32(S, address)                 a data read, zero-extended to 32 bits
//   SH4_READ64(S, address)                      a 64-bit read (FMOV with FPSCR.SZ set); the lower address is
//                                               the low half
//   SH4_WRITE8/16/32/64(S, address, value)      data writes
// and optionally:
//   SH4_IO_READ(S, address, size), SH4_IO_WRITE(S, address, size, value)
//                                               P4 control registers (0xFF000000 up) that neither the
//                                               cache and TLB controller nor a module (sh4mod.inc) has
//   SH4_PORT_A(S), SH4_SERIAL_OUT(S, byte)       port A's pins and the SCIF's output (see sh4mod.inc)
//   SH4_SQ_BURST(S, address, data)              a store queue's 32 bytes sent out by PREF (default: 8 writes)
//   SH4_ON_EXCEPTION(S, code)                   called as a general exception is taken (for debuggers and tests)
//   SH4_ON_OTHER(S)                             called for a data access that doesn't reach the bus: P4 and
//                                               the operand cache's RAM (for the recompiler's idle loops)
//   SH4_UTLB_CATCH_UP(S)                        called before MMUCR's URC is read or moved on, for a
//                                               recompiler that counts UTLB searches it made itself
//   SH4_TLB_CHANGED(S)                          called after a TLB entry, PTEH or MMUCR is written
//   SH4_TLB_KEPT(S)                             the struct SH4TlbKept where searches of the TLBs keep what they
//                                               found, cleared by SH4_TLB_CHANGED(S) and when a state is
//                                               loaded (default: NULL, each looks at the entries)
//   SH4_FLAT                                    the bus sees every address as the program gives it: no
//                                               P4, no masking to 29 bits, no alignment or user-mode checks
//                                               (for the instruction tests, which model memory that way)
// Without SH4_FLAT, the bus gets the 29-bit physical address of areas 0 to 7.
//
// The machine runs it with sh4Reset() and sh4Step(), puts its interrupt level on the IRL pins with
// sh4SetIrl(), and says how far the CPU may run before coming back with sh4StopBy() (sh4mod.inc).

#include <float.h>
#include <string.h>

#include "sh4.h"
#include "sh4fpu.h"
#include "sh4fipr.h"

#ifndef SH4_IO_READ
#define SH4_IO_READ(S, address, size) 0u
#endif
#ifndef SH4_IO_WRITE
#define SH4_IO_WRITE(S, address, size, value) ((void) 0)
#endif
#ifndef SH4_ON_EXCEPTION
#define SH4_ON_EXCEPTION(S, code) ((void) 0)
#endif
#ifndef SH4_ON_OTHER
#define SH4_ON_OTHER(S) ((void) 0)
#endif
#ifndef SH4_UTLB_CATCH_UP
#define SH4_UTLB_CATCH_UP(S) ((void) 0)
#endif
#ifndef SH4_TLB_CHANGED
#define SH4_TLB_CHANGED(S) ((void) 0)
#endif
#ifndef SH4_TLB_KEPT
#define SH4_TLB_KEPT(S) ((struct SH4TlbKept*) NULL)
#endif

// ---- The instructions' table

enum { SH4_F_DELAYED = 1, SH4_F_JUMP = 2, SH4_F_PCREL = 4, SH4_F_PRIV = 8, SH4_F_FPU = 16 };

enum {
	SH4_OP_ILLEGAL,
#define SH4_OP(name, code, clocks, flags) SH4_OP_##name,
#include "sh4-ops.h"
#undef SH4_OP
	SH4_OPS
};

static const struct {
	const char* name;
	const char* code;
	uint8_t clocks, flags;
} sh4OpInfo[SH4_OPS] = {
	{ "(illegal)", "", 1, 0 },
#define SH4_OP(name, code, clocks, flags) { #name, code, clocks, flags },
#include "sh4-ops.h"
#undef SH4_OP
};

// Each of the 65536 instruction words' entry in sh4OpInfo (0: not an instruction).
static uint8_t sh4OpOf[65536];

// Fills sh4OpOf. Returns false if two encodings overlap, a mistake in sh4-ops.h.
static bool sh4DecodeInit(void) {
	static bool done, ok = true;
	if (done) {
		return ok;
	}
	for (unsigned i = 1; i < SH4_OPS; ++i) {
		const char* c = sh4OpInfo[i].code;
		uint32_t mask = 0, match = 0;
		for (int b = 0; b < 16; ++b) {
			mask <<= 1;
			match <<= 1;
			if (c[b] == '0' || c[b] == '1') {
				mask |= 1;
				match |= c[b] == '1';
			}
		}
		uint32_t free = ~mask & 0xFFFF, x = 0;
		do {
			if (sh4OpOf[match | x]) {
				ok = false;
			}
			sh4OpOf[match | x] = (uint8_t) i;
			x = (x - free) & free;
		} while (x);
	}
	// H'0000 isn't one of the manual's, but the chip runs it as a NOP: games have it in a delay slot,
	// where an illegal instruction would stop them
	sh4OpOf[0x0000] = SH4_OP_NOP;
	done = true;
	return ok;
}

// ---- Registers

static inline void sh4SwapBanks(struct SH4* S) {
	for (int i = 0; i < 8; ++i) {
		uint32_t t = S->regs.r[i];
		S->regs.r[i] = S->regs.rbank[i];
		S->regs.rbank[i] = t;
	}
}

// SR changes; R0-R7 follow the bank it selects (bank 1 only in privileged mode with RB set).
static inline void sh4SetSR(struct SH4* S, uint32_t v) {
	v &= SH4_SR_MASK;
	bool was = (S->regs.sr & SH4_SR_MD) && (S->regs.sr & SH4_SR_RB);
	bool now = (v & SH4_SR_MD) && (v & SH4_SR_RB);
	if (was != now) {
		sh4SwapBanks(S);
	}
	S->regs.sr = v;
}

static inline void sh4SetFPSCR(struct SH4* S, uint32_t v) {
	v &= SH4_FPSCR_MASK;
	if ((v ^ S->regs.fpscr) & SH4_FPSCR_FR) {
		for (int i = 0; i < 16; ++i) {
			uint32_t t = S->regs.fr[i];
			S->regs.fr[i] = S->regs.xf[i];
			S->regs.xf[i] = t;
		}
	}
	S->regs.fpscr = v;
}

static inline uint64_t sh4GetDR(const struct SH4* S, unsigned n) {
	n &= 14;
	return (uint64_t) S->regs.fr[n] << 32 | S->regs.fr[n + 1];
}

static inline void sh4SetDR(struct SH4* S, unsigned n, uint64_t v) {
	n &= 14;
	S->regs.fr[n] = (uint32_t) (v >> 32);
	S->regs.fr[n + 1] = (uint32_t) v;
}

// With FPSCR.SZ set, FMOV moves a pair: DRn for an even n, XDn (n - 1 and n of the other bank) for an
// odd one. The even register of the pair is the lower address in memory.
static inline uint32_t* sh4Pair(struct SH4* S, unsigned n) {
	return n & 1 ? &S->regs.xf[n & 14] : &S->regs.fr[n & 14];
}

#include "sh4mod.inc"

// ---- Resets and exceptions

// A reset's registers (table 2.4 and 5.6.1): privileged mode, bank 1, exceptions blocked, all interrupts
// masked, VBR 0, FPSCR H'00040001, and the PC at H'A0000000. code is H'000 for a power-on reset and
// H'020 for a manual one.
static void sh4ResetTo(struct SH4* S, uint32_t code) {
	sh4SetSR(S, SH4_SR_MD | SH4_SR_RB | SH4_SR_BL | SH4_SR_IMASK);
	S->regs.vbr = 0;
	sh4SetFPSCR(S, 0x00040001);
	S->regs.pc = 0xA0000000;
	S->expevt = code;
	SH4_UTLB_CATCH_UP(S);
	S->mmucr = 0;
	S->ccr = 0;
	S->sleeping = false;
	SH4_TLB_CHANGED(S);
	sh4ModulesReset(S, code == SH4_EXC_POWER_ON);
}

// The power-on reset. The registers the manual leaves undefined start at 0.
static void sh4Reset(struct SH4* S) {
	sh4DecodeInit();
	memset(S, 0, sizeof(*S));
	sh4ResetTo(S, SH4_EXC_POWER_ON);
}

// A general exception (5.5): SSR, SPC and SGR saved, EXPEVT set, privileged mode on bank 1 with
// exceptions blocked, and on to VBR + offset. One taken while SR.BL is set is a manual reset instead.
static void sh4Exception(struct SH4* S, uint32_t code, uint32_t spc, uint32_t offset) {
	SH4_ON_EXCEPTION(S, code);
	if (S->regs.sr & SH4_SR_BL) {
		sh4ResetTo(S, SH4_EXC_MANUAL_RESET);
		return;
	}
	S->regs.ssr = S->regs.sr;
	S->regs.spc = spc;
	S->regs.sgr = S->regs.r[15];
	S->expevt = code;
	sh4SetSR(S, S->regs.sr | SH4_SR_MD | SH4_SR_RB | SH4_SR_BL);
	S->regs.pc = S->regs.vbr + offset;
}

// An interrupt of the given level (1-15, or 16 for NMI) and INTEVT code, taken between instructions if
// SR allows it (BL clear and the level above IMASK; a sleeping CPU takes it even with BL set). Returns
// whether it was taken.
static inline bool sh4Interrupt(struct SH4* S, uint32_t intevt, unsigned level) {
	if (((S->regs.sr & SH4_SR_BL) && !S->sleeping) || (level <= ((S->regs.sr >> 4) & 15) && level < 16)) {
		return false;
	}
	S->sleeping = false;
	S->regs.ssr = S->regs.sr;
	S->regs.spc = S->regs.pc;
	S->regs.sgr = S->regs.r[15];
	S->intevt = intevt;
	sh4SetSR(S, S->regs.sr | SH4_SR_MD | SH4_SR_RB | SH4_SR_BL);
	S->regs.pc = S->regs.vbr + SH4_VECTOR_INTERRUPT;
	return true;
}

// ---- Memory

#ifdef SH4_FLAT

static inline bool sh4DataFaults(const struct SH4* S, uint32_t a, unsigned size) {
	(void) S, (void) a, (void) size;
	return false;
}

static inline bool sh4DataOk(struct SH4* S, uint32_t* a, unsigned size, bool write) {
	(void) S, (void) a, (void) size, (void) write;
	return true;
}

static inline bool sh4DataRmw(struct SH4* S, uint32_t* a) {
	(void) S, (void) a;
	return true;
}

#define sh4Rd8(S, a) ((uint32_t) SH4_READ8(S, a))
#define sh4Rd16(S, a) ((uint32_t) SH4_READ16(S, a))
#define sh4Rd32(S, a) ((uint32_t) SH4_READ32(S, a))
#define sh4Rd64(S, a) ((uint64_t) SH4_READ64(S, a))
#define sh4Wr8(S, a, v) SH4_WRITE8(S, a, (v) & 0xFF)
#define sh4Wr16(S, a, v) SH4_WRITE16(S, a, (v) & 0xFFFF)
#define sh4Wr32(S, a, v) SH4_WRITE32(S, a, v)
#define sh4Wr64(S, a, v) SH4_WRITE64(S, a, v)
#define sh4FetchAddr(S, pc) (pc)

static inline bool sh4FetchOk(struct SH4* S, uint32_t* pc, uint32_t spc) {
	(void) S, (void) pc, (void) spc;
	return true;
}

#else

// A data access's address checked (3.3 and 5.6): aligned to its size, and in user mode below
// H'80000000 or in the store queues' area while MMUCR.SQMD allows it. Otherwise an address error.
static inline bool sh4DataFaults(const struct SH4* S, uint32_t a, unsigned size) {
	bool user = !(S->regs.sr & SH4_SR_MD);
	return (a & (size - 1)) || (user && a >= 0x80000000 && !((a >> 26) == 0x38 && !(S->mmucr & 0x200)));
}

// ---- The MMU (section 3 of the hardware manual)

enum { SH4_TLB_V = 0x100, SH4_TLB_D = 0x4, SH4_TLB_SH = 0x2, SH4_MMUCR_AT = 0x1, SH4_MMUCR_TI = 0x4, SH4_MMUCR_SV = 0x100 };

// The offset within a page, by its SZ bits (data array 1's 7 and 4): 1 KB, 4 KB, 64 KB or 1 MB
static inline uint32_t sh4TlbOffset(uint32_t data) {
	static const uint32_t offsets[4] = { 0x3FF, 0xFFF, 0xFFFF, 0xFFFFF };
	return offsets[(data >> 6 & 2) | (data >> 4 & 1)];
}

// Whether an entry translates a virtual address (3.4.3): valid, the same VPN over its page's size, and the
// same ASID as PTEH's unless the page is shared or single virtual mode leaves privileged mode's out
static inline bool sh4TlbMatches(const struct SH4* S, const struct SH4Tlb* e, uint32_t va) {
	if (!(e->data & SH4_TLB_V) || ((e->address ^ va) & ~sh4TlbOffset(e->data) & 0xFFFFFC00)) {
		return false;
	}
	bool asid = !(e->data & SH4_TLB_SH) && (!(S->mmucr & SH4_MMUCR_SV) || !(S->regs.sr & SH4_SR_MD));
	return !asid || ((e->address ^ S->pteh) & 0xFF) == 0;
}

// What sh4TlbMatches() goes by that changes without SH4_TLB_CHANGED(): the page (1 KB, the smallest) and the mode;
// bit 0 set, for none to be 0
static inline uint32_t sh4TlbKey(const struct SH4* S, uint32_t va) {
	return (va & 0xFFFFFC00) | (S->regs.sr & SH4_SR_MD ? 2 : 0) | 1;
}

// sh4UtlbPeek() among the entries: the one that matched last if it matches again, else the first that does.
// Only one that matches alone is kept, so which was last never matters to what is.
static __attribute__((noinline)) int sh4UtlbSearchAll(const struct SH4* S, uint32_t va) {
	int found = -1;
	bool more = false;
	for (int i = 0; i < 64 && !more; ++i) {
		if (sh4TlbMatches(S, &S->utlb[i], va)) {
			more = found >= 0;
			found = more ? found : i;
		}
	}
	struct SH4TlbKept* kept = SH4_TLB_KEPT(S);
	if (kept && found >= 0 && !more) {
		unsigned slot = (va >> 10) % SH4_TLB_KEPT_PAGES;
		kept->utlb[slot].key = sh4TlbKey(S, va);
		kept->utlb[slot].entry = (uint32_t) found;
	}
	return more && sh4TlbMatches(S, &S->utlb[S->utlbLast & 63], va) ? (int) (S->utlbLast & 63) : found;
}

// The UTLB's entry for a virtual address, or -1 (more than one matching, which the manual makes a reset,
// gives the last one used or the first), without moving URC on
static inline int sh4UtlbPeek(const struct SH4* S, uint32_t va) {
	const struct SH4TlbKept* kept = SH4_TLB_KEPT(S);
	unsigned slot = (va >> 10) % SH4_TLB_KEPT_PAGES;
	return kept && kept->utlb[slot].key == sh4TlbKey(S, va) ? (int) kept->utlb[slot].entry : sh4UtlbSearchAll(S, va);
}

// The same for an access. Each search moves URC on, back to 0 at URB when URB isn't 0.
static int sh4UtlbFind(struct SH4* S, uint32_t va) {
	SH4_UTLB_CATCH_UP(S);
	uint32_t urc = ((S->mmucr >> 10) + 1) & 63, urb = (S->mmucr >> 18) & 63;
	S->mmucr = (S->mmucr & ~0xFC00u) | (urb && urc == urb ? 0 : urc) << 10;
	int i = sh4UtlbPeek(S, va);
	if (i >= 0) {
		S->utlbLast = (uint32_t) i;
	}
	return i;
}

// The addresses the MMU translates while MMUCR.AT is set: P0 and U0 (but the operand cache's RAM at
// H'7C000000-H'7FFFFFFF) and P3
static inline bool sh4Translated(uint32_t va) {
	return va < 0x7C000000 || (va >> 29) == 6;
}

// Whether a data access would take an exception (sh4DataOk()'s), changing nothing
static bool sh4DataWouldFault(const struct SH4* S, uint32_t a, unsigned size, bool write) {
	if (sh4DataFaults(S, a, size)) {
		return true;
	}
	if (!(S->mmucr & SH4_MMUCR_AT) || ((a >> 26) != 0x38 && !sh4Translated(a))) {
		return false;
	}
	int i = sh4UtlbPeek(S, a);
	if (i < 0) {
		return true;
	}
	uint32_t data = S->utlb[i].data, pr = (data >> 5) & 3;
	bool allowed = !(S->regs.sr & SH4_SR_MD) ? pr >= 2 && (!write || pr == 3) : !write || (pr & 1);
	return !allowed || (write && !(data & SH4_TLB_D));
}

// An MMU exception: PTEH's VPN and TEA say the address, then the exception as any other
static void sh4MmuException(struct SH4* S, uint32_t va, uint32_t code, uint32_t spc, uint32_t vector) {
	S->pteh = (S->pteh & 0xFF) | (va & 0xFFFFFC00);
	S->tea = va;
	sh4Exception(S, code, spc, vector);
}

// A data access through the UTLB (figure 3.10): the physical address, or false after the exception (a
// miss; a protection violation by PR and the mode; a write to a page not yet dirty). A page mapped to
// area 7's H'1C000000-H'1FFFFFFF reaches P4's registers.
static bool sh4UtlbAccess(struct SH4* S, uint32_t va, bool write, uint32_t* pa) {
	int i = sh4UtlbFind(S, va);
	if (i < 0) {
		sh4MmuException(S, va, write ? SH4_EXC_TLB_MISS_WRITE : SH4_EXC_TLB_MISS_READ, S->at, SH4_VECTOR_TLB_MISS);
		return false;
	}
	uint32_t data = S->utlb[i].data, pr = (data >> 5) & 3;
	bool allowed = !(S->regs.sr & SH4_SR_MD) ? pr >= 2 && (!write || pr == 3) : !write || (pr & 1);
	if (!allowed) {
		sh4MmuException(S, va, write ? SH4_EXC_TLB_PROTECT_WRITE : SH4_EXC_TLB_PROTECT_READ, S->at, SH4_VECTOR_GENERAL);
		return false;
	}
	if (write && !(data & SH4_TLB_D)) {
		sh4MmuException(S, va, SH4_EXC_INITIAL_PAGE_WRITE, S->at, SH4_VECTOR_GENERAL);
		return false;
	}
	uint32_t offset = sh4TlbOffset(data), a = (data & 0x1FFFFC00 & ~offset) | (va & offset);
	*pa = a >= 0x1C000000 ? a | 0xE0000000 : a;
	return true;
}

// An ITLB entry used: LRUI (MMUCR's bits 31-26) as the table in 3.2 has it
static void sh4ItlbUsed(struct SH4* S, unsigned i) {
	static const uint32_t clear[4] = { 0x38, 0x06, 0x01, 0x00 }, set[4] = { 0x00, 0x20, 0x14, 0x0B };
	uint32_t lrui = ((S->mmucr >> 26) & ~clear[i]) | set[i];
	S->mmucr = (S->mmucr & 0x03FFFFFF) | lrui << 26;
}

// The ITLB entry an ITLB miss replaces, by LRUI (entry 0 for a setting the manual prohibits)
static unsigned sh4ItlbVictim(const struct SH4* S) {
	uint32_t lrui = S->mmucr >> 26;
	if ((lrui & 0x38) == 0x38) {
		return 0;
	}
	if ((lrui & 0x26) == 0x06) {
		return 1;
	}
	if ((lrui & 0x15) == 0x01) {
		return 2;
	}
	return (lrui & 0x0B) == 0x00 ? 3 : 0;
}

// What of a UTLB entry's data the ITLB takes: PPN, V, SZ, PR's upper bit, C, SH
enum { SH4_ITLB_DATA = 0x1FFFFDDA };

// A UTLB entry replaced or changed: the ITLB's copy of what it was goes. (The hardware keeps the copy
// until the ITLB needs the room, or software clears it. Compiled code makes no ITLB fetches, so what
// the ITLB holds depends on how much of the program is compiled; this way that changes nothing.)
static void sh4UtlbReplaced(struct SH4* S, const struct SH4Tlb* old, const struct SH4Tlb* now) {
	if (!(old->data & SH4_TLB_V) || (old->address == now->address && !((old->data ^ now->data) & SH4_ITLB_DATA))) {
		return;
	}
	for (int i = 0; i < 4; ++i) {
		if (S->itlb[i].address == old->address && S->itlb[i].data == (old->data & SH4_ITLB_DATA)) {
			S->itlb[i].data &= ~SH4_TLB_V;
		}
	}
}

// An instruction fetch through the ITLB (figure 3.11), filled from the UTLB on a miss (3.5.4): the
// physical address, or false after the exception (spc: where it returns to). Only a search that finds
// nothing moves URC on, though the hardware's do each time: compiled code, which fetches nothing,
// has then moved it as far as the exact CPU. (A miss must, or its page and the data's could replace
// each other for ever.)
static __attribute__((noinline)) bool sh4ItlbSearch(struct SH4* S, uint32_t va, uint32_t spc, uint32_t* pa) {
	struct SH4TlbKept* kept = SH4_TLB_KEPT(S);
	if (kept) {
		kept->fetch.key = 0;  // (another entry may be used now, though the fetch takes an exception)
	}
	int found = -1;
	for (int i = 0; i < 4 && found < 0; ++i) {
		found = sh4TlbMatches(S, &S->itlb[i], va) ? i : -1;
	}
	if (found < 0) {
		int u = sh4UtlbPeek(S, va);
		if (u < 0) {
			sh4UtlbFind(S, va);
			sh4MmuException(S, va, SH4_EXC_TLB_MISS_READ, spc, SH4_VECTOR_TLB_MISS);
			return false;
		}
		found = (int) sh4ItlbVictim(S);
		struct SH4Tlb* e = &S->itlb[found];
		e->address = S->utlb[u].address;
		e->data = S->utlb[u].data & SH4_ITLB_DATA;
		e->assist = S->utlb[u].assist;
	}
	sh4ItlbUsed(S, (unsigned) found);
	uint32_t data = S->itlb[found].data;
	if (!(S->regs.sr & SH4_SR_MD) && !(data & 0x40)) {
		sh4MmuException(S, va, SH4_EXC_TLB_PROTECT_READ, spc, SH4_VECTOR_GENERAL);
		return false;
	}
	uint32_t offset = sh4TlbOffset(data);
	*pa = (data & 0x1FFFFC00 & ~offset) | (va & offset);
	if (kept) {
		kept->fetch.key = sh4TlbKey(S, va);
		kept->fetch.page = data & 0x1FFFFC00 & ~offset;
		kept->fetch.offset = offset;
	}
	return true;
}

// The same for each fetch. One from the page of the fetch before it finds the same entry, and its use changes
// LRUI no more.
static inline bool sh4ItlbAccess(struct SH4* S, uint32_t va, uint32_t spc, uint32_t* pa) {
	const struct SH4TlbKept* kept = SH4_TLB_KEPT(S);
	if (kept && kept->fetch.key == sh4TlbKey(S, va)) {
		*pa = kept->fetch.page | (va & kept->fetch.offset);
		return true;
	}
	return sh4ItlbSearch(S, va, spc, pa);
}

// An instruction's address with MMUCR.AT set, translated where the MMU translates; false after the
// exception (spc: where it returns to)
static inline bool sh4FetchOk(struct SH4* S, uint32_t* pc, uint32_t spc) {
	return !(S->mmucr & SH4_MMUCR_AT) || !sh4Translated(*pc) || sh4ItlbAccess(S, *pc, spc, pc);
}

// The memory-mapped TLB arrays in P4 (3.7): the ITLB's address array at H'F2000000 and data arrays at
// H'F3000000 (1) and H'F3800000 (2), the UTLB's at H'F6000000 and H'F7000000/H'F7800000, the entry in
// the address's bits 9-8 or 13-8. V (and the UTLB's D) are kept in the data array, read and written from
// either side.
static uint32_t sh4TlbArrayRead(const struct SH4* S, uint32_t a) {
	bool itlb = (a >> 24) == 0xF2 || (a >> 24) == 0xF3;
	const struct SH4Tlb* e = itlb ? &S->itlb[(a >> 8) & 3] : &S->utlb[(a >> 8) & 63];
	switch (a >> 24) {
	case 0xF2: return (e->address & 0xFFFFFCFF) | (e->data & SH4_TLB_V);
	case 0xF6: return (e->address & 0xFFFFFCFF) | (e->data & SH4_TLB_V) | (e->data & SH4_TLB_D) << 7;
	}
	return a & 0x800000 ? e->assist : e->data;
}

static void sh4TlbArrayWriteOf(struct SH4* S, uint32_t a, uint32_t v);

static void sh4TlbArrayWrite(struct SH4* S, uint32_t a, uint32_t v) {
	const struct SH4Tlb* e = &S->utlb[(a >> 8) & 63];
	struct SH4Tlb old = *e;
	sh4TlbArrayWriteOf(S, a, v);
	sh4UtlbReplaced(S, &old, e);
	SH4_TLB_CHANGED(S);
}

static void sh4TlbArrayWriteOf(struct SH4* S, uint32_t a, uint32_t v) {
	switch (a >> 24) {
	case 0xF2: {
		struct SH4Tlb* e = &S->itlb[(a >> 8) & 3];
		e->address = v & 0xFFFFFCFF;
		e->data = (e->data & ~SH4_TLB_V) | (v & SH4_TLB_V);
		return;
	}
	case 0xF3: {
		struct SH4Tlb* e = &S->itlb[(a >> 8) & 3];
		if (a & 0x800000) {
			e->assist = v & 0xF;
		} else {
			e->data = v & 0x1FFFFDDA;
		}
		return;
	}
	case 0xF6:
		if (a & 0x80) {
			// associative: the entries that match the VPN given (with PTEH's ASID) take its D and V, the
			// ITLB's its V; no match, no change
			uint32_t va = v & 0xFFFFFC00;
			for (int i = 0; i < 64; ++i) {
				if (sh4TlbMatches(S, &S->utlb[i], va)) {
					S->utlb[i].data = (S->utlb[i].data & ~(SH4_TLB_V | SH4_TLB_D)) | (v & SH4_TLB_V) | (v >> 7 & SH4_TLB_D);
					break;
				}
			}
			for (int i = 0; i < 4; ++i) {
				if (sh4TlbMatches(S, &S->itlb[i], va)) {
					S->itlb[i].data = (S->itlb[i].data & ~SH4_TLB_V) | (v & SH4_TLB_V);
					break;
				}
			}
		} else {
			struct SH4Tlb* e = &S->utlb[(a >> 8) & 63];
			e->address = v & 0xFFFFFCFF;
			e->data = (e->data & ~(SH4_TLB_V | SH4_TLB_D)) | (v & SH4_TLB_V) | (v >> 7 & SH4_TLB_D);
		}
		return;
	case 0xF7: {
		struct SH4Tlb* e = &S->utlb[(a >> 8) & 63];
		if (a & 0x800000) {
			e->assist = v & 0xF;
		} else {
			e->data = v & 0x1FFFFDFF;
		}
		return;
	}
	}
}

// A data access's address checked first (3.3 and 5.6): aligned, and in user mode under H'80000000 or in
// the store queues as SQMD allows (else an address error); then, with MMUCR.AT set, translated where the
// MMU translates. *a becomes the address to access, or false after the exception. A store queue's
// address goes through the UTLB's checks and stays as it is (4.7.4).
static inline bool sh4DataOk(struct SH4* S, uint32_t* a, unsigned size, bool write) {
	if (sh4DataFaults(S, *a, size)) {
		S->tea = *a;
		sh4Exception(S, write ? SH4_EXC_ADDRESS_WRITE : SH4_EXC_ADDRESS_READ, S->at, SH4_VECTOR_GENERAL);
		return false;
	}
	if (!(S->mmucr & SH4_MMUCR_AT)) {
		return true;
	}
	if ((*a >> 26) == 0x38) {
		uint32_t unused;
		return sh4UtlbAccess(S, *a, write, &unused);
	}
	return !sh4Translated(*a) || sh4UtlbAccess(S, *a, write, a);
}

// A read-modify-write's address (AND.B, OR.B, XOR.B, TAS.B): checked as a read, then as a write
static inline bool sh4DataRmw(struct SH4* S, uint32_t* a) {
	uint32_t va = *a;
	return sh4DataOk(S, a, 1, false) && sh4DataOk(S, &va, 1, true);
}

// Whether a P4 address is one of the TLB arrays: H'F2000000-H'F3FFFFFF or H'F6000000-H'F7FFFFFF
static inline bool sh4TlbArray(uint32_t a) {
	return (a >> 25) == 0x79 || (a >> 25) == 0x7B;
}

// P4 (H'E0000000 up): the store queues, and the control registers: the cache and TLB controller's here,
// the other modules' in sh4mod.inc, and any other to the machine. The TLB arrays are the MMU's; the cache
// arrays read as 0.
static uint32_t sh4P4Read(struct SH4* S, uint32_t a, unsigned size) {
	SH4_ON_OTHER(S);
	if (a < 0xFF000000) {
		return sh4TlbArray(a) ? sh4TlbArrayRead(S, a) : 0;
	}
	switch (a) {
	case 0xFF000000: return S->pteh;
	case 0xFF000004: return S->ptel;
	case 0xFF000008: return S->ttb;
	case 0xFF00000C: return S->tea;
	case 0xFF000010: SH4_UTLB_CATCH_UP(S); return S->mmucr;
	case 0xFF00001C: return S->ccr;
	case 0xFF000020: return S->tra;
	case 0xFF000024: return S->expevt;
	case 0xFF000028: return S->intevt;
	// PVR (appendix J): the SH7750's version, H'040205xx, its low byte as a Dreamcast's SH7091 reads
	// (Flycast's note: docs/notes/flycast.md); PRR (H'FF000044) is undefined on the SH7750
	case 0xFF000030: return 0x040205C1;
	case 0xFF000044: return 0;
	case 0xFF000034: return S->ptea;
	case 0xFF000038: return S->qacr[0];
	case 0xFF00003C: return S->qacr[1];
	}
	bool known;
	uint32_t v = sh4ModuleRead(S, a, size, &known);
	return known ? v : SH4_IO_READ(S, a, size);
}

static void sh4P4Write(struct SH4* S, uint32_t a, unsigned size, uint32_t v) {
	SH4_ON_OTHER(S);
	if (a < 0xE4000000) {
		S->sq[(a >> 5) & 1][(a >> 2) & 7] = v;
		return;
	}
	if (a < 0xFF000000) {
		if (sh4TlbArray(a)) {
			sh4TlbArrayWrite(S, a, v);
		}
		return;
	}
	switch (a) {
	case 0xFF000000: S->pteh = v & 0xFFFFFCFF; SH4_TLB_CHANGED(S); return;
	case 0xFF000004: S->ptel = v & 0x1FFFFDFF; return;
	case 0xFF000008: S->ttb = v; return;
	case 0xFF00000C: S->tea = v; return;
	case 0xFF000010:
		// TI (bit 2) invalidates every TLB entry and reads as 0. The machine is told to look again: a
		// recompiler that runs untranslated code hands over while AT is set.
		SH4_UTLB_CATCH_UP(S);
		if (v & SH4_MMUCR_TI) {
			for (int i = 0; i < 64; ++i) {
				S->utlb[i].data &= ~SH4_TLB_V;
			}
			for (int i = 0; i < 4; ++i) {
				S->itlb[i].data &= ~SH4_TLB_V;
			}
		}
		S->mmucr = v & 0xFCFCFF01;
		S->nextEvent = S->cycles;
		SH4_TLB_CHANGED(S);
		return;
	case 0xFF00001C: S->ccr = v & 0x89AF; return;
	case 0xFF000020: S->tra = v & 0x3FC; return;
	case 0xFF000024: S->expevt = v & 0xFFF; return;
	case 0xFF000028: S->intevt = v & 0xFFF; return;
	case 0xFF000034: S->ptea = v & 0xF; return;
	case 0xFF000038: S->qacr[0] = v & 0x1C; return;
	case 0xFF00003C: S->qacr[1] = v & 0x1C; return;
	}
	if (!sh4ModuleWrite(S, a, size, v)) {
		SH4_IO_WRITE(S, a, size, v);
	}
}

// The operand cache's RAM (CCR.ORA set): H'7C000000-H'7FFFFFFF, RAM area 1 or 2 by address bit 13 (bit
// 25 in OC index mode, CCR.OIX), the 4 KB of each repeated through the range (the hardware manual's
// 4.3.6). Without ORA these addresses are P0's and go out to area 7.
enum { SH4_CCR_ORA = 0x20, SH4_CCR_OIX = 0x80 };
static inline bool sh4OcRam(const struct SH4* S, uint32_t a) {
	return (a >> 26) == 0x1F && (S->ccr & SH4_CCR_ORA);
}

static inline uint8_t* sh4OcRamAt(struct SH4* S, uint32_t a) {
	uint32_t area = (S->ccr & SH4_CCR_OIX ? a >> 25 : a >> 13) & 1;
	return S->ocram + (area << 12 | (a & 0xFFF));
}

static inline uint32_t sh4OcRamRead(struct SH4* S, uint32_t a, unsigned size) {
	SH4_ON_OTHER(S);
	const uint8_t* p = sh4OcRamAt(S, a);
	switch (size) {
	case 1: return p[0];
	case 2: return (uint32_t) (p[0] | p[1] << 8);
	}
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static inline void sh4OcRamWrite(struct SH4* S, uint32_t a, unsigned size, uint32_t v) {
	SH4_ON_OTHER(S);
	uint8_t* p = sh4OcRamAt(S, a);
	for (unsigned i = 0; i < size; ++i) {
		p[i] = (uint8_t) (v >> 8 * i);
	}
}

// Areas 0-7 by their 29-bit physical address. The MMU (MMUCR.AT) isn't translated yet: addresses go
// through as if it were off.
static inline uint32_t sh4Rd8(struct SH4* S, uint32_t a) {
	if (a >= 0xE0000000) {
		return (uint8_t) sh4P4Read(S, a, 1);
	}
	return sh4OcRam(S, a) ? sh4OcRamRead(S, a, 1) : (uint32_t) SH4_READ8(S, a & 0x1FFFFFFF);
}

static inline uint32_t sh4Rd16(struct SH4* S, uint32_t a) {
	if (a >= 0xE0000000) {
		return (uint16_t) sh4P4Read(S, a, 2);
	}
	return sh4OcRam(S, a) ? sh4OcRamRead(S, a, 2) : (uint32_t) SH4_READ16(S, a & 0x1FFFFFFF);
}

static inline uint32_t sh4Rd32(struct SH4* S, uint32_t a) {
	if (a >= 0xE0000000) {
		return sh4P4Read(S, a, 4);
	}
	return sh4OcRam(S, a) ? sh4OcRamRead(S, a, 4) : (uint32_t) SH4_READ32(S, a & 0x1FFFFFFF);
}

static inline uint64_t sh4Rd64(struct SH4* S, uint32_t a) {
	if (a >= 0xE0000000) {
		return sh4P4Read(S, a, 4) | (uint64_t) sh4P4Read(S, a + 4, 4) << 32;
	}
	if (sh4OcRam(S, a)) {
		return sh4OcRamRead(S, a, 4) | (uint64_t) sh4OcRamRead(S, a + 4, 4) << 32;
	}
	return SH4_READ64(S, a & 0x1FFFFFFF);
}

static inline void sh4Wr8(struct SH4* S, uint32_t a, uint32_t v) {
	if (a >= 0xE0000000) {
		sh4P4Write(S, a, 1, v & 0xFF);
	} else if (sh4OcRam(S, a)) {
		sh4OcRamWrite(S, a, 1, v);
	} else {
		SH4_WRITE8(S, a & 0x1FFFFFFF, v & 0xFF);
	}
}

static inline void sh4Wr16(struct SH4* S, uint32_t a, uint32_t v) {
	if (a >= 0xE0000000) {
		sh4P4Write(S, a, 2, v & 0xFFFF);
	} else if (sh4OcRam(S, a)) {
		sh4OcRamWrite(S, a, 2, v);
	} else {
		SH4_WRITE16(S, a & 0x1FFFFFFF, v & 0xFFFF);
	}
}

static inline void sh4Wr32(struct SH4* S, uint32_t a, uint32_t v) {
	if (a >= 0xE0000000) {
		sh4P4Write(S, a, 4, v);
	} else if (sh4OcRam(S, a)) {
		sh4OcRamWrite(S, a, 4, v);
	} else {
		SH4_WRITE32(S, a & 0x1FFFFFFF, v);
	}
}

static inline void sh4Wr64(struct SH4* S, uint32_t a, uint64_t v) {
	if (a >= 0xE0000000) {
		sh4P4Write(S, a, 4, (uint32_t) v);
		sh4P4Write(S, a + 4, 4, (uint32_t) (v >> 32));
	} else if (sh4OcRam(S, a)) {
		sh4OcRamWrite(S, a, 4, (uint32_t) v);
		sh4OcRamWrite(S, a + 4, 4, (uint32_t) (v >> 32));
	} else {
		SH4_WRITE64(S, a & 0x1FFFFFFF, v);
	}
}

#define sh4FetchAddr(S, pc) ((pc) & 0x1FFFFFFF)

#endif

// Loads and stores in an instruction: the address checked first, so an exception leaves everything as
// it was (the re-execution type), then the access.
#define LOAD(size, bits, address, dst)                    \
	do {                                                  \
		uint32_t a_ = (address);                          \
		if (!sh4DataOk(S, &a_, size, false)) return false; \
		dst = sh4Rd##bits(S, a_);                         \
	} while (0)
#define STORE(size, bits, address, value)                \
	do {                                                 \
		uint32_t a_ = (address);                         \
		if (!sh4DataOk(S, &a_, size, true)) return false; \
		sh4Wr##bits(S, a_, value);                       \
	} while (0)

// ---- The FPU's exceptions (6.5)

#define FPU_RZ ((S->regs.fpscr & SH4_FPSCR_RM) == 1)
#define FPU_DN ((S->regs.fpscr & SH4_FPSCR_DN) != 0)
#define FPU_ENABLED(bits) ((S->regs.fpscr >> SH4_FPSCR_ENABLE_SHIFT) & (bits))

// clear_cause()
static inline void sh4FpuBegin(struct SH4* S) {
	S->regs.fpscr &= ~(0x3Fu << SH4_FPSCR_CAUSE_SHIFT);
}

// set_V() and the others: the cause, and the flag (the FPU error has none).
static inline void sh4FpuSet(struct SH4* S, unsigned bits) {
	S->regs.fpscr |= bits << SH4_FPSCR_CAUSE_SHIFT | (bits & 0x1F) << SH4_FPSCR_FLAG_SHIFT;
}

static inline bool sh4FpuTrap(struct SH4* S) {
	sh4Exception(S, SH4_EXC_FPU, S->at, SH4_VECTOR_GENERAL);
	return false;
}

// set_E(): a denormalized operand with FPSCR.DN clear, which always traps.
static inline bool sh4FpuError(struct SH4* S) {
	sh4FpuSet(S, SH4_FPE_E);
	return sh4FpuTrap(S);
}

// invalid(): the quiet NaN written, unless the invalid operation exception is enabled.
static inline bool sh4FpuInvalidS(struct SH4* S, uint32_t* dst) {
	sh4FpuSet(S, SH4_FPE_V);
	if (FPU_ENABLED(SH4_FPE_V)) {
		return sh4FpuTrap(S);
	}
	*dst = SH4_QNAN_S;
	return true;
}

static inline bool sh4FpuInvalidD(struct SH4* S, unsigned n) {
	sh4FpuSet(S, SH4_FPE_V);
	if (FPU_ENABLED(SH4_FPE_V)) {
		return sh4FpuTrap(S);
	}
	sh4SetDR(S, n, SH4_QNAN_D);
	return true;
}

// dz(): division by zero, an infinity written unless that exception is enabled.
static inline bool sh4FpuDivZeroS(struct SH4* S, uint32_t* dst, uint32_t sign) {
	sh4FpuSet(S, SH4_FPE_Z);
	if (FPU_ENABLED(SH4_FPE_Z)) {
		return sh4FpuTrap(S);
	}
	*dst = sign | 0x7F800000;
	return true;
}

static inline bool sh4FpuDivZeroD(struct SH4* S, unsigned n, uint64_t sign) {
	sh4FpuSet(S, SH4_FPE_Z);
	if (FPU_ENABLED(SH4_FPE_Z)) {
		return sh4FpuTrap(S);
	}
	sh4SetDR(S, n, sign | 0x7FF0000000000000ull);
	return true;
}

// check_single_exception(): an overflow is the largest number toward zero, a tiny result is zero with
// FPSCR.DN, and the result is written unless overflow, underflow or inexact is enabled: any of those
// enabled makes the instruction trap, whether it raised them or not.
static unsigned sh4CheckS(struct SH4* S, float* r, bool inexact) {
	unsigned c = inexact ? SH4_FPE_I : 0;
	if (isinf(*r)) {
		c |= SH4_FPE_O | SH4_FPE_I;
		if (FPU_RZ) {
			*r = copysignf(FLT_MAX, *r);
		}
	}
	if (fabsf(*r) < FLT_MIN) {
		if (FPU_DN && *r != 0) {
			c |= SH4_FPE_I;
			*r = copysignf(0.0f, *r);
		}
		if (c & SH4_FPE_I) {
			c |= SH4_FPE_U;
		}
	}
	return c;
}

static bool sh4StoreS(struct SH4* S, uint32_t* dst, float r, bool inexact) {
	sh4FpuSet(S, sh4CheckS(S, &r, inexact));
	if (FPU_ENABLED(SH4_FPE_O | SH4_FPE_U | SH4_FPE_I)) {
		return sh4FpuTrap(S);
	}
	*dst = sh4FBits(r);
	return true;
}

// check_double_exception()
static bool sh4StoreD(struct SH4* S, unsigned n, double r, bool inexact) {
	unsigned c = inexact ? SH4_FPE_I : 0;
	if (isinf(r)) {
		c |= SH4_FPE_O | SH4_FPE_I;
		if (FPU_RZ) {
			r = copysign(DBL_MAX, r);
		}
	}
	if (fabs(r) < DBL_MIN) {
		if (FPU_DN && r != 0) {
			c |= SH4_FPE_I;
			r = copysign(0.0, r);
		}
		if (c & SH4_FPE_I) {
			c |= SH4_FPE_U;
		}
	}
	sh4FpuSet(S, c);
	if (FPU_ENABLED(SH4_FPE_O | SH4_FPE_U | SH4_FPE_I)) {
		return sh4FpuTrap(S);
	}
	sh4SetDR(S, n, sh4DBits(r));
	return true;
}

// ---- Balanced float: FIPR and FTRV (and in sh4FpuOp() the other single-precision arithmetic) in the
// host's single precision, without the chip's rounding, causes or exceptions, in the order the
// recompiler's code works them (so both give the same bits).

#ifndef SH4_LEAN_FLOAT
#define SH4_LEAN_FLOAT(S) false
#endif

// FVm . FVn: the products added in pairs, then the pairs
static uint32_t sh4LeanFipr(const uint32_t* a, const uint32_t* b) {
	float p[4];
	for (int i = 0; i < 4; ++i) {
		p[i] = sh4F(a[i]) * sh4F(b[i]);
	}
	return sh4FBits((p[0] + p[1]) + (p[2] + p[3]));
}

// XMTRX times FVn into FVn: XMTRX's columns (XF0-3, XF4-7, ...) scaled by FVn's elements and added in turn
static void sh4LeanFtrv(uint32_t* v, const uint32_t* xf) {
	float r[4], x[4];
	for (int j = 0; j < 4; ++j) {
		x[j] = sh4F(v[j]);
	}
	for (int i = 0; i < 4; ++i) {
		r[i] = ((sh4F(xf[i]) * x[0] + sh4F(xf[4 + i]) * x[1]) + sh4F(xf[8 + i]) * x[2]) + sh4F(xf[12 + i]) * x[3];
	}
	for (int i = 0; i < 4; ++i) {
		v[i] = sh4FBits(r[i]);
	}
}

// ---- FPU arithmetic

enum { SH4_FADD, SH4_FSUB, SH4_FMUL, SH4_FDIV };

// FADD, FSUB, FMUL and FDIV in single precision: FRn op FRm into FRn, by the special cases of their
// tables in section 9 and otherwise rounded as FPSCR.RM says.
static bool sh4ArithS(struct SH4* S, int op, unsigned n, unsigned m) {
	bool dn = FPU_DN;
	uint32_t* dst = &S->regs.fr[n];
	uint32_t a = S->regs.fr[n], b = S->regs.fr[m];
	if (op == SH4_FSUB) {
		b ^= 0x80000000;
	}
	int ta = sh4TypeS(a, dn), tb = sh4TypeS(b, dn);
	sh4FpuBegin(S);
	if (ta == SH4_FP_SNAN || tb == SH4_FP_SNAN) {
		return sh4FpuInvalidS(S, dst);
	}
	if (ta == SH4_FP_QNAN || tb == SH4_FP_QNAN) {
		*dst = SH4_QNAN_S;
		return true;
	}
	uint32_t sign = (a ^ b) & 0x80000000;
	if (ta == SH4_FP_DENORM || tb == SH4_FP_DENORM) {
		if (op == SH4_FDIV && sh4IsZero(tb)) {
			return sh4FpuDivZeroS(S, dst, sign);  // FDIV's table: a zero divisor comes first
		}
		return sh4FpuError(S);
	}
	float x = sh4ValueS(a, ta), y = sh4ValueS(b, tb);
	double hi, lo = 0;
	switch (op) {
	case SH4_FADD:
	case SH4_FSUB:
		if (sh4IsInf(ta) && sh4IsInf(tb) && ta != tb) {
			return sh4FpuInvalidS(S, dst);
		}
		if (ta != SH4_FP_NORM || tb != SH4_FP_NORM) {
			*dst = sh4FBits(x + y);  // a zero or an infinity in it: exact
			return true;
		}
		hi = sh4TwoSum(x, y, &lo);
		break;
	case SH4_FMUL:
		if ((sh4IsInf(ta) && sh4IsZero(tb)) || (sh4IsZero(ta) && sh4IsInf(tb))) {
			return sh4FpuInvalidS(S, dst);
		}
		if (ta != SH4_FP_NORM || tb != SH4_FP_NORM) {
			*dst = sh4FBits(x * y);
			return true;
		}
		hi = (double) x * y;
		break;
	default:
		if ((sh4IsZero(ta) && sh4IsZero(tb)) || (sh4IsInf(ta) && sh4IsInf(tb))) {
			return sh4FpuInvalidS(S, dst);
		}
		if (sh4IsZero(tb) && !sh4IsInf(ta)) {
			return sh4FpuDivZeroS(S, dst, sign);
		}
		if (ta != SH4_FP_NORM || tb != SH4_FP_NORM) {
			*dst = sh4FBits(x / y);
			return true;
		}
		hi = sh4ExactDiv(x, y, &lo);
		break;
	}
	bool inexact;
	float r = sh4RoundS(hi, lo, FPU_RZ, &inexact);
	return sh4StoreS(S, dst, r, inexact);
}

// The same in double precision on DRn and DRm.
static bool sh4ArithD(struct SH4* S, int op, unsigned n, unsigned m) {
	bool dn = FPU_DN;
	uint64_t a = sh4GetDR(S, n), b = sh4GetDR(S, m);
	if (op == SH4_FSUB) {
		b ^= 0x8000000000000000ull;
	}
	int ta = sh4TypeD(a, dn), tb = sh4TypeD(b, dn);
	sh4FpuBegin(S);
	if (ta == SH4_FP_SNAN || tb == SH4_FP_SNAN) {
		return sh4FpuInvalidD(S, n);
	}
	if (ta == SH4_FP_QNAN || tb == SH4_FP_QNAN) {
		sh4SetDR(S, n, SH4_QNAN_D);
		return true;
	}
	uint64_t sign = (a ^ b) & 0x8000000000000000ull;
	if (ta == SH4_FP_DENORM || tb == SH4_FP_DENORM) {
		if (op == SH4_FDIV && sh4IsZero(tb)) {
			return sh4FpuDivZeroD(S, n, sign);
		}
		return sh4FpuError(S);
	}
	double x = sh4ValueD(a, ta), y = sh4ValueD(b, tb);
	double hi, lo = 0;
	switch (op) {
	case SH4_FADD:
	case SH4_FSUB:
		if (sh4IsInf(ta) && sh4IsInf(tb) && ta != tb) {
			return sh4FpuInvalidD(S, n);
		}
		if (ta != SH4_FP_NORM || tb != SH4_FP_NORM) {
			sh4SetDR(S, n, sh4DBits(x + y));
			return true;
		}
		hi = sh4TwoSum(x, y, &lo);
		break;
	case SH4_FMUL:
		if ((sh4IsInf(ta) && sh4IsZero(tb)) || (sh4IsZero(ta) && sh4IsInf(tb))) {
			return sh4FpuInvalidD(S, n);
		}
		if (ta != SH4_FP_NORM || tb != SH4_FP_NORM) {
			sh4SetDR(S, n, sh4DBits(x * y));
			return true;
		}
		hi = sh4TwoProduct(x, y, &lo);
		break;
	default:
		if ((sh4IsZero(ta) && sh4IsZero(tb)) || (sh4IsInf(ta) && sh4IsInf(tb))) {
			return sh4FpuInvalidD(S, n);
		}
		if (sh4IsZero(tb) && !sh4IsInf(ta)) {
			return sh4FpuDivZeroD(S, n, sign);
		}
		if (ta != SH4_FP_NORM || tb != SH4_FP_NORM) {
			sh4SetDR(S, n, sh4DBits(x / y));
			return true;
		}
		hi = sh4ExactDiv(x, y, &lo);
		break;
	}
	bool inexact;
	double r = sh4RoundD(hi, lo, FPU_RZ, &inexact);
	return sh4StoreD(S, n, r, inexact);
}

// FMAC FR0,FRm,FRn: FR0 * FRm + FRn with one rounding (normal_fmac). When the product is a zero and
// FRn is too, the zero's sign is the three signs' exclusive or, as section 9's FMAC gives it.
static bool sh4Fmac(struct SH4* S, unsigned n, unsigned m) {
	bool dn = FPU_DN;
	uint32_t* dst = &S->regs.fr[n];
	uint32_t a = S->regs.fr[0], b = S->regs.fr[m], c = S->regs.fr[n];
	int ta = sh4TypeS(a, dn), tb = sh4TypeS(b, dn), tc = sh4TypeS(c, dn);
	sh4FpuBegin(S);
	if (ta == SH4_FP_SNAN || tb == SH4_FP_SNAN || tc == SH4_FP_SNAN) {
		return sh4FpuInvalidS(S, dst);
	}
	if (ta == SH4_FP_QNAN || tb == SH4_FP_QNAN) {
		*dst = SH4_QNAN_S;
		return true;
	}
	if (ta == SH4_FP_DENORM || tb == SH4_FP_DENORM) {
		return sh4FpuError(S);
	}
	bool pInf = sh4IsInf(ta) || sh4IsInf(tb), pZero = sh4IsZero(ta) || sh4IsZero(tb);
	if (pInf && pZero) {
		return sh4FpuInvalidS(S, dst);
	}
	if (tc == SH4_FP_DENORM) {
		return sh4FpuError(S);
	}
	if (tc == SH4_FP_QNAN) {
		*dst = SH4_QNAN_S;
		return true;
	}
	uint32_t ps = (a ^ b) & 0x80000000;
	if (pInf) {
		if (sh4IsInf(tc) && (c & 0x80000000) != ps) {
			return sh4FpuInvalidS(S, dst);
		}
		*dst = ps | 0x7F800000;
		return true;
	}
	if (sh4IsInf(tc)) {
		return true;
	}
	if (pZero) {
		*dst = sh4IsZero(tc) ? (ps ^ c) & 0x80000000 : c;
		return true;
	}
	double p = (double) sh4F(a) * sh4F(b), lo;
	double hi = sh4TwoSum(p, sh4IsZero(tc) ? 0.0 : (double) sh4F(c), &lo);
	bool inexact;
	float r = sh4RoundS(hi, lo, FPU_RZ, &inexact);
	return sh4StoreS(S, dst, r, inexact);
}

// FSQRT: written unless the inexact exception is enabled (whether or not the root is exact).
static bool sh4Fsqrt(struct SH4* S, unsigned n) {
	bool dn = FPU_DN, pr = S->regs.fpscr & SH4_FPSCR_PR;
	uint64_t v = pr ? sh4GetDR(S, n) : S->regs.fr[n];
	int t = pr ? sh4TypeD(v, dn) : sh4TypeS((uint32_t) v, dn);
	bool negative = pr ? v >> 63 : v >> 31;
	sh4FpuBegin(S);
	switch (t) {
	case SH4_FP_NORM:
		if (negative) {
			break;
		}
		{
			double lo, hi;
			bool inexact;
			if (pr) {
				hi = sh4ExactSqrt(sh4D(v), &lo);
				hi = sh4RoundD(hi, lo, FPU_RZ, &inexact);
			} else {
				hi = sh4ExactSqrt(sh4F((uint32_t) v), &lo);
				hi = sh4RoundS(hi, lo, FPU_RZ, &inexact);
			}
			if (inexact) {
				sh4FpuSet(S, SH4_FPE_I);
			}
			if (FPU_ENABLED(SH4_FPE_I)) {
				return sh4FpuTrap(S);
			}
			if (pr) {
				sh4SetDR(S, n, sh4DBits(hi));
			} else {
				S->regs.fr[n] = sh4FBits((float) hi);
			}
		}
		return true;
	case SH4_FP_DENORM:
		if (!negative) {
			return sh4FpuError(S);
		}
		break;
	case SH4_FP_PZERO:
	case SH4_FP_NZERO:
		// the root of a zero is itself (a denormalized number made zero by FPSCR.DN is written as one)
		if (pr) {
			sh4SetDR(S, n, v & 0x8000000000000000ull);
		} else {
			S->regs.fr[n] = (uint32_t) v & 0x80000000;
		}
		return true;
	case SH4_FP_PINF:
		return true;
	case SH4_FP_QNAN:
		if (pr) {
			sh4SetDR(S, n, SH4_QNAN_D);
		} else {
			S->regs.fr[n] = SH4_QNAN_S;
		}
		return true;
	}
	return pr ? sh4FpuInvalidD(S, n) : sh4FpuInvalidS(S, &S->regs.fr[n]);
}

// FCMP/EQ and FCMP/GT (fcmp_chk): a signaling NaN is invalid; a quiet one makes EQ false and GT invalid.
// The invalid operation leaves T clear unless it is enabled and traps.
static bool sh4Fcmp(struct SH4* S, bool gt, unsigned n, unsigned m) {
	bool dn = FPU_DN, pr = S->regs.fpscr & SH4_FPSCR_PR;
	int ta, tb;
	double x, y;
	if (pr) {
		uint64_t a = sh4GetDR(S, n), b = sh4GetDR(S, m);
		ta = sh4TypeD(a, dn), tb = sh4TypeD(b, dn);
		x = sh4ValueD(a, ta), y = sh4ValueD(b, tb);
	} else {
		uint32_t a = S->regs.fr[n], b = S->regs.fr[m];
		ta = sh4TypeS(a, dn), tb = sh4TypeS(b, dn);
		x = sh4ValueS(a, ta), y = sh4ValueS(b, tb);
	}
	sh4FpuBegin(S);
	if (ta == SH4_FP_SNAN || tb == SH4_FP_SNAN || (gt && (ta == SH4_FP_QNAN || tb == SH4_FP_QNAN))) {
		sh4FpuSet(S, SH4_FPE_V);
		if (FPU_ENABLED(SH4_FPE_V)) {
			return sh4FpuTrap(S);
		}
		S->regs.sr &= ~SH4_SR_T;
		return true;
	}
	bool t = gt ? x > y : x == y;  // a quiet NaN compares unequal
	S->regs.sr = (S->regs.sr & ~SH4_SR_T) | t;
	return true;
}

// ---- Execution

static bool sh4ExecuteId(struct SH4* S, uint32_t pc, uint32_t op, unsigned id, bool slot);
static bool sh4Execute(struct SH4* S, uint32_t pc, uint32_t op, bool slot);

// A delayed branch's slot: the instruction after the branch at pc. Returns false if it took an exception,
// which returns to the branch.
static bool sh4Slot(struct SH4* S, uint32_t pc) {
	uint32_t a = pc + 2;
	if (!sh4FetchOk(S, &a, pc)) {
		return false;
	}
	return sh4Execute(S, pc + 2, SH4_FETCH(S, sh4FetchAddr(S, a)), true);
}

#define RN S->regs.r[(op >> 8) & 15]
#define RM S->regs.r[(op >> 4) & 15]
#define R0 S->regs.r[0]
#define N ((op >> 8) & 15)
#define M ((op >> 4) & 15)
#define T (S->regs.sr & SH4_SR_T)
#define SET_T(c) (S->regs.sr = (S->regs.sr & ~SH4_SR_T) | ((c) ? SH4_SR_T : 0))
#define SIMM ((uint32_t) (int32_t) (int8_t) op)
#define UIMM (op & 0xFF)
#define FRN S->regs.fr[N]
#define FRM S->regs.fr[M]
#define PR_SET (S->regs.fpscr & SH4_FPSCR_PR)
#define SZ_SET (S->regs.fpscr & SH4_FPSCR_SZ)

// Executes op, the instruction at pc (in a delayed branch's slot if slot). Returns false if it took an
// exception.
static bool sh4Execute(struct SH4* S, uint32_t pc, uint32_t op, bool slot) {
	return sh4ExecuteId(S, pc, op, sh4OpOf[op], slot);
}

// PREF: with a store queue's address, the queue sent out (the operand cache isn't a cache here, so any
// other address does nothing). Returns false if it took an exception. From sh4ExecuteId(), and from the
// recompiler's helper for it (dc.c).
static inline bool sh4Pref(struct SH4* S, uint32_t op) {
#ifndef SH4_FLAT
	// A store queue sent out: the address's bits 25-5 with QACR's 28-26 (3.7 of the hardware manual)
	if ((RN >> 26) == 0x38) {
		if (!(S->regs.sr & SH4_SR_MD) && (S->mmucr & 0x200)) {
			S->tea = RN;
			sh4Exception(S, SH4_EXC_ADDRESS_READ, S->at, SH4_VECTOR_GENERAL);
			return false;
		}
		// With MMUCR.AT set, the UTLB gives the address instead, checked as a read (4.6.5)
		unsigned q = (RN >> 5) & 1;
		uint32_t a = (S->qacr[q] & 0x1C) << 24 | (RN & 0x03FFFFE0);
		if (S->mmucr & SH4_MMUCR_AT) {
			if (!sh4UtlbAccess(S, RN, false, &a)) {
				return false;
			}
			a &= 0x1FFFFFE0;
		}
#ifdef SH4_SQ_BURST
		SH4_SQ_BURST(S, a, S->sq[q]);
#else
		for (int i = 0; i < 8; ++i) {
			SH4_WRITE32(S, a + 4 * i, S->sq[q][i]);
		}
#endif
	}
#endif
	return true;
}

// The FPU's arithmetic, from sh4ExecuteId() once its checks are done, and from the recompiler's
// helper for one instruction (dc.c), where id is a constant and this folds to that instruction.
static inline __attribute__((always_inline)) bool sh4FpuOp(struct SH4* S, uint32_t op, unsigned id) {
	if (SH4_LEAN_FLOAT(S) && !PR_SET) {
		// Balanced float: single precision in the host's, rounded to nearest, without causes or
		// exceptions (as the recompiler's code does it)
		switch (id) {
		case SH4_OP_FADD: FRN = sh4FBits(sh4F(FRN) + sh4F(FRM)); return true;
		case SH4_OP_FSUB: FRN = sh4FBits(sh4F(FRN) - sh4F(FRM)); return true;
		case SH4_OP_FMUL: FRN = sh4FBits(sh4F(FRN) * sh4F(FRM)); return true;
		case SH4_OP_FDIV: FRN = sh4FBits(sh4F(FRN) / sh4F(FRM)); return true;
		case SH4_OP_FMAC: FRN = sh4FBits(sh4F(S->regs.fr[0]) * sh4F(FRM) + sh4F(FRN)); return true;
		case SH4_OP_FSQRT: FRN = sh4FBits(sqrtf(sh4F(FRN))); return true;
		case SH4_OP_FSRRA: FRN = sh4FBits(1.0f / sqrtf(sh4F(FRN))); return true;
		default: break;
		}
	}
	switch (id) {
	case SH4_OP_FABS: FRN &= 0x7FFFFFFF; break;  // with PR set, the upper half of DRn: the same bit
	case SH4_OP_FNEG: FRN ^= 0x80000000; break;
	case SH4_OP_FADD:
	case SH4_OP_FSUB:
	case SH4_OP_FMUL:
	case SH4_OP_FDIV: {
		int fop = id == SH4_OP_FADD ? SH4_FADD : id == SH4_OP_FSUB ? SH4_FSUB : id == SH4_OP_FMUL ? SH4_FMUL : SH4_FDIV;
		if (PR_SET) {
			S->cycles += fop == SH4_FDIV ? 13 : 5;
			return sh4ArithD(S, fop, N, M);
		}
		return sh4ArithS(S, fop, N, M);
	}
	case SH4_OP_FCMPEQ: return sh4Fcmp(S, false, N, M);
	case SH4_OP_FCMPGT: return sh4Fcmp(S, true, N, M);
	case SH4_OP_FMAC: return sh4Fmac(S, N, M);  // with PR set it's undefined (section 9): done in single
	case SH4_OP_FSQRT:
		if (PR_SET) {
			S->cycles += 13;
		}
		return sh4Fsqrt(S, N);
	case SH4_OP_FLOAT:
		sh4FpuBegin(S);
		if (PR_SET) {
			sh4SetDR(S, N, sh4DBits((double) (int32_t) S->regs.fpul));
		} else {
			bool inexact;
			float r = sh4RoundS((double) (int32_t) S->regs.fpul, 0, FPU_RZ, &inexact);
			if (inexact) {
				sh4FpuSet(S, SH4_FPE_I);
				if (FPU_ENABLED(SH4_FPE_I)) {
					return sh4FpuTrap(S);
				}
			}
			FRN = sh4FBits(r);
		}
		break;
	case SH4_OP_FTRC: {
		// FRm (or DRm) to an integer toward zero; its register is in bits 11-8. Out of range, an infinity or a NaN is invalid: the largest
		// integer of its sign, a NaN counting as negative.
		bool dn = FPU_DN, over;
		int32_t r = 0;
		bool negative;
		sh4FpuBegin(S);
		if (PR_SET) {
			uint64_t v = sh4GetDR(S, N);
			uint64_t abs = v & 0x7FFFFFFFFFFFFFFFull;
			bool nan = abs > 0x7FF0000000000000ull;
			negative = (v >> 63) || nan;
			over = nan || (negative ? abs >= 0x41E0000000200000ull : abs >= 0x41E0000000000000ull);
			if (!over && sh4TypeD(v, dn) == SH4_FP_NORM) {
				r = (int32_t) sh4D(v);
			}
		} else {
			uint32_t v = FRN, abs = v & 0x7FFFFFFF;
			bool nan = abs > 0x7F800000;
			negative = (v >> 31) || nan;
			over = nan || (negative ? abs > 0x4F000000 : abs > 0x4EFFFFFF);
			if (!over && sh4TypeS(v, dn) == SH4_FP_NORM) {
				r = (int32_t) sh4F(v);
			}
		}
		if (over) {
			sh4FpuSet(S, SH4_FPE_V);
			if (FPU_ENABLED(SH4_FPE_V)) {
				return sh4FpuTrap(S);
			}
			r = negative ? INT32_MIN : INT32_MAX;
		}
		S->regs.fpul = (uint32_t) r;
		break;
	}
	case SH4_OP_FCNVSD: {
		// FPUL's single to DRn, exactly (undefined with PR clear: done all the same)
		uint32_t v = S->regs.fpul;
		int t = sh4TypeS(v, FPU_DN);
		sh4FpuBegin(S);
		if (t == SH4_FP_SNAN) {
			return sh4FpuInvalidD(S, N);
		}
		if (t == SH4_FP_QNAN) {
			sh4SetDR(S, N, SH4_QNAN_D);
		} else if (t == SH4_FP_DENORM) {
			return sh4FpuError(S);
		} else {
			sh4SetDR(S, N, sh4DBits((double) sh4ValueS(v, t)));
		}
		break;
	}
	case SH4_OP_FCNVDS: {
		uint64_t v = sh4GetDR(S, N);  // DRm, in bits 11-9
		int t = sh4TypeD(v, FPU_DN);
		sh4FpuBegin(S);
		if (t == SH4_FP_SNAN) {
			return sh4FpuInvalidS(S, &S->regs.fpul);
		}
		if (t == SH4_FP_QNAN) {
			S->regs.fpul = SH4_QNAN_S;
		} else if (t == SH4_FP_DENORM) {
			return sh4FpuError(S);
		} else if (t != SH4_FP_NORM) {
			S->regs.fpul = sh4FBits((float) sh4ValueD(v, t));  // a zero or an infinity
		} else {
			bool inexact;
			float r = sh4RoundS(sh4D(v), 0, FPU_RZ, &inexact);
			return sh4StoreS(S, &S->regs.fpul, r, inexact);
		}
		break;
	}
	case SH4_OP_FIPR: {
		// FVm . FVn into FR[n + 3], by the FIPR block (sh4fipr.h). As measured on a console (sh4fipr.h's
		// source): a trap on invalid only when it is raised, but whenever inexact, underflow or overflow is
		// enabled, leaving FR[n + 3] alone; with PR set, nothing at all but a trap if inexact is enabled.
		if (PR_SET) {
			if (FPU_ENABLED(SH4_FPE_I)) {
				return sh4FpuTrap(S);
			}
			break;
		}
		unsigned n = (op >> 8) & 12, m = (op >> 6) & 12, cause;
		if (SH4_LEAN_FLOAT(S)) {
			S->regs.fr[n + 3] = sh4LeanFipr(&S->regs.fr[m], &S->regs.fr[n]);
			break;
		}
		uint32_t r = sh4FiprDot(&S->regs.fr[m], 1, &S->regs.fr[n], 1, FPU_RZ, FPU_DN, &cause);
		sh4FpuBegin(S);
		sh4FpuSet(S, cause);
		if (FPU_ENABLED(SH4_FPE_I | SH4_FPE_U | SH4_FPE_O | (cause & SH4_FPE_V))) {
			return sh4FpuTrap(S);
		}
		S->regs.fr[n + 3] = r;
		break;
	}
	case SH4_OP_FTRV: {
		// XMTRX times FVn: four of FIPR's inner products, of FVn with XMTRX's rows (XF[i], XF[i + 4],
		// XF[i + 8], XF[i + 12]), FVn being the multiplicand. As measured: the four rows' causes together, and
		// a trap whenever invalid, overflow, underflow or inexact is enabled, leaving FVn alone; with PR set,
		// nothing at all but the same trap.
		if (PR_SET) {
			if (FPU_ENABLED(SH4_FPE_V | SH4_FPE_O | SH4_FPE_U | SH4_FPE_I)) {
				return sh4FpuTrap(S);
			}
			break;
		}
		unsigned n = (op >> 8) & 12, all = 0;
		uint32_t r[4];
		if (SH4_LEAN_FLOAT(S)) {
			sh4LeanFtrv(&S->regs.fr[n], S->regs.xf);
			break;
		}
		all = sh4FiprFtrv(&S->regs.fr[n], S->regs.xf, FPU_RZ, FPU_DN, r);
		sh4FpuBegin(S);
		sh4FpuSet(S, all);
		if (FPU_ENABLED(SH4_FPE_V | SH4_FPE_O | SH4_FPE_U | SH4_FPE_I)) {
			return sh4FpuTrap(S);
		}
		memcpy(&S->regs.fr[n], r, sizeof(r));
		break;
	}
	case SH4_OP_FSCA: {
		// The SH7091's sine and cosine of FPUL's angle into FRn and FRn+1 (n even), as sh4fipr.h computes
		// them. As measured on a console (sh4fipr.h's source): always inexact, with a trap whenever that
		// is enabled, leaving FRn and FRn+1 alone; with PR set, nothing at all but the same trap.
		if (PR_SET) {
			if (FPU_ENABLED(SH4_FPE_I)) {
				return sh4FpuTrap(S);
			}
			break;
		}
		sh4FpuBegin(S);
		sh4FpuSet(S, SH4_FPE_I);
		if (FPU_ENABLED(SH4_FPE_I)) {
			return sh4FpuTrap(S);
		}
		unsigned n = N & 14;
		S->regs.fr[n] = sh4FscaLook(S->regs.fpul, FPU_RZ);
		S->regs.fr[n + 1] = sh4FscaLook(S->regs.fpul + 0x4000, FPU_RZ);
		break;
	}
	case SH4_OP_FSRRA: {
		// The SH7091's reciprocal square root of FRn, as sh4fipr.h computes it, with the cause bits it gives
		// (always inexact for a positive normal number). As measured on a console: a trap on any cause bit
		// that is enabled, on the FPU error, and whenever inexact is enabled, leaving FRn alone; with PR set,
		// nothing at all but a trap if inexact is enabled.
		if (PR_SET) {
			if (FPU_ENABLED(SH4_FPE_I)) {
				return sh4FpuTrap(S);
			}
			break;
		}
		unsigned cause;
		uint32_t r = sh4Fsrra(FRN, FPU_RZ, FPU_DN, &cause);
		sh4FpuBegin(S);
		sh4FpuSet(S, cause);
		if ((cause & SH4_FPE_E) || FPU_ENABLED((cause & 0x1F) | SH4_FPE_I)) {
			return sh4FpuTrap(S);
		}
		FRN = r;
		break;
	}
	default: break;
	}
	return true;
}

// sh4Execute() for an instruction already decoded: id is sh4OpOf[op] (the recompiler has it).
static bool sh4ExecuteId(struct SH4* S, uint32_t pc, uint32_t op, unsigned id, bool slot) {
	unsigned flags = sh4OpInfo[id].flags;
	S->cycles += sh4OpInfo[id].clocks;
	S->at = slot ? pc - 2 : pc;
	if (id == SH4_OP_ILLEGAL || (slot && (flags & (SH4_F_DELAYED | SH4_F_JUMP | SH4_F_PCREL)))) {
		sh4Exception(S, slot ? SH4_EXC_SLOT_ILLEGAL : SH4_EXC_ILLEGAL, S->at, SH4_VECTOR_GENERAL);
		return false;
	}
	if ((flags & SH4_F_PRIV) && !(S->regs.sr & SH4_SR_MD)) {
		sh4Exception(S, slot ? SH4_EXC_SLOT_ILLEGAL : SH4_EXC_ILLEGAL, S->at, SH4_VECTOR_GENERAL);
		return false;
	}
	if ((flags & SH4_F_FPU) && (S->regs.sr & SH4_SR_FD)) {
		sh4Exception(S, slot ? SH4_EXC_SLOT_FPU_DISABLE : SH4_EXC_FPU_DISABLE, S->at, SH4_VECTOR_GENERAL);
		return false;
	}
	if (!slot) {
		S->regs.pc = pc + 2;
	}

	switch (id) {
	// ---- Data transfer
	case SH4_OP_MOVI: RN = SIMM; break;
	case SH4_OP_MOVWPC: LOAD(2, 16, pc + 4 + (UIMM << 1), RN); RN = (uint32_t) (int16_t) RN; break;
	case SH4_OP_MOVLPC: LOAD(4, 32, ((pc + 4) & ~3u) + (UIMM << 2), RN); break;
	case SH4_OP_MOV: RN = RM; break;
	case SH4_OP_MOVBS: STORE(1, 8, RN, RM); break;
	case SH4_OP_MOVWS: STORE(2, 16, RN, RM); break;
	case SH4_OP_MOVLS: STORE(4, 32, RN, RM); break;
	case SH4_OP_MOVBL: LOAD(1, 8, RM, RN); RN = (uint32_t) (int8_t) RN; break;
	case SH4_OP_MOVWL: LOAD(2, 16, RM, RN); RN = (uint32_t) (int16_t) RN; break;
	case SH4_OP_MOVLL: LOAD(4, 32, RM, RN); break;
	case SH4_OP_MOVBM: STORE(1, 8, RN - 1, RM); RN -= 1; break;
	case SH4_OP_MOVWM: STORE(2, 16, RN - 2, RM); RN -= 2; break;
	case SH4_OP_MOVLM: STORE(4, 32, RN - 4, RM); RN -= 4; break;
	case SH4_OP_MOVBP: {
		uint32_t v;
		LOAD(1, 8, RM, v);
		if (N != M) {
			RM += 1;
		}
		RN = (uint32_t) (int8_t) v;
		break;
	}
	case SH4_OP_MOVWP: {
		uint32_t v;
		LOAD(2, 16, RM, v);
		if (N != M) {
			RM += 2;
		}
		RN = (uint32_t) (int16_t) v;
		break;
	}
	case SH4_OP_MOVLP: {
		uint32_t v;
		LOAD(4, 32, RM, v);
		if (N != M) {
			RM += 4;
		}
		RN = v;
		break;
	}
	case SH4_OP_MOVBS4: STORE(1, 8, RM + (op & 15), R0); break;
	case SH4_OP_MOVWS4: STORE(2, 16, RM + ((op & 15) << 1), R0); break;
	case SH4_OP_MOVLS4: STORE(4, 32, RN + ((op & 15) << 2), RM); break;
	case SH4_OP_MOVBL4: LOAD(1, 8, RM + (op & 15), R0); R0 = (uint32_t) (int8_t) R0; break;
	case SH4_OP_MOVWL4: LOAD(2, 16, RM + ((op & 15) << 1), R0); R0 = (uint32_t) (int16_t) R0; break;
	case SH4_OP_MOVLL4: LOAD(4, 32, RM + ((op & 15) << 2), RN); break;
	case SH4_OP_MOVBS0: STORE(1, 8, RN + R0, RM); break;
	case SH4_OP_MOVWS0: STORE(2, 16, RN + R0, RM); break;
	case SH4_OP_MOVLS0: STORE(4, 32, RN + R0, RM); break;
	case SH4_OP_MOVBL0: LOAD(1, 8, RM + R0, RN); RN = (uint32_t) (int8_t) RN; break;
	case SH4_OP_MOVWL0: LOAD(2, 16, RM + R0, RN); RN = (uint32_t) (int16_t) RN; break;
	case SH4_OP_MOVLL0: LOAD(4, 32, RM + R0, RN); break;
	case SH4_OP_MOVBSG: STORE(1, 8, S->regs.gbr + UIMM, R0); break;
	case SH4_OP_MOVWSG: STORE(2, 16, S->regs.gbr + (UIMM << 1), R0); break;
	case SH4_OP_MOVLSG: STORE(4, 32, S->regs.gbr + (UIMM << 2), R0); break;
	case SH4_OP_MOVBLG: LOAD(1, 8, S->regs.gbr + UIMM, R0); R0 = (uint32_t) (int8_t) R0; break;
	case SH4_OP_MOVWLG: LOAD(2, 16, S->regs.gbr + (UIMM << 1), R0); R0 = (uint32_t) (int16_t) R0; break;
	case SH4_OP_MOVLLG: LOAD(4, 32, S->regs.gbr + (UIMM << 2), R0); break;
	case SH4_OP_MOVA: R0 = ((pc + 4) & ~3u) + (UIMM << 2); break;
	case SH4_OP_MOVT: RN = T; break;
	case SH4_OP_SWAPB: RN = (RM & 0xFFFF0000) | (RM & 0xFF) << 8 | (RM >> 8 & 0xFF); break;
	case SH4_OP_SWAPW: RN = RM << 16 | RM >> 16; break;
	case SH4_OP_XTRCT: RN = RM << 16 | RN >> 16; break;

	// ---- Arithmetic
	case SH4_OP_ADD: RN += RM; break;
	case SH4_OP_ADDI: RN += SIMM; break;
	case SH4_OP_ADDC: {
		uint32_t a = RN, b = RM, t = T;
		uint32_t s = a + b, r = s + t;
		RN = r;
		SET_T(s < a || r < s);
		break;
	}
	case SH4_OP_ADDV: {
		uint32_t a = RN, b = RM, r = a + b;
		RN = r;
		SET_T(((a ^ r) & (b ^ r)) >> 31);
		break;
	}
	case SH4_OP_CMPIM: SET_T(R0 == SIMM); break;
	case SH4_OP_CMPEQ: SET_T(RN == RM); break;
	case SH4_OP_CMPHS: SET_T(RN >= RM); break;
	case SH4_OP_CMPGE: SET_T((int32_t) RN >= (int32_t) RM); break;
	case SH4_OP_CMPHI: SET_T(RN > RM); break;
	case SH4_OP_CMPGT: SET_T((int32_t) RN > (int32_t) RM); break;
	case SH4_OP_CMPPZ: SET_T((int32_t) RN >= 0); break;
	case SH4_OP_CMPPL: SET_T((int32_t) RN > 0); break;
	case SH4_OP_CMPSTR: {
		uint32_t x = RN ^ RM;
		SET_T(!(x & 0xFF000000) || !(x & 0xFF0000) || !(x & 0xFF00) || !(x & 0xFF));
		break;
	}
	case SH4_OP_DIV1: {
		// Rn shifted left through T, then Rm taken away when Q = M and added otherwise. The new Q is
		// section 9's table folded: the bit shifted out, the carry or borrow and M, exclusive-ored.
		uint32_t sr = S->regs.sr;
		bool m = sr & SH4_SR_M;
		bool out = RN >> 31;
		uint32_t before = RN << 1 | (sr & SH4_SR_T), r;
		bool carry;
		if (((sr & SH4_SR_Q) != 0) == m) {
			r = before - RM;
			carry = r > before;
		} else {
			r = before + RM;
			carry = r < before;
		}
		bool q = out ^ carry ^ m;
		RN = r;
		S->regs.sr = (sr & ~(SH4_SR_Q | SH4_SR_T)) | (q ? SH4_SR_Q : 0) | (q == m ? SH4_SR_T : 0);
		break;
	}
	case SH4_OP_DIV0S: {
		bool q = RN >> 31, m = RM >> 31;
		S->regs.sr = (S->regs.sr & ~(SH4_SR_Q | SH4_SR_M | SH4_SR_T)) | (q ? SH4_SR_Q : 0) | (m ? SH4_SR_M : 0) | (q != m);
		break;
	}
	case SH4_OP_DIV0U: S->regs.sr &= ~(SH4_SR_Q | SH4_SR_M | SH4_SR_T); break;
	case SH4_OP_DMULS: {
		int64_t r = (int64_t) (int32_t) RN * (int32_t) RM;
		S->regs.mach = (uint32_t) ((uint64_t) r >> 32);
		S->regs.macl = (uint32_t) r;
		break;
	}
	case SH4_OP_DMULU: {
		uint64_t r = (uint64_t) RN * RM;
		S->regs.mach = (uint32_t) (r >> 32);
		S->regs.macl = (uint32_t) r;
		break;
	}
	case SH4_OP_DT: RN -= 1; SET_T(RN == 0); break;
	case SH4_OP_EXTSB: RN = (uint32_t) (int8_t) RM; break;
	case SH4_OP_EXTSW: RN = (uint32_t) (int16_t) RM; break;
	case SH4_OP_EXTUB: RN = RM & 0xFF; break;
	case SH4_OP_EXTUW: RN = RM & 0xFFFF; break;
	case SH4_OP_MACL: {
		// @Rn first, then @Rm (with n = m, the second read is the next longword)
		uint32_t an = RN, am, pn = an, pm, x, y;
		if (!sh4DataOk(S, &pn, 4, false)) {
			return false;
		}
		am = N == M ? an + 4 : RM;
		pm = am;
		if (!sh4DataOk(S, &pm, 4, false)) {
			return false;
		}
		x = sh4Rd32(S, pn);
		RN = an + 4;
		y = sh4Rd32(S, pm);
		RM = am + 4;
		int64_t p = (int64_t) (int32_t) x * (int32_t) y;
		if (S->regs.sr & SH4_SR_S) {
			// 48 bits, saturating: MAC's lower 48 bits are the accumulator and MACH's upper 16 bits are
			// left as they were (section 9's description; its code adds MACH's sign the wrong way round)
			int64_t mac = (int64_t) ((uint64_t) (int16_t) S->regs.mach << 32 | S->regs.macl) + p;
			if (mac < -(INT64_C(1) << 47)) {
				mac = -(INT64_C(1) << 47);
			} else if (mac > (INT64_C(1) << 47) - 1) {
				mac = (INT64_C(1) << 47) - 1;
			}
			S->regs.mach = (S->regs.mach & 0xFFFF0000) | ((uint32_t) ((uint64_t) mac >> 32) & 0xFFFF);
			S->regs.macl = (uint32_t) mac;
		} else {
			uint64_t mac = ((uint64_t) S->regs.mach << 32 | S->regs.macl) + (uint64_t) p;
			S->regs.mach = (uint32_t) (mac >> 32);
			S->regs.macl = (uint32_t) mac;
		}
		break;
	}
	case SH4_OP_MACW: {
		uint32_t an = RN, am, pn = an, pm, x, y;
		if (!sh4DataOk(S, &pn, 2, false)) {
			return false;
		}
		am = N == M ? an + 2 : RM;
		pm = am;
		if (!sh4DataOk(S, &pm, 2, false)) {
			return false;
		}
		x = sh4Rd16(S, pn);
		RN = an + 2;
		y = sh4Rd16(S, pm);
		RM = am + 2;
		int32_t p = (int32_t) (int16_t) x * (int16_t) y;
		if (S->regs.sr & SH4_SR_S) {
			// 32 bits, saturating. On an overflow MACH's lowest bit is set, as the description says
			// (section 9's code leaves MACH alone)
			int64_t mac = (int64_t) (int32_t) S->regs.macl + p;
			if (mac < INT32_MIN || mac > INT32_MAX) {
				mac = mac < 0 ? INT32_MIN : INT32_MAX;
				S->regs.mach |= 1;
			}
			S->regs.macl = (uint32_t) mac;
		} else {
			uint64_t mac = ((uint64_t) S->regs.mach << 32 | S->regs.macl) + (uint64_t) (int64_t) p;
			S->regs.mach = (uint32_t) (mac >> 32);
			S->regs.macl = (uint32_t) mac;
		}
		break;
	}
	case SH4_OP_MULL: S->regs.macl = RN * RM; break;
	case SH4_OP_MULSW: S->regs.macl = (uint32_t) ((int32_t) (int16_t) RN * (int16_t) RM); break;
	case SH4_OP_MULUW: S->regs.macl = (RN & 0xFFFF) * (RM & 0xFFFF); break;
	case SH4_OP_NEG: RN = 0 - RM; break;
	case SH4_OP_NEGC: {
		uint32_t t = 0 - RM, r = t - T;
		SET_T(t != 0 || r > t);
		RN = r;
		break;
	}
	case SH4_OP_SUB: RN -= RM; break;
	case SH4_OP_SUBC: {
		uint32_t a = RN, b = RM, d = a - b, r = d - T;
		RN = r;
		SET_T(a < b || d < r);
		break;
	}
	case SH4_OP_SUBV: {
		uint32_t a = RN, b = RM, r = a - b;
		RN = r;
		SET_T(((a ^ b) & (a ^ r)) >> 31);
		break;
	}

	// ---- Logic
	case SH4_OP_AND: RN &= RM; break;
	case SH4_OP_ANDI: R0 &= UIMM; break;
	case SH4_OP_ANDM: {
		uint32_t a = S->regs.gbr + R0, v;
		if (!sh4DataRmw(S, &a)) {
			return false;
		}
		v = sh4Rd8(S, a);
		sh4Wr8(S, a, v & UIMM);
		break;
	}
	case SH4_OP_NOT: RN = ~RM; break;
	case SH4_OP_OR: RN |= RM; break;
	case SH4_OP_ORI: R0 |= UIMM; break;
	case SH4_OP_ORM: {
		uint32_t a = S->regs.gbr + R0, v;
		if (!sh4DataRmw(S, &a)) {
			return false;
		}
		v = sh4Rd8(S, a);
		sh4Wr8(S, a, v | UIMM);
		break;
	}
	case SH4_OP_TAS: {
		uint32_t a = RN, v;
		if (!sh4DataRmw(S, &a)) {
			return false;
		}
		v = sh4Rd8(S, a);
		SET_T(v == 0);
		sh4Wr8(S, a, v | 0x80);
		break;
	}
	case SH4_OP_TST: SET_T((RN & RM) == 0); break;
	case SH4_OP_TSTI: SET_T((R0 & UIMM) == 0); break;
	case SH4_OP_TSTM: {
		uint32_t v;
		LOAD(1, 8, S->regs.gbr + R0, v);
		SET_T((v & UIMM) == 0);
		break;
	}
	case SH4_OP_XOR: RN ^= RM; break;
	case SH4_OP_XORI: R0 ^= UIMM; break;
	case SH4_OP_XORM: {
		uint32_t a = S->regs.gbr + R0, v;
		if (!sh4DataRmw(S, &a)) {
			return false;
		}
		v = sh4Rd8(S, a);
		sh4Wr8(S, a, v ^ UIMM);
		break;
	}

	// ---- Shifts and rotations
	case SH4_OP_ROTL: SET_T(RN >> 31); RN = RN << 1 | RN >> 31; break;
	case SH4_OP_ROTR: SET_T(RN & 1); RN = RN >> 1 | RN << 31; break;
	case SH4_OP_ROTCL: {
		uint32_t t = T;
		SET_T(RN >> 31);
		RN = RN << 1 | t;
		break;
	}
	case SH4_OP_ROTCR: {
		uint32_t t = T;
		SET_T(RN & 1);
		RN = RN >> 1 | t << 31;
		break;
	}
	case SH4_OP_SHAD: {
		int32_t s = (int32_t) RM;
		if (s >= 0) {
			RN <<= s & 31;
		} else if ((s & 31) == 0) {
			RN = (int32_t) RN < 0 ? 0xFFFFFFFF : 0;
		} else {
			RN = (uint32_t) ((int32_t) RN >> ((~s & 31) + 1));
		}
		break;
	}
	case SH4_OP_SHLD: {
		int32_t s = (int32_t) RM;
		if (s >= 0) {
			RN <<= s & 31;
		} else if ((s & 31) == 0) {
			RN = 0;
		} else {
			RN >>= (~s & 31) + 1;
		}
		break;
	}
	case SH4_OP_SHAL:
	case SH4_OP_SHLL: SET_T(RN >> 31); RN <<= 1; break;
	case SH4_OP_SHAR: SET_T(RN & 1); RN = (uint32_t) ((int32_t) RN >> 1); break;
	case SH4_OP_SHLR: SET_T(RN & 1); RN >>= 1; break;
	case SH4_OP_SHLL2: RN <<= 2; break;
	case SH4_OP_SHLR2: RN >>= 2; break;
	case SH4_OP_SHLL8: RN <<= 8; break;
	case SH4_OP_SHLR8: RN >>= 8; break;
	case SH4_OP_SHLL16: RN <<= 16; break;
	case SH4_OP_SHLR16: RN >>= 16; break;

	// ---- Branches. A delayed branch reads what it needs, runs its slot, then goes; an exception in the
	// slot comes back to the branch, so whatever the branch changed (PR) is put back.
	case SH4_OP_BF:
		if (!T) {
			S->regs.pc = pc + 4 + (SIMM << 1);
			S->cycles += 1;
		}
		break;
	case SH4_OP_BT:
		if (T) {
			S->regs.pc = pc + 4 + (SIMM << 1);
			S->cycles += 1;
		}
		break;
	case SH4_OP_BFS:
	case SH4_OP_BTS: {
		bool taken = (id == SH4_OP_BTS) == (T != 0);
		uint32_t target = taken ? pc + 4 + (SIMM << 1) : pc + 4;
		if (!sh4Slot(S, pc)) {
			return false;
		}
		S->regs.pc = target;
		break;
	}
	case SH4_OP_BRA:
	case SH4_OP_BSR: {
		uint32_t target = pc + 4 + ((uint32_t) ((int32_t) (op << 20) >> 20) << 1);
		uint32_t pr = S->regs.pr;
		if (id == SH4_OP_BSR) {
			S->regs.pr = pc + 4;
		}
		if (!sh4Slot(S, pc)) {
			S->regs.pr = pr;
			return false;
		}
		S->regs.pc = target;
		break;
	}
	case SH4_OP_BRAF:
	case SH4_OP_BSRF: {
		uint32_t target = pc + 4 + RN;
		uint32_t pr = S->regs.pr;
		if (id == SH4_OP_BSRF) {
			S->regs.pr = pc + 4;
		}
		if (!sh4Slot(S, pc)) {
			S->regs.pr = pr;
			return false;
		}
		S->regs.pc = target;
		break;
	}
	case SH4_OP_JMP:
	case SH4_OP_JSR: {
		uint32_t target = RN;
		uint32_t pr = S->regs.pr;
		if (id == SH4_OP_JSR) {
			S->regs.pr = pc + 4;
		}
		if (!sh4Slot(S, pc)) {
			S->regs.pr = pr;
			return false;
		}
		S->regs.pc = target;
		break;
	}
	case SH4_OP_RTS: {
		uint32_t target = S->regs.pr;
		if (!sh4Slot(S, pc)) {
			return false;
		}
		S->regs.pc = target;
		break;
	}

	// ---- System control
	case SH4_OP_CLRMAC: S->regs.mach = S->regs.macl = 0; break;
	case SH4_OP_CLRS: S->regs.sr &= ~SH4_SR_S; break;
	case SH4_OP_CLRT: S->regs.sr &= ~SH4_SR_T; break;
	case SH4_OP_SETS: S->regs.sr |= SH4_SR_S; break;
	case SH4_OP_SETT: S->regs.sr |= SH4_SR_T; break;
	case SH4_OP_LDCSR: sh4SetSR(S, RN); break;
	case SH4_OP_LDCGBR: S->regs.gbr = RN; break;
	case SH4_OP_LDCVBR: S->regs.vbr = RN; break;
	case SH4_OP_LDCSSR: S->regs.ssr = RN; break;
	case SH4_OP_LDCSPC: S->regs.spc = RN; break;
	case SH4_OP_LDCDBR: S->regs.dbr = RN; break;
	case SH4_OP_LDCBANK: S->regs.rbank[(op >> 4) & 7] = RN; break;
	case SH4_OP_LDCMSR:
	case SH4_OP_LDCMGBR:
	case SH4_OP_LDCMVBR:
	case SH4_OP_LDCMSSR:
	case SH4_OP_LDCMSPC:
	case SH4_OP_LDCMDBR:
	case SH4_OP_LDCMBANK:
	case SH4_OP_LDSMMACH:
	case SH4_OP_LDSMMACL:
	case SH4_OP_LDSMPR:
	case SH4_OP_LDSMFPSCR:
	case SH4_OP_LDSMFPUL: {
		uint32_t v;
		LOAD(4, 32, RN, v);
		RN += 4;
		switch (id) {
		case SH4_OP_LDCMSR: sh4SetSR(S, v); break;
		case SH4_OP_LDCMGBR: S->regs.gbr = v; break;
		case SH4_OP_LDCMVBR: S->regs.vbr = v; break;
		case SH4_OP_LDCMSSR: S->regs.ssr = v; break;
		case SH4_OP_LDCMSPC: S->regs.spc = v; break;
		case SH4_OP_LDCMDBR: S->regs.dbr = v; break;
		case SH4_OP_LDCMBANK: S->regs.rbank[(op >> 4) & 7] = v; break;
		case SH4_OP_LDSMMACH: S->regs.mach = v; break;
		case SH4_OP_LDSMMACL: S->regs.macl = v; break;
		case SH4_OP_LDSMPR: S->regs.pr = v; break;
		case SH4_OP_LDSMFPSCR: sh4SetFPSCR(S, v); break;
		default: S->regs.fpul = v; break;
		}
		break;
	}
	case SH4_OP_LDSMACH: S->regs.mach = RN; break;
	case SH4_OP_LDSMACL: S->regs.macl = RN; break;
	case SH4_OP_LDSPR: S->regs.pr = RN; break;
	case SH4_OP_LDSFPSCR: sh4SetFPSCR(S, RN); break;
	case SH4_OP_LDSFPUL: S->regs.fpul = RN; break;
	case SH4_OP_LDTLB:
#ifndef SH4_FLAT
		// PTEH, PTEL and PTEA into the UTLB entry MMUCR.URC names (3.6.1)
		SH4_UTLB_CATCH_UP(S);
		{
			struct SH4Tlb* e = &S->utlb[(S->mmucr >> 10) & 63];
			struct SH4Tlb old = *e;
			*e = (struct SH4Tlb) { S->pteh & 0xFFFFFCFF, S->ptel & 0x1FFFFDFF, S->ptea & 0xF };
			sh4UtlbReplaced(S, &old, e);
		}
		SH4_TLB_CHANGED(S);
#endif
		break;
	case SH4_OP_MOVCAL: STORE(4, 32, RN, R0); break;
	case SH4_OP_NOP:
	case SH4_OP_OCBI:
	case SH4_OP_OCBP:
	case SH4_OP_OCBWB:
		break;  // the operand cache isn't modelled as a cache yet
	case SH4_OP_PREF: return sh4Pref(S, op);
	case SH4_OP_RTE: {
		// SR comes back first, for the slot (7.1); the PC after it
		uint32_t target = S->regs.spc;
		sh4SetSR(S, S->regs.ssr);
		if (!sh4Slot(S, pc)) {
			return false;
		}
		S->regs.pc = target;
		break;
	}
	case SH4_OP_SLEEP: S->sleeping = true; break;
	case SH4_OP_STCSR: RN = S->regs.sr; break;
	case SH4_OP_STCGBR: RN = S->regs.gbr; break;
	case SH4_OP_STCVBR: RN = S->regs.vbr; break;
	case SH4_OP_STCSSR: RN = S->regs.ssr; break;
	case SH4_OP_STCSPC: RN = S->regs.spc; break;
	case SH4_OP_STCSGR: RN = S->regs.sgr; break;
	case SH4_OP_STCDBR: RN = S->regs.dbr; break;
	case SH4_OP_STCBANK: RN = S->regs.rbank[(op >> 4) & 7]; break;
	case SH4_OP_STCMSR:
	case SH4_OP_STCMGBR:
	case SH4_OP_STCMVBR:
	case SH4_OP_STCMSSR:
	case SH4_OP_STCMSPC:
	case SH4_OP_STCMSGR:
	case SH4_OP_STCMDBR:
	case SH4_OP_STCMBANK:
	case SH4_OP_STSMMACH:
	case SH4_OP_STSMMACL:
	case SH4_OP_STSMPR:
	case SH4_OP_STSMFPSCR:
	case SH4_OP_STSMFPUL: {
		uint32_t v;
		switch (id) {
		case SH4_OP_STCMSR: v = S->regs.sr; break;
		case SH4_OP_STCMGBR: v = S->regs.gbr; break;
		case SH4_OP_STCMVBR: v = S->regs.vbr; break;
		case SH4_OP_STCMSSR: v = S->regs.ssr; break;
		case SH4_OP_STCMSPC: v = S->regs.spc; break;
		case SH4_OP_STCMSGR: v = S->regs.sgr; break;
		case SH4_OP_STCMDBR: v = S->regs.dbr; break;
		case SH4_OP_STCMBANK: v = S->regs.rbank[(op >> 4) & 7]; break;
		case SH4_OP_STSMMACH: v = S->regs.mach; break;
		case SH4_OP_STSMMACL: v = S->regs.macl; break;
		case SH4_OP_STSMPR: v = S->regs.pr; break;
		case SH4_OP_STSMFPSCR: v = S->regs.fpscr; break;
		default: v = S->regs.fpul; break;
		}
		STORE(4, 32, RN - 4, v);
		RN -= 4;
		break;
	}
	case SH4_OP_STSMACH: RN = S->regs.mach; break;
	case SH4_OP_STSMACL: RN = S->regs.macl; break;
	case SH4_OP_STSPR: RN = S->regs.pr; break;
	case SH4_OP_STSFPSCR: RN = S->regs.fpscr; break;
	case SH4_OP_STSFPUL: RN = S->regs.fpul; break;
	case SH4_OP_TRAPA:
		// a completion type exception: SPC is the next instruction
		S->tra = UIMM << 2;
		sh4Exception(S, SH4_EXC_TRAPA, pc + 2, SH4_VECTOR_GENERAL);
		return false;

	// ---- Floating point. With FPSCR.PR set, the arithmetic is on DRn (n even); with FPSCR.SZ set, FMOV
	// moves pairs. Both set at once is undefined (7.1); PR wins for the arithmetic and SZ for FMOV.
	case SH4_OP_FLDI0: FRN = 0; break;
	case SH4_OP_FLDI1: FRN = 0x3F800000; break;
	case SH4_OP_FMOV:
		if (SZ_SET) {
			uint32_t* d = sh4Pair(S, N);
			uint32_t* s = sh4Pair(S, M);
			uint32_t a = s[0], b = s[1];
			d[0] = a;
			d[1] = b;
		} else {
			FRN = FRM;
		}
		break;
	case SH4_OP_FMOVLD:
	case SH4_OP_FMOVLD0:
	case SH4_OP_FMOVLDP: {
		uint32_t a = id == SH4_OP_FMOVLD0 ? R0 + RM : RM;
		if (SZ_SET) {
			if (!sh4DataOk(S, &a, 8, false)) {
				return false;
			}
			uint64_t v = sh4Rd64(S, a);
			uint32_t* d = sh4Pair(S, N);
			d[0] = (uint32_t) v;
			d[1] = (uint32_t) (v >> 32);
			if (id == SH4_OP_FMOVLDP) {
				RM += 8;
			}
		} else {
			LOAD(4, 32, a, FRN);
			if (id == SH4_OP_FMOVLDP) {
				RM += 4;
			}
		}
		break;
	}
	case SH4_OP_FMOVST:
	case SH4_OP_FMOVSTM:
	case SH4_OP_FMOVST0: {
		unsigned size = SZ_SET ? 8 : 4;
		uint32_t va = id == SH4_OP_FMOVST0 ? R0 + RN : id == SH4_OP_FMOVSTM ? RN - size : RN, a = va;
		if (!sh4DataOk(S, &a, size, true)) {
			return false;
		}
		if (SZ_SET) {
			uint32_t* s = sh4Pair(S, M);
			sh4Wr64(S, a, s[0] | (uint64_t) s[1] << 32);
		} else {
			sh4Wr32(S, a, FRM);
		}
		if (id == SH4_OP_FMOVSTM) {
			RN = va;
		}
		break;
	}
	case SH4_OP_FLDS: S->regs.fpul = FRN; break;
	case SH4_OP_FSTS: FRN = S->regs.fpul; break;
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
	case SH4_OP_FSRRA: return sh4FpuOp(S, op, id);
	case SH4_OP_FRCHG: sh4SetFPSCR(S, S->regs.fpscr ^ SH4_FPSCR_FR); break;
	case SH4_OP_FSCHG: sh4SetFPSCR(S, S->regs.fpscr ^ SH4_FPSCR_SZ); break;
	}
	return true;
}

#undef RN
#undef RM
#undef R0
#undef N
#undef M
#undef T
#undef SET_T
#undef SIMM
#undef UIMM
#undef FRN
#undef FRM
#undef PR_SET
#undef SZ_SET
#undef LOAD
#undef STORE

// One instruction (with a delayed branch's slot), after the modules' events that are due and the
// interrupt the INTC asks for if SR lets it in. A sleeping CPU does nothing but wait for an interrupt:
// it goes on to the next event, or a clock at a time when there is none.
static void sh4Step(struct SH4* S) {
	if (S->cycles >= S->nextEvent) {
		sh4ModuleEvents(S);
	}
	if (S->interruptLevel) {
		sh4Interrupt(S, S->interruptCode, S->interruptLevel);
	}
	if (S->sleeping) {
		S->cycles = S->nextEvent != SH4_NEVER && S->nextEvent > S->cycles ? S->nextEvent : S->cycles + 1;
		return;
	}
	uint32_t pc = S->regs.pc;
#ifndef SH4_FLAT
	if ((pc & 1) || (!(S->regs.sr & SH4_SR_MD) && pc >= 0x80000000)) {
		// an instruction address error (5.6): SPC is the address that couldn't be fetched
		S->tea = pc;
		sh4Exception(S, SH4_EXC_ADDRESS_READ, pc, SH4_VECTOR_GENERAL);
		return;
	}
#endif
	uint32_t a = pc;
	if (sh4FetchOk(S, &a, pc)) {
		sh4Execute(S, pc, SH4_FETCH(S, sh4FetchAddr(S, a)), false);
	}
}
