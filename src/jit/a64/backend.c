/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "../jit-internal.h"
#include "a64/emit.h"
#include "codemem.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

// The AArch64 backend, laid out as arqGBA's is (its src/cpu/a64/backend.c), and compiling what the
// x86-64 one here compiles, the same way.
//
// Register use in generated code:
//   x19  the machine (struct DC)      w20  cycles counted from the next event (cpu.cycles - cpu.nextEvent)
//   w21  T, 0 or 1 (or in the host flags, under hostCc, while hostFlags)
//   w22-w29  R0-R7 of the bank in use     w9-w15  R8-R14     w8  R15
//   w0-w7, w16, w17  scratch; memory routines take the address in w0 and a store value in w1, return
//   a load in w0, and clobber only scratch registers
// The fields compiled code uses sit near the start of struct DC (dc.h), where one load or store
// reaches them; the memories are found by their offsets.

#define OFF(field) ((uint32_t) offsetof(struct DC, field))
#define REG(n) (OFF(cpu.regs.r) + 4 * (n))

enum {
	R_DC = 19,
	R_CYC = 20,
	R_T = 21,
	LR = 30,
	// The fast map's base (dc->jitFast), loaded again after every call to C
	R_FAST = 6,
};

static const int8_t hostReg[16] = { 22, 23, 24, 25, 26, 27, 28, 29, 9, 10, 11, 12, 13, 14, 15, 8 };

// FR0-FR15 are in s8-s23, one each; a C function keeps the first eight (V8-V15's low halves), and the
// calls out of compiled code the rest. The other bank, XF0-XF15, stays in the CPU state.
#define HOST_FR(n) (8 + (n))
#define FR(n) (OFF(cpu.regs.fr) + 4 * (n))
#define XF(n) (OFF(cpu.regs.xf) + 4 * (n))
_Static_assert(FR(0) % 4 == 0 && FR(14) <= 252, "one LDP or STP reaches each pair of FR0-FR15");
_Static_assert(XF(0) % 4 == 0 && XF(16) < 16384, "aLdrS and aStrS reach XF0-XF15");

// stp and ldp of s registers at [xn, #offset], and of d registers at [sp, #offset]
static void aStpS(struct Emitter* e, int rt, int rt2, int rn, uint32_t offset) {
	emit32(e, 0x2D000000 | ((offset / 4) & 0x7F) << 15 | rt2 << 10 | rn << 5 | rt);
}

static void aLdpS(struct Emitter* e, int rt, int rt2, int rn, uint32_t offset) {
	emit32(e, 0x2D400000 | ((offset / 4) & 0x7F) << 15 | rt2 << 10 | rn << 5 | rt);
}

static void aStpD(struct Emitter* e, int rt, int rt2, int offset) {
	emit32(e, 0x6D000000 | ((offset / 8) & 0x7F) << 15 | rt2 << 10 | SP << 5 | rt);
}

static void aLdpD(struct Emitter* e, int rt, int rt2, int offset) {
	emit32(e, 0x6D400000 | ((offset / 8) & 0x7F) << 15 | rt2 << 10 | SP << 5 | rt);
}

// FMOV sd, sn; FMOV sd, #1.0; MOV sd, vn.s[index]; ZIP1 vd.2s, vn.2s, vm.2s
static void aFmovSS(struct Emitter* e, int rd, int rn) {
	emit32(e, 0x1E204000 | rn << 5 | rd);
}

static void aFmovOne(struct Emitter* e, int rd) {
	emit32(e, 0x1E2E1000 | rd);
}

static void aDupS(struct Emitter* e, int rd, int rn, unsigned index) {
	emit32(e, 0x5E040400 | index << 19 | rn << 5 | rd);
}

// add xd, xn, wm, uxtw
static void aAddUxtw(struct Emitter* e, int rd, int rn, int rm) {
	emit32(e, 0x8B204000 | ((uint32_t) rm << 16) | ((uint32_t) rn << 5) | (uint32_t) rd);
}

static void aZip1S(struct Emitter* e, int rd, int rn, int rm) {
	emit32(e, 0x0E803800 | rm << 16 | rn << 5 | rd);
}

// LDR and STR of s and d registers at [xn, wm, uxtw]
enum { L_LDRS = 0xBC600800, L_STRS = 0xBC200800, L_LDRD = 0xFC600800, L_STRD = 0xFC200800 };

// FR8-FR15 to and from the CPU state, for a call to C that neither reads nor changes the FPU's registers.
static void keepFr(struct Emitter* e) {
	for (int r = 8; r < 16; r += 2) {
		aStpS(e, HOST_FR(r), HOST_FR(r + 1), R_DC, FR(r));
	}
}

static void takeFr(struct Emitter* e) {
	for (int r = 8; r < 16; r += 2) {
		aLdpS(e, HOST_FR(r), HOST_FR(r + 1), R_DC, FR(r));
	}
}

// Tells the host about code that was written or changed; otherwise it may run what was there
// before.
static void flushCode(void* start, void* end) {
	codeMemFlush((char*) start, (char*) end);
}

// Points the branch at site somewhere else. This is how blocks are linked and unlinked.
void backendPatchJump(uint8_t* site, const void* target) {
	codeMemWrite();
	patchBranch(site, target);
	codeMemRun();
	flushCode(site, site + 4);
}

// The fast map's access becomes a branch to its way through the memory routine.
uint8_t* backendFastPatch(uint8_t* access, uint8_t* slow) {
	uint32_t const b = 0x14000000 | ((uint32_t) ((slow - access) >> 2) & 0x3FFFFFF);
	codeMemWrite();
	memcpy(access, &b, 4);
	codeMemRun();
	flushCode(access, access + 4);
	return slow;
}

// Calls a C function anywhere in the address space.
static void callAbs(struct Emitter* e, const void* fn) {
	aMovImm64(e, 16, (uint64_t) (uintptr_t) fn);
	aBlr(e, 16);
}

// Loads a field of struct DC, whatever its offset; a far one goes through x17.
static void loadField(struct Emitter* e, int rt, uint32_t offset, int size) {
	if (size == 4 && offset < 16384 && !(offset & 3)) {
		aLdr(e, rt, R_DC, offset);
	} else if (size == 2 && offset < 8192 && !(offset & 1)) {
		aLdrh(e, rt, R_DC, offset);
	} else if (size == 1 && offset < 4096) {
		aLdrb(e, rt, R_DC, offset);
	} else if (size == 8 && offset < 32768 && !(offset & 7)) {
		aLdrX(e, rt, R_DC, offset);
	} else {
		aMovImm(e, 17, offset);
		aLdst(e, size == 8 ? L_LDRX : size == 4 ? L_LDR : size == 2 ? L_LDRH : L_LDRB, rt, R_DC, 17, L_LSL);
	}
}

// Stores to a field of struct DC, with whichever addressing the offset allows.
static void storeField(struct Emitter* e, int rt, uint32_t offset, int size) {
	if (size == 4 && offset < 16384 && !(offset & 3)) {
		aStr(e, rt, R_DC, offset);
	} else if (size == 2 && offset < 8192 && !(offset & 1)) {
		aStrh(e, rt, R_DC, offset);
	} else if (size == 1 && offset < 4096) {
		aStrb(e, rt, R_DC, offset);
	} else if (size == 8 && offset < 32768 && !(offset & 7)) {
		aStrX(e, rt, R_DC, offset);
	} else {
		aMovImm(e, 17, offset);
		aLdst(e, size == 8 ? L_STRX : size == 4 ? L_STR : size == 2 ? L_STRH : L_STRB, rt, R_DC, 17, L_LSL);
	}
}

// Stores a constant to a field, using w16 as scratch.
static void storeFieldImm(struct Emitter* e, uint32_t offset, uint32_t value, int size) {
	if (!value) {
		storeField(e, ZR, offset, size);
		return;
	}
	aMovImm(e, 16, value);
	storeField(e, 16, offset, size);
}

// xd = the address of a field of struct DC: where one of the memories starts.
static void fieldAddress(struct Emitter* e, int rd, uint32_t offset) {
	if (offset < (1u << 24)) {
		aAddImmX(e, rd, R_DC, offset);
	} else {
		aMovImm(e, rd, offset);
		aDp(e, A_ADD | W64, rd, R_DC, rd, S_LSL, 0);
	}
}

// Shared routines.

// The cycle counter into the CPU state: cycles = nextEvent + w20, in 64 bits. Uses x16 and x17.
static void storeCycles(struct Emitter* e) {
	aSxtw(e, 16, R_CYC);
	loadField(e, 17, OFF(cpu.nextEvent), 8);
	aDp(e, A_ADD | W64, 16, 16, 17, S_LSL, 0);
	storeField(e, 16, OFF(cpu.cycles), 8);
}

// And back: w20 = cycles - nextEvent, which is within a frame or two of 0. Uses x16 and x17.
static void loadCycles(struct Emitter* e) {
	loadField(e, 16, OFF(cpu.cycles), 8);
	loadField(e, 17, OFF(cpu.nextEvent), 8);
	aDp(e, A_SUB | W64, 16, 16, 17, S_LSL, 0);
	aMov(e, R_CYC, 16);
}

// The routine that stores the guest registers held in host registers, the cycle counter and T to
// the CPU state. Preserves x0-x7.
static void emitSpill(struct Emitter* e) {
	for (int r = 0; r < 16; r += 2) {
		aStpW(e, hostReg[r], hostReg[r + 1], R_DC, REG(r));
		aStpS(e, HOST_FR(r), HOST_FR(r + 1), R_DC, FR(r));
	}
	storeCycles(e);
	loadField(e, 16, OFF(cpu.regs.sr), 4);
	aBfi(e, 16, R_T, 0, 1);
	storeField(e, 16, OFF(cpu.regs.sr), 4);
	aRet(e);
}

// Preserves x0-x5 and x7.
static void emitReload(struct Emitter* e) {
	for (int r = 0; r < 16; r += 2) {
		aLdpW(e, hostReg[r], hostReg[r + 1], R_DC, REG(r));
		aLdpS(e, HOST_FR(r), HOST_FR(r + 1), R_DC, FR(r));
	}
	loadField(e, R_FAST, OFF(jitFast), 8);
	loadCycles(e);
	loadField(e, R_T, OFF(cpu.regs.sr), 4);
	aAndBits(e, R_T, R_T, 0, 1);
	aRet(e);
}

// The routine C calls to run compiled code: saves the host's registers, loads the guest's, and
// jumps to the given block.
static void emitEnter(struct Jit* jit, struct Emitter* e) {
	aPush(e, 19, 20, 160);
	aStp(e, 21, 22, 16);
	aStp(e, 23, 24, 32);
	aStp(e, 25, 26, 48);
	aStp(e, 27, 28, 64);
	aStp(e, 29, LR, 80);
	for (int r = 0; r < 8; r += 2) {
		aStpD(e, 8 + r, 9 + r, 96 + 8 * r);
	}
	aMovX(e, R_DC, 0);
	aMovX(e, 2, SP);
	storeField(e, 2, OFF(hostStack), 8);
	aMovX(e, 0, 1);
	aBl(e, jit->reloadRoutine);
	aBr(e, 0);
}

// The way back out: stores the guest registers, restores the host's, and returns the reason.
static void emitExit(struct Jit* jit, struct Emitter* e) {
	loadField(e, 2, OFF(hostStack), 8);
	aMovX(e, SP, 2);
	aBl(e, jit->spillRoutine);
	loadField(e, 0, OFF(exitReason), 4);
	aLdp(e, 21, 22, 16);
	aLdp(e, 23, 24, 32);
	aLdp(e, 25, 26, 48);
	aLdp(e, 27, 28, 64);
	aLdp(e, 29, LR, 80);
	for (int r = 0; r < 8; r += 2) {
		aLdpD(e, 8 + r, 9 + r, 96 + 8 * r);
	}
	aPop(e, 19, 20, 160);
	aRet(e);
}

// The shared tail of the exit stubs of unlinked branches; x0 holds the link.
static void emitExitLink(struct Jit* jit, struct Emitter* e) {
	aLdr(e, 1, 0, offsetof(struct Link, targetKey));
	storeField(e, 1, OFF(exitPc), 4);
	storeField(e, 0, OFF(exitLink), 8);
	storeFieldImm(e, OFF(exitReason), EXIT_LINK, 4);
	aB(e, jit->exitRoutine);
}

// Looks up the block for a key in w0 and jumps to it; returns the branch taken when there is none.
static uint8_t* emitLookup(struct Emitter* e) {
	_Static_assert(LOOKUP_BITS == 16 && sizeof(struct LookupEntry) == 16 && offsetof(struct LookupEntry, key) == 0 && offsetof(struct LookupEntry, entry) == 8, "one UXTH and one LDP");
	aDp(e, A_EOR, 2, 0, 0, S_LSR, 13);
	loadField(e, 1, OFF(lookup), 8);
	emit32(e, 0x8B203000 | (2 << 16) | (1 << 5) | 1);  // add x1, x1, w2, uxth #4
	emit32(e, 0xA9400000 | (3 << 10) | (1 << 5) | 2);  // ldp x2, x3, [x1]
	aDp(e, A_SUBS, ZR, 2, 0, S_LSL, 0);
	uint8_t* miss = aBcond(e, C_NE, NULL);
	aBr(e, 3);
	return miss;
}

// Jumps to the block for a key in w0, or leaves for the run loop to find or compile it.
static void emitDispatchKey(struct Jit* jit, struct Emitter* e) {
	uint8_t* miss = emitLookup(e);
	patchHere(e, miss);
	jit->lookupMiss = e->p;
	storeField(e, 0, OFF(exitPc), 4);
	storeFieldImm(e, OFF(exitReason), EXIT_LOOKUP, 4);
	aB(e, jit->exitRoutine);
}

// An indirect branch's target address in w0: in privileged mode its key is the address; in user
// mode, the address with bit 0 set. An odd address, or one above H'7FFFFFFF in user mode, is the exact
// CPU's to raise an address error for, with the PC as it stands.
static void emitDispatchPc(struct Jit* jit, struct Emitter* e, bool user, uint8_t* exact) {
	aTbnz(e, 0, 0, exact);
	if (user) {
		aTbnz(e, 0, 31, exact);
		aLogicImm(e, A_ORR_IMM, 0, 0, 1);
	}
	aB(e, jit->dispatchKey);
}

// Leaves with the PC in w0, for the exact CPU.
static uint8_t* emitExactPc(struct Jit* jit, struct Emitter* e) {
	uint8_t* start = e->p;
	storeField(e, 0, OFF(cpu.regs.pc), 4);
	storeFieldImm(e, OFF(exitReason), EXIT_EXACT, 4);
	aB(e, jit->exitRoutine);
	return start;
}

// Calls fn(dc, w1) from inside a routine, preserving x0-x15 and the return address.
static void emitPreserveCall(struct Emitter* e, const void* fn) {
	aPush(e, 0, 1, 160);
	aStp(e, 2, 3, 16);
	aStp(e, 4, 5, 32);
	aStp(e, 6, 7, 48);
	aStp(e, 8, 9, 64);
	aStp(e, 10, 11, 80);
	aStp(e, 12, 13, 96);
	aStp(e, 14, 15, 112);
	aStp(e, 17, LR, 128);
	keepFr(e);
	storeCycles(e);
	aMovX(e, 0, R_DC);
	callAbs(e, fn);
	loadCycles(e);
	takeFr(e);
	aLdp(e, 2, 3, 16);
	aLdp(e, 4, 5, 32);
	aLdp(e, 6, 7, 48);
	aLdp(e, 8, 9, 64);
	aLdp(e, 10, 11, 80);
	aLdp(e, 12, 13, 96);
	aLdp(e, 14, 15, 112);
	aLdp(e, 17, LR, 128);
	aPop(e, 0, 1, 160);
}

// Memory access routines. An SH-4 access costs nothing past its instruction's clocks, which compiled
// code counts before it, so the inline paths only find the memory: RAM, the boot ROM for loads, and
// the store queues for 32-bit stores. Everything else, and every access the exact CPU would take an
// exception for, goes through jitSlowAccess.

// Goes through the bus, registers and all; w0 = address, w1 = a value to store. An access that
// faults leaves compiled code before its instruction (jitSlowAccess).
static void emitSlowPath(struct Jit* jit, struct Emitter* e, int kind) {
	// The return address identifies the guest instruction.
	storeField(e, LR, OFF(siteReturn), 8);
	storeCycles(e);
	aPush(e, 8, 9, 80);
	aStp(e, 10, 11, 16);
	aStp(e, 12, 13, 32);
	aStp(e, 14, 15, 48);
	aStrX(e, LR, SP, 64);
	keepFr(e);
	aMov(e, 3, 1);
	aMov(e, 2, 0);
	aMovImm(e, 1, (uint32_t) kind);
	aMovX(e, 0, R_DC);
	callAbs(e, jitSlowAccess);
	if (kind == MEM_LOADS8) {
		aSxtb(e, 0, 0);
	} else if (kind == MEM_LOADS16) {
		aSxth(e, 0, 0);
	}
	aLdp(e, 10, 11, 16);
	aLdp(e, 12, 13, 32);
	aLdp(e, 14, 15, 48);
	aLdrX(e, LR, SP, 64);
	aPop(e, 8, 9, 80);
	takeFr(e);
	loadField(e, R_FAST, OFF(jitFast), 8);
	loadCycles(e);
	loadField(e, 16, OFF(jitFault), 1);
	uint8_t* fine = aCbz(e, 16, NULL);
	storeFieldImm(e, OFF(exitReason), EXIT_STEP, 4);
	aB(e, jit->exitRoutine);
	patchHere(e, fine);
	aRet(e);
}

// Loads data into w0 from [x3 + w2], sign-extended as the kind says.
static void emitLoadData(struct Emitter* e, int kind) {
	aLdst(e, kind == MEM_LOAD32 ? L_LDR : kind == MEM_LOADS16 ? L_LDRSH : L_LDRSB, 0, 3, 2, L_UXTW);
}

// Jumps to toSlow unless w0 is an aligned address in RAM (area 3, in P0-P3). Uses w2.
static void emitRamGuard(struct Emitter* e, int size, uint8_t** toSlow, int* slowCount) {
	aLsrImm(e, 2, 0, 29);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 7);
	toSlow[(*slowCount)++] = aBcond(e, C_EQ, NULL);
	aUbfx(e, 2, 0, 26, 3);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 3);
	toSlow[(*slowCount)++] = aBcond(e, C_NE, NULL);
	if (size > 1) {
		aLogicImm(e, A_ANDS_IMM, ZR, 0, (uint32_t) (size - 1));
		toSlow[(*slowCount)++] = aBcond(e, C_NE, NULL);
	}
}

// A longword read in P4 (w0 = the address, aligned): TCNT0-2 (H'FFD8000C, H'FFD80018, H'FFD80024) of a
// channel that counts read as sh4P4Read() reads them, brought up to date as sh4TimerSync() does it when
// the count doesn't pass 0; anything else, or a count that would, jumps the slow way with w0 as it was.
// (A game that times itself by polling TCNT reads it hundreds of thousands of times a second.) Uses w1-w4,
// x16 and x17.
static void emitTcntRead(struct Emitter* e, uint8_t** toSlow, int* slowCount) {
	uint32_t const tmu = OFF(cpu.tmu);
	uint32_t const since = (uint32_t) offsetof(struct SH4Timer, since);
	uint32_t const tcnt = (uint32_t) offsetof(struct SH4Timer, tcnt);
	uint32_t const tcr = (uint32_t) offsetof(struct SH4Timer, tcr);
	_Static_assert(sizeof(struct SH4Timer) == 24, "the channels are 24 bytes apart");
	// w2 = the offset from TCNT0, w4 = the channel (offset / 12, checked)
	aMovImm(e, 2, 0xFFD8000C);
	aDp(e, A_SUB, 2, 0, 2, S_LSL, 0);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 24);
	toSlow[(*slowCount)++] = aBcond(e, C_HI, NULL);
	aMovImm(e, 3, 0xAAAB);
	aMadd(e, 4, 2, 3, ZR);
	aLsrImm(e, 4, 4, 19);
	aDp(e, A_ADD, 3, 4, 4, S_LSL, 1);
	aDp(e, A_SUBS, ZR, 2, 3, S_LSL, 2);
	toSlow[(*slowCount)++] = aBcond(e, C_NE, NULL);
	// x2 = the channel's struct SH4Timer
	fieldAddress(e, 2, tmu);
	aDp(e, A_ADD | W64, 2, 2, 3, S_LSL, 3);
	// counting: TSTR's bit, and a TPSC of 0-4 (sh4TimerCounting())
	loadField(e, 3, OFF(cpu.tstr), 1);
	aDp(e, A_LSRV, 3, 3, 4, S_LSL, 0);
	toSlow[(*slowCount)++] = aTbz(e, 3, 0, NULL);
	aLdrh(e, 3, 2, tcr);
	aLogicImm(e, A_AND_IMM, 3, 3, 7);
	aDpImm(e, A_SUBS_IMM, ZR, 3, 4);
	toSlow[(*slowCount)++] = aBcond(e, C_HI, NULL);
	// x4 = the period (sh4TimerPeriod()), x16 = the cycles since `since`, x3 = the counts in them
	loadField(e, 4, OFF(cpu.peripheralClocks), 4);
	aDp(e, A_ADD, 3, 3, 3, S_LSL, 0);
	aDpImm(e, A_ADD_IMM, 3, 3, 2);
	aDp(e, A_LSLV | W64, 4, 4, 3, S_LSL, 0);
	aSxtw(e, 16, R_CYC);
	loadField(e, 17, OFF(cpu.nextEvent), 8);
	aDp(e, A_ADD | W64, 16, 16, 17, S_LSL, 0);
	aLdrX(e, 17, 2, since);
	aDp(e, A_SUB | W64, 16, 16, 17, S_LSL, 0);
	emit32(e, 0x9AC00800 | (4u << 16) | (16u << 5) | 3u);  // UDIV x3, x16, x4
	// past 0: the slow way
	aLdr(e, 1, 2, tcnt);
	aDp(e, A_SUBS | W64, ZR, 3, 1, S_LSL, 0);
	toSlow[(*slowCount)++] = aBcond(e, C_HI, NULL);
	emit32(e, 0x9B000000 | (4u << 16) | (17u << 10) | (3u << 5) | 17u);  // MADD x17, x3, x4, x17
	aStrX(e, 17, 2, since);
	aDp(e, A_SUB, 0, 1, 3, S_LSL, 0);
	aStr(e, 0, 2, tcnt);
	aRet(e);
}

// A longword read of a register (w0 = the address, aligned): SB_ISTNRM, SB_ISTEXT and SB_FFST, which a
// game waiting for an interrupt polls, read as hollySbRead() reads them (not with dc->ioWatch set);
// anything else jumps the slow way with w0 as it was. Uses w1-w4.
static void emitStatusRead(struct Emitter* e, uint8_t** toSlow, int* slowCount) {
	uint32_t const sb = OFF(holly.sb);
	loadField(e, 1, OFF(ioWatch), 1);
	toSlow[(*slowCount)++] = aCbnz(e, 1, NULL);
	// w2 = the physical address less SB_ISTNRM's (H'005F6900; with bit 25 set, the NAOMI 2's other CLX2)
	aLogicImm(e, A_AND_IMM, 2, 0, 0x1FFFFFFF);
	aMovImm(e, 1, 0x005F6900);
	aDp(e, A_SUBS, 2, 2, 1, S_LSL, 0);
	uint8_t* notNrm = aBcond(e, C_NE, NULL);
	// SB_ISTNRM: its bits, with bit 30 for anything in SB_ISTEXT and bit 31 for anything in SB_ISTERR
	loadField(e, 1, sb + 0x100, 4);
	loadField(e, 3, sb + 0x104, 4);
	loadField(e, 4, sb + 0x108, 4);
	aLogicImm(e, A_AND_IMM, 0, 1, 0x3FFFFFFF);
	aDpImm(e, A_SUBS_IMM, ZR, 3, 0);
	aCset(e, 3, C_NE);
	aDp(e, A_ORR, 0, 0, 3, S_LSL, 30);
	aDpImm(e, A_SUBS_IMM, ZR, 4, 0);
	aCset(e, 4, C_NE);
	aDp(e, A_ORR, 0, 0, 4, S_LSL, 31);
	aRet(e);
	patchHere(e, notNrm);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 4);
	uint8_t* notExt = aBcond(e, C_NE, NULL);
	loadField(e, 0, sb + 0x104, 4);
	aRet(e);
	patchHere(e, notExt);
	// SB_FFST (H'005F688C): every FIFO empty
	aDpImm(e, A_ADDS_IMM, ZR, 2, 0x74);
	toSlow[(*slowCount)++] = aBcond(e, C_NE, NULL);
	aMovImm(e, 0, 0);
	aRet(e);
}

static uint8_t* emitMemRoutine(struct Jit* jit, struct Emitter* e, int kind, bool user) {
	uint8_t* start = e->p;
	if (user) {
		// User mode: the exact CPU's checks for every access.
		emitSlowPath(jit, e, kind);
		return start;
	}
	bool store = kind >= MEM_STORE32;
	int size = accessSize(kind);
	uint8_t* toSlow[16];
	int slowCount = 0;
	uint8_t* toP4 = NULL;
	if (size > 1) {
		aLogicImm(e, A_ANDS_IMM, ZR, 0, (uint32_t) (size - 1));
		toSlow[slowCount++] = aBcond(e, C_NE, NULL);
	}
	uint8_t* toQueue = NULL;
	if (kind == MEM_STORE32) {
		// The store queues, H'E0000000-H'E3FFFFFF
		aLsrImm(e, 2, 0, 26);
		aDpImm(e, A_SUBS_IMM, ZR, 2, 0x38);
		toQueue = aBcond(e, C_EQ, NULL);
	}
	aLsrImm(e, 2, 0, 29);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 7);
	if (kind == MEM_LOAD32) {
		toP4 = aBcond(e, C_EQ, NULL);
	} else {
		toSlow[slowCount++] = aBcond(e, C_EQ, NULL);
	}
	aUbfx(e, 2, 0, 26, 3);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 3);
	uint8_t* toRam = aBcond(e, C_EQ, NULL);
	// The operand cache's RAM: H'7C000000-H'7FFFFFFF with CCR.ORA set, area 1 or 2 by bit 13 (bit 25
	// with CCR.OIX), as sh4OcRamAt() picks it
	aLsrImm(e, 2, 0, 26);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 0x1F);
	uint8_t* notCache = aBcond(e, C_NE, NULL);
	loadField(e, 3, OFF(cpu.ccr), 4);
	aLogicImm(e, A_ANDS_IMM, ZR, 3, 0x20);
	uint8_t* notRam = aBcond(e, C_EQ, NULL);
	aUbfx(e, 2, 0, 13, 1);
	aUbfx(e, 4, 0, 25, 1);
	aLogicImm(e, A_ANDS_IMM, ZR, 3, 0x80);
	aCsel(e, 2, 4, 2, C_NE);
	aLogicImm(e, A_AND_IMM, 4, 0, 0xFFF);
	aDp(e, A_ORR, 2, 4, 2, S_LSL, 12);
	fieldAddress(e, 3, OFF(cpu.ocram));
	if (store) {
		aLdst(e, size == 4 ? L_STR : size == 2 ? L_STRH : L_STRB, 1, 3, 2, L_UXTW);
	} else {
		emitLoadData(e, kind);
	}
	aRet(e);
	patchHere(e, notCache);
	patchHere(e, notRam);
	uint8_t* toIo = NULL;
	if (!store) {
		// The boot ROM: physical addresses below H'00200000
		aLogicImm(e, A_ANDS_IMM, ZR, 0, 0x1FE00000);
		if (kind == MEM_LOAD32) {
			toIo = aBcond(e, C_NE, NULL);
		} else {
			toSlow[slowCount++] = aBcond(e, C_NE, NULL);
		}
		aLogicImm(e, A_AND_IMM, 2, 0, DC_BIOS_SIZE - 1);
		fieldAddress(e, 3, OFF(bios));
		emitLoadData(e, kind);
		aRet(e);
	} else {
		toSlow[slowCount++] = aB(e, NULL);
	}
	patchHere(e, toRam);
	aLogicImm(e, A_AND_IMM, 2, 0, jit->dc->ramMask);
	fieldAddress(e, 3, OFF(ram));
	if (store) {
		aLdst(e, size == 4 ? L_STR : size == 2 ? L_STRH : L_STRB, 1, 3, 2, L_UXTW);
		aLsrImm(e, 2, 2, 2);
		fieldAddress(e, 3, OFF(ramCode));
		aLdst(e, L_LDRB, 4, 3, 2, L_UXTW);
		uint8_t* clean = aCbz(e, 4, NULL);
		storeField(e, LR, OFF(siteReturn), 8);
		aMov(e, 1, 0);
		emitPreserveCall(e, jitHelperCodeWrite);
		patchHere(e, clean);
	} else {
		emitLoadData(e, kind);
	}
	aRet(e);
	if (toQueue) {
		patchHere(e, toQueue);
		aAndBits(e, 2, 0, 2, 4);
		fieldAddress(e, 3, OFF(cpu.sq));
		aLdst(e, L_STR, 1, 3, 2, L_UXTW);
		aRet(e);
	}
	if (toP4) {
		patchHere(e, toP4);
		emitTcntRead(e, toSlow, &slowCount);
	}
	if (toIo) {
		patchHere(e, toIo);
		emitStatusRead(e, toSlow, &slowCount);
	}
	for (int i = 0; i < slowCount; ++i) {
		patchHere(e, toSlow[i]);
	}
	emitSlowPath(jit, e, kind);
	return start;
}

// A privileged access with MMUCR.AT set (w0 = the address, w1 = a store's value): an address the MMU
// translates through dc->jitMmuMap (jit.c), to RAM inline, counting the UTLB search the exact CPU makes;
// any other through the plain routine, but a store queue's, which the UTLB checks. What the map doesn't
// hold, or translates elsewhere than RAM, goes the slow way, which translates and counts itself.
static uint8_t* emitMmuRoutine(struct Jit* jit, struct Emitter* e, int kind, bool user) {
	uint8_t* start = e->p;
	bool store = kind >= MEM_STORE32;
	int size = accessSize(kind);
	uint8_t* toSlow[8];
	int slowCount = 0;
	if (size > 1) {
		aLogicImm(e, A_ANDS_IMM, ZR, 0, (uint32_t) (size - 1));
		toSlow[slowCount++] = aBcond(e, C_NE, NULL);
	}
	uint8_t* toMap = NULL;
	uint8_t* toMap2 = NULL;
	if (user) {
		// user mode: below H'7C000000 through the map, all else the exact CPU's
		aLsrImm(e, 2, 0, 26);
		aDpImm(e, A_SUBS_IMM, ZR, 2, 0x1F);
		toSlow[slowCount++] = aBcond(e, C_HS, NULL);
		goto map;
	}
	// translated: P3 (H'C0000000-H'DFFFFFFF), and below H'7C000000
	aLsrImm(e, 2, 0, 29);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 6);
	toMap = aBcond(e, C_EQ, NULL);
	aLsrImm(e, 2, 0, 26);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 0x1F);
	toMap2 = aBcond(e, C_LO, NULL);
	if (kind == MEM_STORE32) {
		aDpImm(e, A_SUBS_IMM, ZR, 2, 0x38);
		toSlow[slowCount++] = aBcond(e, C_EQ, NULL);
	}
	aB(e, jit->memRoutines[kind]);
	patchHere(e, toMap);
	patchHere(e, toMap2);
map:
	loadField(e, 3, OFF(jitMmuMap), 8);
	uint8_t* mapped = aCbnzX(e, 3, NULL);
	toSlow[slowCount++] = aB(e, NULL);
	patchHere(e, mapped);
	aLsrImm(e, 2, 0, 12);
	aLslImm(e, 2, 2, 2);
	aLdst(e, L_LDR, 3, 3, 2, L_UXTW);
	aLogicImm(e, A_ANDS_IMM, ZR, 3, (store ? 2u : 1u) << (user ? 2 : 0));
	toSlow[slowCount++] = aBcond(e, C_EQ, NULL);
	// the physical address, and RAM's offset in it
	aLogicImm(e, A_AND_IMM, 3, 3, 0xFFFFF000u);
	aLogicImm(e, A_AND_IMM, 2, 0, 0xFFFu);
	aDp(e, A_ORR, 2, 2, 3, S_LSL, 0);
	aUbfx(e, 3, 2, 26, 3);
	aDpImm(e, A_SUBS_IMM, ZR, 3, 3);
	toSlow[slowCount++] = aBcond(e, C_NE, NULL);
	loadField(e, 3, OFF(utlbSearches), 4);
	aDpImm(e, A_ADD_IMM, 3, 3, 1);
	storeField(e, 3, OFF(utlbSearches), 4);
	aMov(e, 0, 2);
	aLogicImm(e, A_AND_IMM, 2, 0, jit->dc->ramMask);
	fieldAddress(e, 3, OFF(ram));
	if (store) {
		aLdst(e, size == 4 ? L_STR : size == 2 ? L_STRH : L_STRB, 1, 3, 2, L_UXTW);
		aLsrImm(e, 2, 2, 2);
		fieldAddress(e, 3, OFF(ramCode));
		aLdst(e, L_LDRB, 4, 3, 2, L_UXTW);
		uint8_t* clean = aCbz(e, 4, NULL);
		storeField(e, LR, OFF(siteReturn), 8);
		aMov(e, 1, 0);
		emitPreserveCall(e, jitHelperCodeWrite);
		patchHere(e, clean);
	} else {
		emitLoadData(e, kind);
	}
	aRet(e);
	for (int i = 0; i < slowCount; ++i) {
		patchHere(e, toSlow[i]);
	}
	emitSlowPath(jit, e, kind);
	return start;
}

// A store queue sent (w0 = PREF's address, in P4's H'E0000000-H'E3FFFFFF) to the tile accelerator's FIFO
// while its thread takes vertices: queued as dcTaFeed() does it, when that is all there is to do (struct
// DcTaQueue's plain); or to RAM. w0 = 1 then, else 0 with nothing done. For privileged code without the MMU. Uses
// w1-w5, x16, x17, v0 and v1.
static void emitSend(struct Jit* jit, struct Emitter* e) {
#define TAQ(field) ((unsigned) offsetof(struct DcTaQueue, field))
	uint8_t* no[8];
	int count = 0;
	// where to: area 4 or 3 by QACR
	aLogicImm(e, A_AND_IMM, 2, 0, 0x20);
	fieldAddress(e, 3, OFF(cpu.qacr));
	aLsrImm(e, 4, 2, 3);
	aLdst(e, L_LDR, 4, 3, 4, L_UXTW);
	aLogicImm(e, A_AND_IMM, 4, 4, 0x1C);
	fieldAddress(e, 3, OFF(cpu.sq));
	aDp(e, A_ADD | W64, 3, 3, 2, S_LSL, 0);
	aDpImm(e, A_SUBS_IMM, ZR, 4, 3 << 2);
	uint8_t* toRam = aBcond(e, C_EQ, NULL);
	// the FIFO: below H'10800000
	aLogicImm(e, A_AND_IMM, 5, 0, 0x01800000);
	aDp(e, A_ORR, 4, 4, 5, S_LSL, 0);
	aDpImm(e, A_SUBS_IMM, ZR, 4, 0x10);
	no[count++] = aBcond(e, C_NE, NULL);
	loadField(e, 16, OFF(taThread), 8);
	uint8_t* some = aCbnzX(e, 16, NULL);
	no[count++] = aB(e, NULL);
	patchHere(e, some);
	aLdrb(e, 1, 16, TAQ(plain));
	no[count++] = aCbz(e, 1, NULL);
	// a vertex, or the second half of one; w5 = half after it
	aLdrb(e, 2, 16, TAQ(half));
	aMovImm(e, 5, 0);
	uint8_t* second = aCbnz(e, 2, NULL);
	aLdr(e, 4, 3, 0);
	aLsrImm(e, 4, 4, 29);
	aDpImm(e, A_SUBS_IMM, ZR, 4, 7);
	no[count++] = aBcond(e, C_NE, NULL);
	aDpImm(e, A_SUB_IMM, 5, 1, 1);
	patchHere(e, second);
	// room, and not the block that has them given
	aLdrX(e, 4, 16, TAQ(queued));
	aLdrX(e, 17, 16, TAQ(stop));
	aDp(e, A_SUBS | W64, ZR, 4, 17, S_LSL, 0);
	no[count++] = aBcond(e, C_HS, NULL);
	emit32(e, 0xAD400000 | 1 << 10 | 3 << 5 | 0);  // LDP q0, q1, [x3]
	aLogicImm(e, A_AND_IMM, 2, 4, DC_TA_QUEUE - 1);
	aLdrX(e, 3, 16, TAQ(blocks));
	aDp(e, A_ADD | W64, 3, 3, 2, S_LSL, 5);
	// (the thread's core had these lines last: the ones 8 blocks on are asked back for writing now)
	emit32(e, 0xF9800000 | (256 / 8) << 10 | 3 << 5 | 16);  // PRFM PSTL1KEEP, [x3, #256]
	emit32(e, 0xAD000000 | 1 << 10 | 3 << 5 | 0);  // STP q0, q1, [x3]
	aLdrX(e, 3, 16, TAQ(kinds));
	aLdst(e, L_STRB, ZR, 3, 2, L_UXTW);
	aStrb(e, 5, 16, TAQ(half));
	aDpImm(e, A_ADD_IMM | W64, 4, 4, 1);
	aStrX(e, 4, 16, TAQ(queued));
	aMovImm(e, 0, 1);
	aRet(e);
	// RAM no code was compiled from, as dcSqBurst()
	patchHere(e, toRam);
	aLogicImm(e, A_AND_IMM, 2, 0, jit->dc->ramMask & ~31u);
	fieldAddress(e, 4, OFF(ramCode));
	aDp(e, A_ADD | W64, 4, 4, 2, S_LSR, 2);
	aLdrX(e, 4, 4, 0);
	no[count++] = aCbnzX(e, 4, NULL);
	emit32(e, 0xAD400000 | 1 << 10 | 3 << 5 | 0);  // LDP q0, q1, [x3]
	fieldAddress(e, 3, OFF(ram));
	aDp(e, A_ADD | W64, 3, 3, 2, S_LSL, 0);
	emit32(e, 0xAD000000 | 1 << 10 | 3 << 5 | 0);  // STP q0, q1, [x3]
	aMovImm(e, 0, 1);
	aRet(e);
	for (int i = 0; i < count; ++i) {
		patchHere(e, no[i]);
	}
	aMovImm(e, 0, 0);
	aRet(e);
#undef TAQ
}

// Emits everything shared: the entry and exit, the dispatchers, and the memory routines. They are
// emitted once and sit before the first block.
bool backendInit(struct Jit* jit) {
	struct Emitter e = { .start = jit->codeNext, .p = jit->codeNext, .end = jit->codeEnd };
	codeMemWrite();
	jit->spillRoutine = e.p;
	emitSpill(&e);
	jit->reloadRoutine = e.p;
	emitReload(&e);
	jit->enter = (int (*)(struct DC*, void*)) (void*) e.p;
	emitEnter(jit, &e);
	jit->exitRoutine = e.p;
	emitExit(jit, &e);
	jit->exitLinkRoutine = e.p;
	emitExitLink(jit, &e);
	jit->sendRoutine = e.p;
	emitSend(jit, &e);
	jit->dispatchKey = e.p;
	emitDispatchKey(jit, &e);
	uint8_t* exact = emitExactPc(jit, &e);
	jit->dispatchPrivileged = e.p;
	emitDispatchPc(jit, &e, false, exact);
	jit->dispatchUser = e.p;
	emitDispatchPc(jit, &e, true, exact);
	for (int kind = 0; kind < 6; ++kind) {
		jit->memRoutines[kind] = emitMemRoutine(jit, &e, kind, false);
	}
	for (int kind = 0; kind < 6; ++kind) {
		jit->userMemRoutines[kind] = emitMemRoutine(jit, &e, kind, true);
	}
	uint8_t* mmuStart = e.p;
	for (int kind = 0; kind < 6; ++kind) {
		jit->mmuMemRoutines[kind] = emitMmuRoutine(jit, &e, kind, false);
	}
	for (int kind = 0; kind < 6; ++kind) {
		jit->mmuUserMemRoutines[kind] = emitMmuRoutine(jit, &e, kind, true);
	}
	codeMemRun();
	if (e.p > e.end) {
		return false;
	}
	// For ARQDC_PERFMAP.
	static const char* const kinds[6] = { "load32", "loadS16", "loadS8", "store32", "store16", "store8" };
	jitNameCode(jit->spillRoutine, jit->reloadRoutine, "spill");
	jitNameCode(jit->reloadRoutine, (void*) jit->enter, "reload");
	jitNameCode((void*) jit->enter, jit->exitRoutine, "enter");
	jitNameCode(jit->exitRoutine, jit->exitLinkRoutine, "exit");
	jitNameCode(jit->exitLinkRoutine, jit->sendRoutine, "exitLink");
	jitNameCode(jit->sendRoutine, jit->dispatchKey, "send");
	jitNameCode(jit->dispatchKey, jit->dispatchPrivileged, "dispatch");
	jitNameCode(jit->dispatchPrivileged, jit->memRoutines[0], "dispatchPc");
	for (int kind = 0; kind < 6; ++kind) {
		char name[32];
		snprintf(name, sizeof(name), "mem.%s", kinds[kind]);
		jitNameCode(jit->memRoutines[kind], kind < 5 ? jit->memRoutines[kind + 1] : jit->userMemRoutines[0], name);
		snprintf(name, sizeof(name), "userMem.%s", kinds[kind]);
		jitNameCode(jit->userMemRoutines[kind], kind < 5 ? jit->userMemRoutines[kind + 1] : mmuStart, name);
		snprintf(name, sizeof(name), "mmuMem.%s", kinds[kind]);
		jitNameCode(jit->mmuMemRoutines[kind], kind < 5 ? jit->mmuMemRoutines[kind + 1] : jit->mmuUserMemRoutines[0], name);
		snprintf(name, sizeof(name), "mmuUserMem.%s", kinds[kind]);
		jitNameCode(jit->mmuUserMemRoutines[kind], kind < 5 ? jit->mmuUserMemRoutines[kind + 1] : e.p, name);
	}
	flushCode(jit->codeNext, e.p);
	jit->codeNext = e.p;
	return true;
}

// Block compiler.

struct Stub {
	uint8_t* site;
	uint32_t pc;
	int pending;
	// The instruction it comes before.
	int index;
	// In a careful copy: where its code continues after the check.
	uint8_t* resume;
	// A run of stores' check (emitRunCheck()): it goes on after all when the address in w0 isn't RAM's.
	bool run;
};

struct Compiler {
	struct Jit* jit;
	struct DC* dc;
	struct Block* block;
	// Compiled with MMUCR.AT set: every access through the MMU routines, none through the fast map or
	// the stack's inline path.
	bool mmu;
	struct Emitter e;
	struct Inst* insts;
	int count;
	// The block's last unit: its branch, when a delay slot follows it.
	int lastUnit;
	bool careful;
	// Where a waiting loop's way back out of the block goes, or 0, and the loads it makes through
	// registers it doesn't change, which must be from RAM or the boot ROM for the loop to be skipped.
	uint32_t idleExit;
	struct {
		uint8_t base;
		int32_t offset;
	} idleLoads[4];
	int idleLoadCount;

	// Where T is: in w21, or in the host flags as condition hostCc.
	bool hostFlags;
	int hostCc;

	uint8_t liveAfter[MAX_BLOCK_INSTS];
	bool checkpoint[MAX_BLOCK_INSTS + 1];
	int cur;
	// SR.FD seen clear by compiled code since the block (or this instruction of a careful copy) was
	// entered: its check is left out. A check that finds it set always leaves (the exact CPU takes the
	// FPU's exception), and only the exact CPU's instructions that write SR (I_SYSTEM) change it.
	bool fdClear;
	// FPSCR.SZ before each instruction as compiled code expects it: known (from the value at compile
	// time, flipped by each FSCHG; not after an FPSCR load) and set; and whether the code since the last
	// way it could change has checked it
	bool szKnown[MAX_BLOCK_INSTS + 1], szSet[MAX_BLOCK_INSTS + 1], szChecked;
	// FPSCR.PR seen clear by compiled code since the last way it could change, so that arithmetic that
	// asks nothing else of FPSCR leaves its check out: one that finds it set leaves the block after it
	bool prChecked;
	// What each of R0-R15 is known to be a multiple of (as a power of 2, 0-3) since the block was
	// entered: an access through the fast map that went on (a misaligned one never does) shows its
	// base aligned, until an instruction changes the register otherwise. An access whose address is
	// known aligned leaves its check out; alignOk says so for the one being compiled. (Not in a careful
	// copy, entered at any instruction.)
	uint8_t align[16];
	bool alignOk;
	// Stores whose words an earlier one's check has seen free of compiled code (emitRunCheck())
	bool covered[MAX_BLOCK_INSTS + 1];
	// Cycles counted but not yet added to w20.
	int pending;
	// Instructions before this one were compiled with an earlier one (a division's steps, divRun()).
	int skipUntil;
	// (a check before each instruction, a run of stores', and one on its ways out of line, twice for a
	// delay slot)
	struct Stub stubs[4 * MAX_BLOCK_INSTS + 2];
	int stubCount;
	// A conditional branch needs two.
	struct Link links[5 * MAX_BLOCK_INSTS + 8];
	uint8_t* linkSites[5 * MAX_BLOCK_INSTS + 8];
	int linkCount;
	// Accesses whose inline path missed (through the fast map, or without one through R15): they go
	// through the memory routine in the cold code. access: the fast map's instruction, or NULL. An FMOV
	// has three (one register, or a pair), and a delay slot can be compiled twice.
	// pending: the cycles compiled code hasn't added yet, added for the routine and taken off again.
	struct SlowAccess {
		const struct Inst* in;
		int kind;
		uint8_t* sites[4];
		int siteCount;
		uint8_t* resume;
		uint8_t* access;
		int pending;
		int dest;  // the host register a load's result goes to (w0 or a guest register's)
		bool check;  // checks for events after the instruction (memStatic())
		uint8_t* after;  // with check: compiled code after the instruction's writing back
		bool pair;  // an FMOV pair's one access of 8 bytes
		int reg;  // an FPU load or store's register (fpLoad())
		// The host registers the address and a store's value are still in, for the way out of line to put
		// in w0 and w1 (0: they are there)
		int from, value;
	} slow[6 * MAX_BLOCK_INSTS];
	uint8_t* idleHead;  // emitIdleHead()'s way out, or NULL
	struct SlowAccess* lastSlow;  // the last fast access's way out of line, NULL without room for one
	int slowCount;
	// An FPU instruction's other ways, in the cold code: the exact CPU's (sh4Execute(), which counts
	// the instruction's clocks) when helper is NULL, else the helper's. add: the cycles added first;
	// take: taken off again before going back, where compiled code still has them pending. Two at most
	// for an instruction, and a delay slot can be compiled twice.
	struct FpuSlow {
		const struct Inst* in;
		const void* helper;
		uint8_t* sites[12];
		int siteCount;
		int add, take;
		uint8_t* resume;
		bool leave;  // the instruction done, leaves the block for the next one rather than resume
	} fpuSlow[4 * MAX_BLOCK_INSTS];
	int fpuSlowCount;
};

static bool usesFast(const struct Compiler* c);

// A load or store through the fast map: RAM's accesses can't change when events are due, so its way
// out of line checks for them after the access, and no check follows it inline. (Not in a careful
// copy, which checks before every instruction, nor in a delay slot or before one, whose branch and it
// are one step; nor for code that takes the memory routine every time, usesFast().)
// An FPU load or store counts when FPSCR.SZ is known there, so it is one access.
static bool memStatic(const struct Compiler* c, const struct Inst* in) {
	if (!usesFast(c) || c->careful || in->slot) {
		return false;
	}
	int index = (int) (in - c->insts);
	switch (in->id) {
	case SH4_OP_MOVWPC:
	case SH4_OP_MOVLPC:
		return false;
	case SH4_OP_FMOVLD:
	case SH4_OP_FMOVLD0:
	case SH4_OP_FMOVLDP:
	case SH4_OP_FMOVST:
	case SH4_OP_FMOVSTM:
	case SH4_OP_FMOVST0:
		if (!c->szKnown[index]) {
			return false;
		}
		break;
	default:
		if (in->kind != I_MEM) {
			return false;
		}
		break;
	}
	return index + 1 < c->count && !c->insts[index + 1].slot;
}
#define JIT_MEM_STATIC(c, in) memStatic(c, in)

static bool fpuStatic(const struct Compiler* c, const struct Inst* in);
#define JIT_FPU_STATIC(c, in) fpuStatic(c, in)

#include "../jit-compile.h"
#include "../jit-layout.h"

// T.

// Moves T from the host's flags to w21.
static void captureFlags(struct Compiler* c) {
	aCset(&c->e, R_T, c->hostCc);
}

// Called before emitting anything that changes the host flags, or that reads or writes w21.
static void clobberFlags(struct Compiler* c) {
	if (c->hostFlags) {
		captureFlags(c);
		c->hostFlags = false;
	}
}

// After an instruction that leaves T in the host flags as cc, when something reads it.
static void setT(struct Compiler* c, int index, int cc) {
	if (c->liveAfter[index] & F_T) {
		c->hostFlags = true;
		c->hostCc = cc;
	}
}

// Whether something reads the T an instruction writes, for those that write w21 themselves.
static bool tLive(const struct Compiler* c, int index) {
	return c->liveAfter[index] & F_T;
}

// Jumps when T is set (or clear). Leaves T in w21.
static uint8_t* emitTJump(struct Compiler* c, bool set) {
	struct Emitter* e = &c->e;
	if (c->hostFlags) {
		captureFlags(c);
		c->hostFlags = false;
		return aBcond(e, set ? c->hostCc : c->hostCc ^ 1, NULL);
	}
	return set ? aCbnz(e, R_T, NULL) : aCbz(e, R_T, NULL);
}

// Adds the cycles counted so far to the cycle counter, leaving the flags alone.
static void flushPending(struct Compiler* c) {
	if (c->pending) {
		aAddImm(&c->e, R_CYC, R_CYC, c->pending, 17);
	}
	resetPending(c);
}

// Leaves for the exact CPU unless the instructions up to the next check end before the next event.
static void emitCheck(struct Compiler* c, int index, int ahead) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	if (!pendingScalar(c)) {
		flushPending(c);
	}
	int total = c->pending + ahead;
	if (total < 0x1000) {
		aDpImm(e, A_ADDS_IMM, ZR, R_CYC, (unsigned) total);
	} else {
		aAddImm(e, 16, R_CYC, total, 17);
		aDpImm(e, A_SUBS_IMM, ZR, 16, 0);
	}
	struct Stub* stub = &c->stubs[c->stubCount++];
	stub->run = false;
	stub->site = aBcond(e, C_GE, NULL);
	stub->pc = c->insts[index].address;
	stub->pending = c->pending;
	stub->index = index;
	stub->resume = e->p;
}

// After an access memStatic() lets go unchecked inline, on its way out of line (or inline when there
// is no room for one): the check before the next instruction, with pending clocks to add.
static void emitCheckAfter(struct Compiler* c, const struct Inst* in, int pending) {
	struct Emitter* e = &c->e;
	int index = (int) (in - c->insts) + 1;
	int total = pending + ahead(c, index);
	if (total < 0x1000) {
		aDpImm(e, A_ADDS_IMM, ZR, R_CYC, (unsigned) total);
	} else {
		aAddImm(e, 16, R_CYC, total, 17);
		aDpImm(e, A_SUBS_IMM, ZR, 16, 0);
	}
	struct Stub* stub = &c->stubs[c->stubCount++];
	stub->run = false;
	stub->site = aBcond(e, C_GE, NULL);
	stub->pc = c->insts[index].address;
	stub->pending = pending;
	stub->index = index;
	stub->resume = e->p;
}

// Calls a runtime helper with the guest state in memory: after spill(), with its arguments in w1 and
// w2. Its result stays in w0.
static void callHelper(struct Compiler* c, const void* fn) {
	struct Emitter* e = &c->e;
	aMovX(e, 0, R_DC);
	callAbs(e, fn);
	aBl(e, c->jit->reloadRoutine);
}

// Before calling C: brings T and cycles up to date and stores the guest registers.
static void spill(struct Compiler* c) {
	clobberFlags(c);
	flushPending(c);
	aBl(&c->e, c->jit->spillRoutine);
}

// Jumps to the block at a guest address. It is emitted as a jump to a stub that looks the block up,
// and is patched to go straight there once the block exists.
static void emitLinkTo(struct Compiler* c, uint32_t pc) {
	struct Link* link = &c->links[c->linkCount];
	c->linkSites[c->linkCount++] = aB(&c->e, NULL);
	link->targetKey = blockKey(pc, c->block->user);
	link->from = c->block;
}

// On a waiting loop's way back to its start.
static void emitIdleMark(struct Compiler* c, uint32_t to) {
	if (c->idleExit && c->cur == c->lastUnit && to == c->idleExit) {
		storeFieldImm(&c->e, OFF(idleMark), blockKey(c->insts[0].address, c->block->user), 4);
	}
}

// AND, OR, XOR or TST with a constant: as an immediate where AArch64 can encode it, else through
// w16.
static void logicImm(struct Compiler* c, uint32_t immOp, uint32_t regOp, int rd, int rn, uint32_t value) {
	if (!aLogicImm(&c->e, immOp, rd, rn, value)) {
		aMovImm(&c->e, 16, value);
		aDp(&c->e, regOp, rd, rn, 16, S_LSL, 0);
	}
}

// Compiles an instruction on registers. T is worked out only if something later reads it, and the
// host's own flags are used where they come out the same.
static void emitAlu(struct Compiler* c, const struct Inst* in, int index);

// k pairs of divRun() at once. With M clear (DIV0U's unsigned division) the steps are restoring
// division's, carried on by k bits: Rhi, with Q as its sign, is the partial remainder less Rd while Q is
// set, so r0 = Rhi + (Q ? Rd : 0) is the restoring remainder, below Rd in any state the steps reach.
// Then (r0 << k | Rlo's top k bits) / Rd gives the k quotient bits, the last of them T (and Q its
// opposite), and the remainder Rhi (less Rd when T is clear); Rlo takes T and the other k - 1 bits in at
// its bottom as the ROTCLs do. With M set, or r0 not below Rd, the steps are compiled one by one as
// ever. (Checked against the steps from every kind of state, any k.)
static void emitDivRun(struct Compiler* c, int index, int pairs) {
	struct Emitter* e = &c->e;
	int rlo = hostReg[c->insts[index].n], rhi = hostReg[c->insts[index + 1].n], rd = hostReg[c->insts[index + 1].m];
	unsigned k = (unsigned) pairs;
	clobberFlags(c);
	loadField(e, 16, OFF(cpu.regs.sr), 4);
	uint8_t* signedSteps = aTbnz(e, 16, 9, NULL);  // M
	aUbfx(e, 17, 16, 8, 1);  // Q
	aDp(e, A_SUB, 17, ZR, 17, S_LSL, 0);
	aDp(e, A_AND, 17, 17, rd, S_LSL, 0);
	aDp(e, A_ADD, 17, rhi, 17, S_LSL, 0);  // r0
	aDp(e, A_SUBS, ZR, 17, rd, S_LSL, 0);
	uint8_t* outside = aBcond(e, C_HS, NULL);
	aLslImmX(e, 0, 17, k);
	if (k < 32) {
		aLsrImm(e, 1, rlo, 32 - k);
	} else {
		aMov(e, 1, rlo);
	}
	aDp(e, A_ORR | W64, 0, 0, 1, S_LSL, 0);
	aMov(e, 2, rd);
	emit32(e, 0x9AC00800 | (2 << 16) | (0 << 5) | 1);  // UDIV x1, x0, x2: the quotient's k bits
	emit32(e, 0x9B008000 | (2 << 16) | (0 << 10) | (1 << 5) | 3);  // MSUB x3, x1, x2, x0: the remainder
	if (k < 32) {
		aLslImm(e, 4, rlo, k);
		aDp(e, A_ORR, 4, 4, R_T, S_LSL, k - 1);
	} else {
		aLslImm(e, 4, R_T, 31);
	}
	aDp(e, A_ORR, rlo, 4, 1, S_LSR, 1);
	aAndBits(e, R_T, 1, 0, 1);
	aDp(e, A_SUB, 5, 3, 2, S_LSL, 0);
	aDpImm(e, A_SUBS_IMM, ZR, R_T, 0);
	aCsel(e, rhi, 3, 5, C_NE);
	aLogicImm(e, A_EOR_IMM, 5, R_T, 1);
	aBfi(e, 16, 5, 8, 1);
	storeField(e, 16, OFF(cpu.regs.sr), 4);
	uint8_t* done = aB(e, NULL);
	patchHere(e, signedSteps);
	patchHere(e, outside);
	c->skipUntil = index + 2 * pairs;
	for (int i = index; i < index + 2 * pairs; ++i) {
		pendAdd(c, c->insts[i].clocks);
		emitAlu(c, &c->insts[i], i);
		clobberFlags(c);
	}
	patchHere(e, done);
}

static void emitAlu(struct Compiler* c, const struct Inst* in, int index) {
	struct Emitter* e = &c->e;
	int n = in->n;
	int m = in->m;
	int rn = hostReg[n];
	int rm = hostReg[m];
	int r0 = hostReg[0];
	// Those that leave the host flags and T alone.
	switch (in->id) {
	case SH4_OP_MOV:
		if (n != m) {
			aMov(e, rn, rm);
		}
		return;
	case SH4_OP_MOVI:
		aMovImm(e, rn, (uint32_t) in->imm);
		return;
	case SH4_OP_MOVA:
		aMovImm(e, r0, in->target);
		return;
	case SH4_OP_EXTSB:
		aSxtb(e, rn, rm);
		return;
	case SH4_OP_EXTSW:
		aSxth(e, rn, rm);
		return;
	case SH4_OP_EXTUB:
		aAndBits(e, rn, rm, 0, 8);
		return;
	case SH4_OP_EXTUW:
		aUxth(e, rn, rm);
		return;
	case SH4_OP_NOP:
	case SH4_OP_OCBI:
	case SH4_OP_OCBP:
	case SH4_OP_OCBWB:
		return;
	case SH4_OP_LDCGBR:
	case SH4_OP_LDSMACH:
	case SH4_OP_LDSMACL:
	case SH4_OP_LDSPR: {
		uint32_t field = in->id == SH4_OP_LDCGBR ? OFF(cpu.regs.gbr) : in->id == SH4_OP_LDSMACH ? OFF(cpu.regs.mach) : in->id == SH4_OP_LDSMACL ? OFF(cpu.regs.macl) : OFF(cpu.regs.pr);
		storeField(e, rn, field, 4);
		return;
	}
	case SH4_OP_STCGBR:
	case SH4_OP_STSMACH:
	case SH4_OP_STSMACL:
	case SH4_OP_STSPR: {
		uint32_t field = in->id == SH4_OP_STCGBR ? OFF(cpu.regs.gbr) : in->id == SH4_OP_STSMACH ? OFF(cpu.regs.mach) : in->id == SH4_OP_STSMACL ? OFF(cpu.regs.macl) : OFF(cpu.regs.pr);
		loadField(e, rn, field, 4);
		return;
	}
	case SH4_OP_CLRMAC:
		storeField(e, ZR, OFF(cpu.regs.mach), 4);
		storeField(e, ZR, OFF(cpu.regs.macl), 4);
		return;
	case SH4_OP_CLRS:
	case SH4_OP_SETS:
		loadField(e, 16, OFF(cpu.regs.sr), 4);
		if (in->id == SH4_OP_CLRS) {
			aLogicImm(e, A_AND_IMM, 16, 16, ~(uint32_t) SH4_SR_S);
		} else {
			aLogicImm(e, A_ORR_IMM, 16, 16, SH4_SR_S);
		}
		storeField(e, 16, OFF(cpu.regs.sr), 4);
		return;
	case SH4_OP_ADD:
		aDp(e, A_ADD, rn, rn, rm, S_LSL, 0);
		return;
	case SH4_OP_ADDI:
		aAddImm(e, rn, rn, in->imm, 16);
		return;
	case SH4_OP_SUB:
		aDp(e, A_SUB, rn, rn, rm, S_LSL, 0);
		return;
	case SH4_OP_AND:
		aDp(e, A_AND, rn, rn, rm, S_LSL, 0);
		return;
	case SH4_OP_OR:
		aDp(e, A_ORR, rn, rn, rm, S_LSL, 0);
		return;
	case SH4_OP_XOR:
		aDp(e, A_EOR, rn, rn, rm, S_LSL, 0);
		return;
	case SH4_OP_ANDI:
		logicImm(c, A_AND_IMM, A_AND, r0, r0, (uint32_t) in->imm);
		return;
	case SH4_OP_ORI:
		logicImm(c, A_ORR_IMM, A_ORR, r0, r0, (uint32_t) in->imm);
		return;
	case SH4_OP_XORI:
		logicImm(c, A_EOR_IMM, A_EOR, r0, r0, (uint32_t) in->imm);
		return;
	case SH4_OP_NOT:
		aMvn(e, rn, rm);
		return;
	case SH4_OP_NEG:
		aDp(e, A_SUB, rn, ZR, rm, S_LSL, 0);
		return;
	case SH4_OP_MULL:
		aMadd(e, 16, rn, rm, ZR);
		storeField(e, 16, OFF(cpu.regs.macl), 4);
		return;
	case SH4_OP_MULSW:
	case SH4_OP_MULUW:
		if (in->id == SH4_OP_MULSW) {
			aSxth(e, 16, rn);
			aSxth(e, 17, rm);
		} else {
			aUxth(e, 16, rn);
			aUxth(e, 17, rm);
		}
		aMadd(e, 16, 16, 17, ZR);
		storeField(e, 16, OFF(cpu.regs.macl), 4);
		return;
	case SH4_OP_DMULS:
	case SH4_OP_DMULU:
		if (in->id == SH4_OP_DMULS) {
			aSmull(e, 16, rn, rm);
		} else {
			aUmull(e, 16, rn, rm);
		}
		storeField(e, 16, OFF(cpu.regs.macl), 4);
		aLsrImmX(e, 16, 16, 32);
		storeField(e, 16, OFF(cpu.regs.mach), 4);
		return;
	case SH4_OP_SWAPB:
		// The low half's bytes swapped, the high half kept.
		aRev16(e, 16, rm);
		if (n != m) {
			aMov(e, rn, rm);
		}
		aBfxil(e, rn, 16, 0, 16);
		return;
	case SH4_OP_SWAPW:
		aRorImm(e, rn, rm, 16);
		return;
	case SH4_OP_XTRCT:
		aLsrImm(e, 16, rn, 16);
		aDp(e, A_ORR, rn, 16, rm, S_LSL, 16);
		return;
	case SH4_OP_SHLL2:
	case SH4_OP_SHLL8:
	case SH4_OP_SHLL16:
		aLslImm(e, rn, rn, in->id == SH4_OP_SHLL2 ? 2 : in->id == SH4_OP_SHLL8 ? 8 : 16);
		return;
	case SH4_OP_SHLR2:
	case SH4_OP_SHLR8:
	case SH4_OP_SHLR16:
		aLsrImm(e, rn, rn, in->id == SH4_OP_SHLR2 ? 2 : in->id == SH4_OP_SHLR8 ? 8 : 16);
		return;
	default:
		break;
	}
	clobberFlags(c);
	switch (in->id) {
	case SH4_OP_MOVT:
		aMov(e, rn, R_T);
		return;
	case SH4_OP_CLRT:
		aMov(e, R_T, ZR);
		return;
	case SH4_OP_SETT:
		aMovImm(e, R_T, 1);
		return;
	case SH4_OP_STCSR:
		loadField(e, 16, OFF(cpu.regs.sr), 4);
		aBfi(e, 16, R_T, 0, 1);
		aMov(e, rn, 16);
		return;
	case SH4_OP_ADDC:
		// C = T, then the carry out is T.
		aDpImm(e, A_SUBS_IMM, ZR, R_T, 1);
		aDp(e, A_ADCS, rn, rn, rm, S_LSL, 0);
		setT(c, index, C_HS);
		return;
	case SH4_OP_SUBC:
	case SH4_OP_NEGC:
		// C = !T, then the borrow is T.
		aDp(e, A_SUBS, ZR, ZR, R_T, S_LSL, 0);
		aDp(e, A_SBCS, rn, in->id == SH4_OP_SUBC ? rn : ZR, rm, S_LSL, 0);
		setT(c, index, C_LO);
		return;
	case SH4_OP_ADDV:
		aDp(e, A_ADDS, rn, rn, rm, S_LSL, 0);
		setT(c, index, C_VS);
		return;
	case SH4_OP_SUBV:
		aDp(e, A_SUBS, rn, rn, rm, S_LSL, 0);
		setT(c, index, C_VS);
		return;
	case SH4_OP_CMPEQ:
	case SH4_OP_CMPHS:
	case SH4_OP_CMPGE:
	case SH4_OP_CMPHI:
	case SH4_OP_CMPGT: {
		static const int cc[] = { C_EQ, C_HS, C_GE, C_HI, C_GT };
		int which = in->id == SH4_OP_CMPEQ ? 0 : in->id == SH4_OP_CMPHS ? 1 : in->id == SH4_OP_CMPGE ? 2 : in->id == SH4_OP_CMPHI ? 3 : 4;
		aDp(e, A_SUBS, ZR, rn, rm, S_LSL, 0);
		setT(c, index, cc[which]);
		return;
	}
	case SH4_OP_CMPPZ:
		aDpImm(e, A_SUBS_IMM, ZR, rn, 0);
		setT(c, index, C_GE);
		return;
	case SH4_OP_CMPPL:
		aDpImm(e, A_SUBS_IMM, ZR, rn, 0);
		setT(c, index, C_GT);
		return;
	case SH4_OP_CMPIM:
		if (in->imm >= 0) {
			aDpImm(e, A_SUBS_IMM, ZR, r0, (unsigned) in->imm);
		} else {
			aDpImm(e, A_ADDS_IMM, ZR, r0, (unsigned) -in->imm);
		}
		setT(c, index, C_EQ);
		return;
	case SH4_OP_TST:
		aDp(e, A_ANDS, ZR, rn, rm, S_LSL, 0);
		setT(c, index, C_EQ);
		return;
	case SH4_OP_TSTI:
		logicImm(c, A_ANDS_IMM, A_ANDS, ZR, r0, (uint32_t) in->imm);
		setT(c, index, C_EQ);
		return;
	case SH4_OP_CMPSTR:
		// A byte of Rn ^ Rm that is 0: (x - H'01010101) & ~x & H'80808080 is not 0 exactly then.
		aDp(e, A_EOR, 16, rn, rm, S_LSL, 0);
		aMovImm(e, 17, 0x01010101);
		aDp(e, A_SUB, 17, 16, 17, S_LSL, 0);
		aDp(e, A_BIC, 16, 17, 16, S_LSL, 0);
		aLogicImm(e, A_ANDS_IMM, ZR, 16, 0x80808080u);
		setT(c, index, C_NE);
		return;
	case SH4_OP_DT:
		aDpImm(e, A_SUBS_IMM, rn, rn, 1);
		setT(c, index, C_EQ);
		return;
	case SH4_OP_DIV0S:
		// Q from Rn's top bit, M from Rm's, T = Q ^ M.
		aLsrImm(e, 16, rn, 31);
		aLsrImm(e, 17, rm, 31);
		aDp(e, A_EOR, R_T, 16, 17, S_LSL, 0);
		loadField(e, 0, OFF(cpu.regs.sr), 4);
		aBfi(e, 0, 16, 8, 1);
		aBfi(e, 0, 17, 9, 1);
		storeField(e, 0, OFF(cpu.regs.sr), 4);
		return;
	case SH4_OP_DIV0U:
		loadField(e, 16, OFF(cpu.regs.sr), 4);
		aLogicImm(e, A_AND_IMM, 16, 16, ~(uint32_t) (SH4_SR_Q | SH4_SR_M));
		storeField(e, 16, OFF(cpu.regs.sr), 4);
		aMov(e, R_T, ZR);
		return;
	case SH4_OP_DIV1:
		// Without a branch (Q flips with the data). Rn shifted left through T; then, when Q = M, Rm taken
		// away as Rn + ~Rm + 1, else Rm added: C is then the carry, or no borrow. Folding the
		// interpreter's table, T = out ^ C ^ (Q != M) and the new Q = !T ^ M (out: Rn's old top bit).
		loadField(e, 16, OFF(cpu.regs.sr), 4);
		aDp(e, A_EOR, 17, 16, 16, S_LSR, 1);
		aUbfx(e, 17, 17, 8, 1);  // Q != M
		aLsrImm(e, 0, rn, 31);  // out
		aDp(e, A_EOR, 0, 0, 17, S_LSL, 0);
		aLogicImm(e, A_EOR_IMM, 17, 17, 1);  // Q = M: taken away
		aDp(e, A_SUB, 1, ZR, 17, S_LSL, 0);
		aDp(e, A_EOR, 1, rm, 1, S_LSL, 0);  // Rm or ~Rm
		aDp(e, A_ORR, rn, R_T, rn, S_LSL, 1);
		aDpImm(e, A_SUBS_IMM, ZR, 17, 1);  // C = taken away
		aDp(e, A_ADCS, rn, rn, 1, S_LSL, 0);
		aCset(e, 2, C_HS);
		aDp(e, A_EOR, R_T, 2, 0, S_LSL, 0);  // T
		aLsrImm(e, 2, 16, 9);
		aDp(e, A_EOR, 2, 2, R_T, S_LSL, 0);
		aLogicImm(e, A_EOR_IMM, 2, 2, 1);
		aBfi(e, 16, 2, 8, 1);
		storeField(e, 16, OFF(cpu.regs.sr), 4);
		return;
	case SH4_OP_SHAL:
	case SH4_OP_SHLL:
		if (tLive(c, index)) {
			aLsrImm(e, R_T, rn, 31);
		}
		aLslImm(e, rn, rn, 1);
		return;
	case SH4_OP_SHAR:
	case SH4_OP_SHLR:
		if (tLive(c, index)) {
			aAndBits(e, R_T, rn, 0, 1);
		}
		if (in->id == SH4_OP_SHAR) {
			aAsrImm(e, rn, rn, 1);
		} else {
			aLsrImm(e, rn, rn, 1);
		}
		return;
	case SH4_OP_ROTL:
		if (tLive(c, index)) {
			aLsrImm(e, R_T, rn, 31);
		}
		aRorImm(e, rn, rn, 31);
		return;
	case SH4_OP_ROTR:
		if (tLive(c, index)) {
			aAndBits(e, R_T, rn, 0, 1);
		}
		aRorImm(e, rn, rn, 1);
		return;
	case SH4_OP_ROTCL:
		if (index >= c->skipUntil) {
			int pairs = divRun(c, index);
			if (pairs) {
				// (this ROTCL's clocks are counted already, as each of the others' will be)
				c->pending -= in->clocks;
				emitDivRun(c, index, pairs);
				return;
			}
		}
		aLsrImm(e, 16, rn, 31);
		aDp(e, A_ORR, rn, R_T, rn, S_LSL, 1);
		aMov(e, R_T, 16);
		return;
	case SH4_OP_ROTCR:
		aAndBits(e, 16, rn, 0, 1);
		aLsrImm(e, rn, rn, 1);
		aDp(e, A_ORR, rn, rn, R_T, S_LSL, 31);
		aMov(e, R_T, 16);
		return;
	case SH4_OP_SHAD:
	case SH4_OP_SHLD: {
		// Left by Rm's low 5 bits when Rm >= 0; right by 32 - those bits otherwise, all the way when
		// they are 0.
		// Without a branch: in 64 bits, left by the low 5, and the upper half is what the right shift gives.
		aAndBits(e, 16, rm, 0, 5);
		aLsrImm(e, 1, rm, 26);
		aLogicImm(e, A_AND_IMM, 1, 1, 0x20);
		if (in->id == SH4_OP_SHAD) {
			aSxtw(e, 2, rn);
		} else {
			aMov(e, 2, rn);
		}
		aDp(e, A_LSLV | W64, 2, 2, 16, S_LSL, 0);
		aDp(e, A_LSRV | W64, 2, 2, 1, S_LSL, 0);
		aMov(e, rn, 2);
		return;
	}
	default:
		noCode(in);
		return;
	}
}

// The field a load or store through a control or system register moves.
static uint32_t systemField(unsigned id) {
	switch (id) {
	case SH4_OP_STCMGBR:
	case SH4_OP_LDCMGBR:
		return OFF(cpu.regs.gbr);
	case SH4_OP_STSMMACH:
	case SH4_OP_LDSMMACH:
		return OFF(cpu.regs.mach);
	case SH4_OP_STSMMACL:
	case SH4_OP_LDSMMACL:
		return OFF(cpu.regs.macl);
	default:
		return OFF(cpu.regs.pr);
	}
}

// An access through the fast map (dc->jitFast) in privileged code: w0 = the address, w1 = a store's
// value; a load's result in dest (w0 when there is no room for a way out of line), which is returned.
// A misaligned address, or a store to a word compiled code came from, goes through the memory routine
// in the cold code; so does an address the map doesn't hold, whose access faults and is made a branch
// there (backendFastPatch()). Uses w2 and x3.
static void codeMapIndex(struct Compiler* c, int rd, int rn);
static int storeOf(const struct Compiler* c, int index, int* base, int32_t* offset);

// Whether a store of a longword or a pair is compiled as a store queue's (emitQueueInline()): where its
// address register points at them as the block is compiled, which is when it first runs. A guess, which only
// the time taken goes by.
static bool expectsQueue(struct Compiler* c, const struct Inst* in) {
	int base;
	int32_t offset;
	return !c->careful && storeOf(c, (int) (in - c->insts), &base, &offset) && c->dc->cpu.regs.r[base] >> 26 == 0xE0000000u >> 26 && memRoutine(c, MEM_STORE32) == c->jit->memRoutines[MEM_STORE32];
}

// A store queue's address (the fast map can't hold them) in from: x3 = the queues, w2 = where in them. An
// address that isn't one, or is misaligned, leaves for the memory routine.
static void emitQueueInline(struct Compiler* c, struct SlowAccess* slow, int from, bool pair) {
	struct Emitter* e = &c->e;
	aLogicImm(e, A_EOR_IMM, 2, from, 0xE0000000);
	aLogicImm(e, A_ANDS_IMM, ZR, 2, pair ? 0xFC000007 : 0xFC000003);
	slow->sites[slow->siteCount++] = aBcond(e, C_NE, NULL);
	aLogicImm(e, A_AND_IMM, 2, 2, 0x3C);
	fieldAddress(e, 3, OFF(cpu.sq));
}

// An access's address into w0 and a store's value into w1, from where they are (0: already there).
static void moveOperands(struct Emitter* e, int from, int value) {
	if (from) {
		aMov(e, 0, from);
	}
	if (value) {
		aMov(e, 1, value);
	}
}

static int emitFastAccess(struct Compiler* c, const struct Inst* in, int kind, int dest, int from, int value) {
	struct Emitter* e = &c->e;
	int const size = accessSize(kind);
	bool const store = kind >= MEM_STORE32;
	if (c->slowCount == (int) (sizeof(c->slow) / sizeof(c->slow[0]))) {
		// (no room for its way out of line: through the routine, with the pending cycles added)
		moveOperands(e, from, value);
		if (c->pending) {
			aAddImm(e, R_CYC, R_CYC, c->pending, 17);
		}
		aBl(e, memRoutine(c, kind));
		jitRecordSite(c->block, (uint32_t) (e->p - c->block->entry), in->address, in->slot ? in->address - 2 : in->address);
		if (c->pending) {
			aAddImm(e, R_CYC, R_CYC, -c->pending, 17);
		}
		c->lastSlow = NULL;
		return 0;
	}
	struct SlowAccess* slow = &c->slow[c->slowCount++];
	slow->in = in;
	slow->kind = kind;
	slow->siteCount = 0;
	slow->pending = c->pending;
	slow->dest = store ? 0 : dest;
	slow->check = memStatic(c, in);
	slow->after = NULL;
	slow->from = from;
	slow->value = value;
	c->lastSlow = slow;
	if (kind == MEM_STORE32 && expectsQueue(c, in)) {
		slow->access = NULL;
		emitQueueInline(c, slow, from, false);
		aLdst(e, L_STR, value ? value : 1, 3, 2, L_UXTW);
		slow->resume = e->p;
		return 0;
	}
	if (size > 1 && !c->alignOk) {
		aLogicImm(e, A_ANDS_IMM, ZR, from, (uint32_t) (size - 1));
		slow->sites[slow->siteCount++] = aBcond(e, C_NE, NULL);
	}
	if (store && !c->covered[in - c->insts]) {
		codeMapIndex(c, 2, from);
		loadField(e, 3, OFF(jitCodeMap), 8);
		aLdst(e, L_LDRB, 2, 3, 2, L_UXTW);
		slow->sites[slow->siteCount++] = aCbnz(e, 2, NULL);
	}
	slow->access = e->p;
	static const uint32_t ops[] = { [MEM_LOAD32] = L_LDR, [MEM_LOADS16] = L_LDRSH, [MEM_LOADS8] = L_LDRSB, [MEM_STORE32] = L_STR, [MEM_STORE16] = L_STRH, [MEM_STORE8] = L_STRB };
	aLdst(e, ops[kind], store ? (value ? value : 1) : slow->dest, R_FAST, from, L_UXTW);
	slow->resume = e->p;
	return slow->dest;
}

static void emitMemTail(struct Compiler* c, const struct Inst* in, int into);

// Compiles a load or store: works out the address, calls the shared routine (or takes the inline
// path for the stack), and then writes the result and the base back, so an access that faults
// leaves the registers as they were.
static void emitMem(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int n = in->n;
	int m = in->m;
	int rn = hostReg[n];
	int rm = hostReg[m];
	int r0 = hostReg[0];
	int kind = memKind(in);
	uint32_t at = in->slot ? in->address - 2 : in->address;
	clobberFlags(c);
	// The instruction's clocks come first, so a register sees the time it is read or written at:
	// added here when the memory routine is called inline, else by the way out of line, which only a
	// register or an access the fast map doesn't hold takes (RAM's time is no one's to see).
	bool fast = usesFast(c);
	if (!fast) {
		flushPending(c);
	}
	if (in->id == SH4_OP_MOVWPC || in->id == SH4_OP_MOVLPC) {
		int32_t offset;
		if (jitPlainRead(c->dc, in->target, in->size, &offset)) {
			if (c->block->mapped) {
				// (the UTLB search the exact CPU makes for it)
				loadField(e, 16, OFF(utlbSearches), 4);
				aDpImm(e, A_ADD_IMM, 16, 16, 1);
				storeField(e, 16, OFF(utlbSearches), 4);
			}
			if (in->size == 4) {
				loadField(e, rn, (uint32_t) offset, 4);
			} else {
				loadField(e, 16, (uint32_t) offset, 2);
				aSxth(e, rn, 16);
			}
		} else {
			flushPending(c);
			aMovImm(e, 0, in->target);
			aBl(e, memRoutine(c, kind));
			jitRecordSite(c->block, (uint32_t) (e->p - c->block->entry), in->address, at);
			aMov(e, rn, 0);
		}
		return;
	}
	// The address into w0, a store's value into w1, or, for an access through the fast map, left in the
	// registers they are in: from and value (0: in w0 and w1). base: the register the address comes from,
	// and offset what is added to it (when base is the address's only register).
	int from = 0, value = 0;
	int base = -1;
	int32_t offset = 0;
	switch (in->id) {
	case SH4_OP_MOVBS:
	case SH4_OP_MOVWS:
	case SH4_OP_MOVLS:
		base = n;
		from = rn;
		value = rm;
		break;
	case SH4_OP_MOVCAL:
		base = n;
		from = rn;
		value = r0;
		break;
	case SH4_OP_MOVBL:
	case SH4_OP_MOVWL:
	case SH4_OP_MOVLL:
	case SH4_OP_MOVBP:
	case SH4_OP_MOVWP:
	case SH4_OP_MOVLP:
		base = m;
		from = rm;
		break;
	case SH4_OP_MOVBM:
	case SH4_OP_MOVWM:
	case SH4_OP_MOVLM:
		base = n;
		offset = -(int32_t) in->size;
		aDpImm(e, A_SUB_IMM, 0, rn, (unsigned) in->size);
		value = rm;
		break;
	case SH4_OP_STCMGBR:
	case SH4_OP_STSMMACH:
	case SH4_OP_STSMMACL:
	case SH4_OP_STSMPR:
		base = n;
		offset = -4;
		aDpImm(e, A_SUB_IMM, 0, rn, 4);
		loadField(e, 1, systemField(in->id), 4);
		break;
	case SH4_OP_LDCMGBR:
	case SH4_OP_LDSMMACH:
	case SH4_OP_LDSMMACL:
	case SH4_OP_LDSMPR:
		base = n;
		from = rn;
		break;
	case SH4_OP_MOVBS4:
	case SH4_OP_MOVWS4:
		base = m;
		offset = in->imm;
		aAddImm(e, 0, rm, in->imm, 16);
		value = r0;
		break;
	case SH4_OP_MOVLS4:
		base = n;
		offset = in->imm;
		aAddImm(e, 0, rn, in->imm, 16);
		value = rm;
		break;
	case SH4_OP_MOVBL4:
	case SH4_OP_MOVWL4:
	case SH4_OP_MOVLL4:
		base = m;
		offset = in->imm;
		aAddImm(e, 0, rm, in->imm, 16);
		break;
	case SH4_OP_MOVBS0:
	case SH4_OP_MOVWS0:
	case SH4_OP_MOVLS0:
		aDp(e, A_ADD, 0, rn, r0, S_LSL, 0);
		value = rm;
		break;
	case SH4_OP_MOVBL0:
	case SH4_OP_MOVWL0:
	case SH4_OP_MOVLL0:
		aDp(e, A_ADD, 0, rm, r0, S_LSL, 0);
		break;
	case SH4_OP_MOVBSG:
	case SH4_OP_MOVWSG:
	case SH4_OP_MOVLSG:
		loadField(e, 0, OFF(cpu.regs.gbr), 4);
		aAddImm(e, 0, 0, in->imm, 16);
		value = r0;
		break;
	default:
		// MOVBLG, MOVWLG, MOVLLG
		loadField(e, 0, OFF(cpu.regs.gbr), 4);
		aAddImm(e, 0, 0, in->imm, 16);
		break;
	}
	if (!fast) {
		moveOperands(e, from, value);
	}
	// A load's result straight into its register where the fast map's access can put it there
	int into = 0;
	if (fast) {
		int dest = 0;
		switch (in->id) {
		case SH4_OP_MOVBL:
		case SH4_OP_MOVWL:
		case SH4_OP_MOVLL:
		case SH4_OP_MOVLL4:
		case SH4_OP_MOVBL0:
		case SH4_OP_MOVWL0:
		case SH4_OP_MOVLL0:
		case SH4_OP_MOVBP:
		case SH4_OP_MOVWP:
		case SH4_OP_MOVLP:
			dest = rn;
			break;
		case SH4_OP_MOVBL4:
		case SH4_OP_MOVWL4:
		case SH4_OP_MOVBLG:
		case SH4_OP_MOVWLG:
		case SH4_OP_MOVLLG:
			dest = r0;
			break;
		}
		// (the base register is a multiple of the size when the address is one, the offset being one)
		int lg = in->size == 4 ? 2 : in->size == 2 ? 1 : 0;
		// (a delay slot, compiled for each way its branch goes, learns nothing for the other)
		bool track = !c->careful && base >= 0 && !(offset & (in->size - 1));
		c->alignOk = track && c->align[base] >= lg;
		into = emitFastAccess(c, in, kind, dest, from, value);
		c->alignOk = false;
		if (track && !in->slot && c->align[base] < lg) {
			c->align[base] = (uint8_t) lg;
		}
	} else if (base == 15 && in->size == 4 && !c->block->user && !c->mmu) {
		// Through the stack pointer, which points into RAM: inline when it lands there aligned and,
		// for a store, misses compiled code; otherwise through the memory routine out of line.
		struct SlowAccess* slow = &c->slow[c->slowCount++];
		slow->in = in;
		slow->kind = kind;
		slow->siteCount = 0;
		slow->access = NULL;
		slow->from = slow->value = 0;
		slow->pending = c->pending;
		slow->dest = 0;
		slow->check = false;
		emitRamGuard(e, 4, slow->sites, &slow->siteCount);
		aLogicImm(e, A_AND_IMM, 2, 0, c->dc->ramMask & ~3u);
		if (!in->load) {
			aLsrImm(e, 3, 2, 2);
			fieldAddress(e, 4, OFF(ramCode));
			aLdst(e, L_LDRB, 4, 4, 3, L_UXTW);
			slow->sites[slow->siteCount++] = aCbnz(e, 4, NULL);
			fieldAddress(e, 3, OFF(ram));
			aLdst(e, L_STR, 1, 3, 2, L_UXTW);
		} else {
			fieldAddress(e, 3, OFF(ram));
			aLdst(e, L_LDR, 0, 3, 2, L_UXTW);
		}
		slow->resume = e->p;
	} else {
		aBl(e, memRoutine(c, kind));
		jitRecordSite(c->block, (uint32_t) (e->p - c->block->entry), in->address, at);
	}
	emitMemTail(c, in, into);
	if (fast && memStatic(c, in)) {
		if (c->lastSlow) {
			c->lastSlow->after = e->p;
		} else {
			// (no room for a way out of line: the check inline)
			clobberFlags(c);
			emitCheckAfter(c, in, c->pending);
		}
	}
}

// What a load or store writes back after its access (a load's result in w0 unless into, put in its
// register by the access).
static void emitMemTail(struct Compiler* c, const struct Inst* in, int into) {
	struct Emitter* e = &c->e;
	int n = in->n, m = in->m, rn = hostReg[n], rm = hostReg[m], r0 = hostReg[0];
	switch (in->id) {
	case SH4_OP_MOVBL:
	case SH4_OP_MOVWL:
	case SH4_OP_MOVLL:
	case SH4_OP_MOVLL4:
	case SH4_OP_MOVBL0:
	case SH4_OP_MOVWL0:
	case SH4_OP_MOVLL0:
		if (!into) {
			aMov(e, rn, 0);
		}
		break;
	case SH4_OP_MOVBL4:
	case SH4_OP_MOVWL4:
	case SH4_OP_MOVBLG:
	case SH4_OP_MOVWLG:
	case SH4_OP_MOVLLG:
		if (!into) {
			aMov(e, r0, 0);
		}
		break;
	case SH4_OP_MOVBP:
	case SH4_OP_MOVWP:
	case SH4_OP_MOVLP:
		if (n != m) {
			aDpImm(e, A_ADD_IMM, rm, rm, (unsigned) in->size);
		}
		if (!into) {
			aMov(e, rn, 0);
		}
		break;
	case SH4_OP_MOVBM:
	case SH4_OP_MOVWM:
	case SH4_OP_MOVLM:
	case SH4_OP_STCMGBR:
	case SH4_OP_STSMMACH:
	case SH4_OP_STSMMACL:
	case SH4_OP_STSMPR:
		aDpImm(e, A_SUB_IMM, rn, rn, (unsigned) in->size);
		break;
	case SH4_OP_LDCMGBR:
	case SH4_OP_LDSMMACH:
	case SH4_OP_LDSMMACL:
	case SH4_OP_LDSMPR:
		storeField(e, 0, systemField(in->id), 4);
		aDpImm(e, A_ADD_IMM, rn, rn, 4);
		break;
	default:
		break;
	}
}

// An instruction compiled code leaves to sh4Execute(), with compiled code on either side; an
// exception it takes goes on in the handler.
static void emitExecute(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	spill(c);
	aMovImm(e, 1, in->opcode | (uint32_t) in->id << 16);
	aMovImm(e, 2, in->address | in->slot);
	callHelper(c, jitHelperExecute);
	aDpImm(e, A_ADDS_IMM, ZR, 0, 1);
	uint8_t* on = aBcond(e, C_EQ, NULL);
	aB(e, c->jit->dispatchKey);
	patchHere(e, on);
}

// The FPU's registers by number: FR0-FR15 are 0-15, in host registers, XF0-XF15 16-31, in the CPU state.
static void fpLoad(struct Emitter* e, int rt, int reg) {
	if (reg < 16) {
		aFmovWS(e, rt, HOST_FR(reg));
	} else {
		loadField(e, rt, XF(reg - 16), 4);
	}
}

static void fpStore(struct Emitter* e, int rt, int reg) {
	if (reg < 16) {
		aFmovSW(e, HOST_FR(reg), rt);
	} else {
		storeField(e, rt, XF(reg - 16), 4);
	}
}

// Where FMOV's register n is with FPSCR.SZ set: DRn's first half for an even n, XDn's for an odd one.
static int pairReg(int n) {
	return n & 1 ? 16 + (n & 14) : n & 14;
}

// Two of XF0-XF15, the even one n, to or from the low half of a v register. Uses x16 for the last two
// pairs, which LDUR and STUR don't reach.
static void xfPair(struct Emitter* e, bool store, int vt, int n) {
	uint32_t const op = store ? 0xFC000000 : 0xFC400000;
	if (XF(n) < 256) {
		emit32(e, op | ((uint32_t) XF(n) << 12) | (R_DC << 5) | (uint32_t) vt);
	} else {
		aAddImmX(e, 16, R_DC, XF(n));
		emit32(e, op | (16 << 5) | (uint32_t) vt);
	}
}

// A pair to and from the low half of a v register: the even register in the lower word.
static void fpLoadPair(struct Emitter* e, int vt, int reg) {
	if (reg < 16) {
		aZip1S(e, vt, HOST_FR(reg), HOST_FR(reg + 1));
	} else {
		xfPair(e, false, vt, reg - 16);
	}
}

static void fpStorePair(struct Emitter* e, int vt, int reg) {
	if (reg < 16) {
		aFmovSS(e, HOST_FR(reg), vt);
		aDupS(e, HOST_FR(reg + 1), vt, 1);
	} else {
		xfPair(e, true, vt, reg - 16);
	}
}

// An FPU access's address into w0: FMOV's @Rm, @Rm+, @(R0,Rm), @Rn, @-Rn (less size) or @(R0,Rn).
static void fpuAddress(struct Compiler* c, const struct Inst* in, int size) {
	struct Emitter* e = &c->e;
	switch (in->id) {
	case SH4_OP_FMOVLD:
	case SH4_OP_FMOVLDP:
		aMov(e, 0, hostReg[in->m]);
		break;
	case SH4_OP_FMOVLD0:
		aDp(e, A_ADD, 0, hostReg[in->m], hostReg[0], S_LSL, 0);
		break;
	case SH4_OP_FMOVST:
		aMov(e, 0, hostReg[in->n]);
		break;
	case SH4_OP_FMOVSTM:
		aAddImm(e, 0, hostReg[in->n], -size, 16);
		break;
	default:  // FMOVST0
		aDp(e, A_ADD, 0, hostReg[in->n], hostReg[0], S_LSL, 0);
		break;
	}
}

// The host register that is an FPU access's address, or 0 where it has to be worked out (fpuAddress()).
static int fpuBase(const struct Inst* in) {
	return in->id == SH4_OP_FMOVLD || in->id == SH4_OP_FMOVLDP ? hostReg[in->m] : in->id == SH4_OP_FMOVST ? hostReg[in->n] : 0;
}

// One 32-bit FPU load or store through the memory routine: to or from the register (the address in w0,
// plus 4 for a pair's second half).
static void fpuAccess(struct Compiler* c, const struct Inst* in, int reg, int plus) {
	struct Emitter* e = &c->e;
	if (plus) {
		aAddImm(e, 0, 0, plus, 16);
	}
	if (!in->load) {
		fpLoad(e, 1, reg);
	}
	aBl(e, memRoutine(c, in->load ? MEM_LOAD32 : MEM_STORE32));
	jitRecordSite(c->block, (uint32_t) (e->p - c->block->entry), in->address, in->slot ? in->address - 2 : in->address);
	if (in->load) {
		fpStore(e, 0, reg);
	}
}

static void fpuWriteBack(struct Compiler* c, const struct Inst* in, int size);

// Whether an FPU access's address is known to be a multiple of its size (4 or 8), and that its base is once
// the access has gone on: only where one way of FPSCR.SZ is compiled (known), as the other wouldn't show it
static bool fpuAligned(struct Compiler* c, const struct Inst* in, int size, bool known) {
	uint8_t const lg = size == 8 ? 3 : 2;
	int const base = in->load ? in->m : in->n;
	if (c->careful) {
		return false;
	}
	if (in->id == SH4_OP_FMOVLD0 || in->id == SH4_OP_FMOVST0) {
		return c->align[base] >= lg && c->align[0] >= lg;
	}
	bool const aligned = c->align[base] >= lg;
	if (known && !in->slot && !aligned) {
		c->align[base] = lg;
	}
	return aligned;
}

// An FPU load or store through the fast map, at the address in from: one register, or a pair in one
// access of 8 bytes (whose address has been checked; FR's straight to and from their two registers). A misaligned address, one the map doesn't hold,
// or a store to words compiled code came from goes out of line (emitSlowFpu()), one longword after the
// other. There is always room: an instruction has two such accesses at most, a delay slot four.
static void emitFastFpu(struct Compiler* c, const struct Inst* in, int reg, bool pair, bool aligned, int from) {
	struct Emitter* e = &c->e;
	struct SlowAccess* slow = &c->slow[c->slowCount++];
	*slow = (struct SlowAccess) { .in = in, .kind = in->load ? MEM_LOAD32 : MEM_STORE32, .pending = c->pending, .check = memStatic(c, in), .pair = pair, .reg = reg, .from = from };
	if (expectsQueue(c, in)) {
		emitQueueInline(c, slow, from, pair);
		if (pair && reg < 16) {
			aDp(e, A_ADD | W64, 3, 3, 2, S_LSL, 0);
			aStpS(e, HOST_FR(reg), HOST_FR(reg + 1), 3, 0);
		} else {
			if (pair) {
				xfPair(e, false, 0, reg - 16);
			}
			aLdst(e, pair ? L_STRD : L_STRS, pair ? 0 : HOST_FR(reg), 3, 2, L_UXTW);
		}
		fpuWriteBack(c, in, pair ? 8 : 4);
		slow->after = e->p;
		return;
	}
	if (!pair && !aligned) {
		aLogicImm(e, A_ANDS_IMM, ZR, from, 3);
		slow->sites[slow->siteCount++] = aBcond(e, C_NE, NULL);
	}
	if (!in->load && !c->covered[in - c->insts]) {
		codeMapIndex(c, 2, from);
		loadField(e, 3, OFF(jitCodeMap), 8);
		aLdst(e, pair ? L_LDRH : L_LDRB, 2, 3, 2, L_UXTW);
		slow->sites[slow->siteCount++] = aCbnz(e, 2, NULL);
	}
	if (pair && reg < 16) {
		aAddUxtw(e, 16, R_FAST, from);
		slow->access = e->p;
		(in->load ? aLdpS : aStpS)(e, HOST_FR(reg), HOST_FR(reg + 1), 16, 0);
	} else {
		if (pair && !in->load) {
			xfPair(e, false, 0, reg - 16);
		}
		slow->access = e->p;
		aLdst(e, pair ? (in->load ? L_LDRD : L_STRD) : in->load ? L_LDRS : L_STRS, pair ? 0 : HOST_FR(reg), R_FAST, from, L_UXTW);
		if (pair && in->load) {
			xfPair(e, true, 0, reg - 16);
		}
	}
	fpuWriteBack(c, in, pair ? 8 : 4);
	slow->after = e->p;
}

// What an FPU load or store does to its address register afterwards.
static void fpuWriteBack(struct Compiler* c, const struct Inst* in, int size) {
	if (in->id == SH4_OP_FMOVLDP) {
		aAddImm(&c->e, hostReg[in->m], hostReg[in->m], size, 16);
	} else if (in->id == SH4_OP_FMOVSTM) {
		aAddImm(&c->e, hostReg[in->n], hostReg[in->n], -size, 16);
	}
}

// An FPU move, compiled (I_FPU). Its clocks are counted on the compiled path; the other path is
// emitExecute()'s, where sh4Execute() counts them.
// A logical operation with a constant: w7 holds it when it can't be encoded.
static void logicConst(struct Emitter* e, uint32_t immOp, uint32_t regOp, int rd, int rn, uint32_t value) {
	if (!aLogicImm(e, immOp, rd, rn, value)) {
		aMovImm(e, 7, value);
		aDp(e, regOp, rd, rn, 7, S_LSL, 0);
	}
}

// Compares wn with a constant, with w7 when it doesn't fit 12 bits.
static void compareConst(struct Emitter* e, int rn, uint32_t value) {
	if (value < 0x1000) {
		aDpImm(e, A_SUBS_IMM, ZR, rn, value);
	} else {
		aMovImm(e, 7, value);
		aDp(e, A_SUBS, ZR, rn, 7, S_LSL, 0);
	}
}

// SCVTF dd, wn
static inline void aScvtfDW(struct Emitter* e, int rd, int rn) {
	emit32(e, 0x1E620000 | (rn << 5) | rd);
}

// The exact result of a single-precision operation in d0 (no more than 53 bits, so the host's
// rounding to single is the one rounding): rounded to the nearest single, which must be a normal
// number, or toward zero; into FRn with the inexact cause and flag. Uses w0-w4 and d1.
static void fpuRoundExact(struct Compiler* c, int n, uint8_t** fail, int* failCount) {
	struct Emitter* e = &c->e;
	// the exact result in d0; rounded to the nearest single in w0, which must be a normal number
	aFcvtSD(e, 1, 0);
	aFmovWS(e, 0, 1);
	aUbfx(e, 2, 0, 23, 8);
	aDpImm(e, A_SUB_IMM, 2, 2, 1);
	aDpImm(e, A_SUBS_IMM, ZR, 2, 253);
	fail[(*failCount)++] = aBcond(e, C_HI, NULL);
	// inexact if it differs from the exact result; rounded away from zero if its magnitude is larger
	aFcvtDS(e, 1, 1);
	aFmovXD(e, 2, 1);
	aFmovXD(e, 3, 0);
	aLslImmX(e, 2, 2, 1);
	aLslImmX(e, 3, 3, 1);
	aDp(e, A_SUBS | W64, ZR, 2, 3, S_LSL, 0);
	aCset(e, 2, C_HI);
	aCset(e, 3, C_NE);
	if (c->dc->cpu.regs.fpscr & SH4_FPSCR_RM) {
		aDp(e, A_SUB, 0, 0, 2, S_LSL, 0);
		aUbfx(e, 4, 0, 23, 8);
		fail[(*failCount)++] = aCbz(e, 4, NULL);
	}
	fpStore(e, 0, n);
	aDp(e, A_ORR, 4, ZR, 3, S_LSL, SH4_FPSCR_CAUSE_SHIFT);
	aDp(e, A_ORR, 4, 4, 3, S_LSL, SH4_FPSCR_FLAG_SHIFT);
	loadField(e, 0, OFF(cpu.regs.fpscr), 4);
	logicConst(e, A_AND_IMM, A_AND, 0, 0, ~(0x3Fu << SH4_FPSCR_CAUSE_SHIFT));
	aDp(e, A_ORR, 0, 0, 4, S_LSL, 0);
	storeField(e, 0, OFF(cpu.regs.fpscr), 4);
}

// The bits of FPSCR that have to be as they were at compile time for compiled code to do an FPU
// instruction's arithmetic itself, or ~0 when it leaves it to its helper.
static uint32_t fpuMask(const struct Compiler* c, const struct Inst* in) {
	uint32_t const fpscr = c->dc->cpu.regs.fpscr;
	uint32_t mask;
	switch (in->id) {
	case SH4_OP_FNEG:
	case SH4_OP_FABS:
		return 0;
	case SH4_OP_FCMPEQ:
	case SH4_OP_FCMPGT:
	case SH4_OP_FTRC:
		mask = SH4_FPSCR_PR;
		break;
	case SH4_OP_FIPR:
	case SH4_OP_FTRV:
	case SH4_OP_FSQRT:
	case SH4_OP_FSRRA:
		if (!c->dc->leanFloat) {
			return ~0u;
		}
		mask = SH4_FPSCR_PR;
		break;
	case SH4_OP_FADD:
	case SH4_OP_FSUB:
	case SH4_OP_FMUL:
	case SH4_OP_FDIV:
	case SH4_OP_FMAC:
	case SH4_OP_FLOAT:
		// (FLOAT is exact with Balanced float too, as sh4FpuOp() has it)
		if (c->dc->leanFloat && in->id != SH4_OP_FLOAT) {
			mask = SH4_FPSCR_PR;
			break;
		}
		mask = SH4_FPSCR_PR | SH4_FPSCR_RM | 0x1Fu << SH4_FPSCR_ENABLE_SHIFT;
		if ((fpscr & SH4_FPSCR_RM) > 1) {
			return ~0u;
		}
		break;
	default:
		return ~0u;
	}
	return fpscr & mask & ~(uint32_t) SH4_FPSCR_RM ? ~0u : mask;
}

// FPU arithmetic compiled code does itself, and PREF: what can change when events are due (a helper's
// extra clocks, a store queue sent) is out of line, which checks for them before it comes back, so no
// check follows it inline. (Not in a careful copy, a delay slot or before one, as memStatic().)
static bool fpuStatic(const struct Compiler* c, const struct Inst* in) {
	int const index = (int) (in - c->insts);
	return !c->careful && !in->slot && index + 1 < c->count && !c->insts[index + 1].slot && (in->id == SH4_OP_PREF || fpuMask(c, in) != ~0u);
}

static void fpuSlowWay(struct Compiler* c, const struct Inst* in, const void* helper, uint8_t* const* sites, int siteCount, int add);

// The FPU arithmetic compiled code does itself, as the x64 backend's fpuNative() says.
static bool fpuNative(struct Compiler* c, const struct Inst* in, uint8_t** fail, int* failCount) {
	struct Emitter* e = &c->e;
	int n = in->n, m = in->m;
	uint32_t fpscr = c->dc->cpu.regs.fpscr, mask = fpuMask(c, in);
	if (mask == ~0u) {
		return false;
	}
	if (!mask) {
		// FNEG or FABS
		// (FNEG and FABS of the host's, which only touch the sign)
		emit32(e, (in->id == SH4_OP_FNEG ? 0x1E214000u : 0x1E20C000u) | HOST_FR(n) << 5 | HOST_FR(n));
		return true;
	}
	if (mask == SH4_FPSCR_PR) {
		// (a test and b.ne rather than TBNZ, whose reach the cold code may be beyond)
		bool const once = !in->slot && !c->careful;
		if (!once || !c->prChecked) {
			loadField(e, 0, OFF(cpu.regs.fpscr), 4);
			aLogicImm(e, A_ANDS_IMM, ZR, 0, SH4_FPSCR_PR);
			uint8_t* set = aBcond(e, C_NE, NULL);
			if (once) {
				// Checked once from the last way it could change on: when it is set, the helper does the
				// instruction and the block is left after it
				fpuSlowWay(c, in, dcJitFpuHelper(in->id), &set, 1, c->pending);
				c->fpuSlow[c->fpuSlowCount - 1].leave = true;
				c->prChecked = true;
			} else {
				fail[(*failCount)++] = set;
			}
		}
	} else {
		loadField(e, 0, OFF(cpu.regs.fpscr), 4);
		logicConst(e, A_AND_IMM, A_AND, 0, 0, mask);
		compareConst(e, 0, fpscr & mask);
		fail[(*failCount)++] = aBcond(e, C_NE, NULL);
	}
	if (in->id == SH4_OP_FTRC) {
		// FRm toward zero into FPUL, the cause cleared. From 2^31 up either way (-2^31 itself is fine, but
		// rare) and for a NaN it is the helper's. A zero or a denormalized number gives 0, as FCVTZS does.
		fpLoad(e, 0, n);
		aUbfx(e, 1, 0, 23, 8);
		aDpImm(e, A_SUBS_IMM, ZR, 1, 127 + 31);
		fail[(*failCount)++] = aBcond(e, C_HS, NULL);
		aFcvtzsWS(e, 0, HOST_FR(n));
		storeField(e, 0, OFF(cpu.regs.fpul), 4);
		loadField(e, 0, OFF(cpu.regs.fpscr), 4);
		logicConst(e, A_AND_IMM, A_AND, 0, 0, ~(0x3Fu << SH4_FPSCR_CAUSE_SHIFT));
		storeField(e, 0, OFF(cpu.regs.fpscr), 4);
		return true;
	}
	if (in->id == SH4_OP_FLOAT) {
		// FPUL as a signed integer into FRn: exact in double, rounded once to single by
		// fpuRoundExact(); 0 is +0, no cause.
		loadField(e, 0, OFF(cpu.regs.fpul), 4);
		uint8_t* zero = aCbz(e, 0, NULL);
		aScvtfDW(e, 0, 0);
		fpuRoundExact(c, n, fail, failCount);
		uint8_t* done = aB(e, NULL);
		patchHere(e, zero);
		fpStore(e, ZR, n);
		loadField(e, 0, OFF(cpu.regs.fpscr), 4);
		logicConst(e, A_AND_IMM, A_AND, 0, 0, ~(0x3Fu << SH4_FPSCR_CAUSE_SHIFT));
		storeField(e, 0, OFF(cpu.regs.fpscr), 4);
		patchHere(e, done);
		return true;
	}
	if (c->dc->leanFloat && in->id != SH4_OP_FIPR && in->id != SH4_OP_FTRV && in->id != SH4_OP_FCMPEQ && in->id != SH4_OP_FCMPGT) {
		// Balanced float, as sh4FpuOp() does it: the host's single precision, nothing else
		int const vn = HOST_FR(n), vm = HOST_FR(m);
		if (in->id == SH4_OP_FSQRT) {
			aFsqrtS(e, vn, vn);
		} else if (in->id == SH4_OP_FSRRA) {
			aFsqrtS(e, 0, vn);
			aFmovOne(e, 1);  // 1 over the square root
			aFpD(e, A_FDIV_S, vn, 1, 0);
		} else if (in->id == SH4_OP_FMAC) {
			aFpD(e, A_FMUL_S, 1, HOST_FR(0), vm);  // FR0 * FRm, then + FRn
			aFpD(e, A_FADD_S, vn, 1, vn);
		} else {
			uint32_t op = in->id == SH4_OP_FADD ? A_FADD_S : in->id == SH4_OP_FSUB ? A_FSUB_S :
				in->id == SH4_OP_FMUL ? A_FMUL_S : A_FDIV_S;
			aFpD(e, op, vn, vn, vm);
		}
		return true;
	}
	if (in->id == SH4_OP_FIPR) {
		// Balanced float, as sh4LeanFipr(): the four products, added in pairs and then the pairs
		int const vn = HOST_FR((in->opcode >> 8) & 12), vm = HOST_FR((in->opcode >> 6) & 12);
		for (int i = 0; i < 4; ++i) {
			aFpD(e, A_FMUL_S, i, vm + i, vn + i);
		}
		aFpD(e, A_FADD_S, 0, 0, 1);
		aFpD(e, A_FADD_S, 2, 2, 3);
		aFpD(e, A_FADD_S, vn + 3, 0, 2);
		return true;
	}
	if (in->id == SH4_OP_FTRV) {
		// as sh4LeanFtrv(): XMTRX's columns scaled by FVn's elements, added in turn
		int const vn = HOST_FR((in->opcode >> 8) & 12);
		aAddImmX(e, 0, R_DC, XF(0));
		aLd1x4S(e, 0, 0);
		for (int j = 0; j < 4; ++j) {
			// FMUL v5 or v4.4s, vj.4s, v(n + j).s[0]
			emit32(e, 0x4F809000u | (uint32_t) (vn + j) << 16 | (uint32_t) j << 5 | (j ? 4 : 5));
			if (j) {
				aFp4S(e, A_FADD_4S, 5, 5, 4);
			}
		}
		aFmovSS(e, vn, 5);
		for (unsigned j = 1; j < 4; ++j) {
			aDupS(e, vn + (int) j, 5, j);
		}
		return true;
	}
	if (in->id == SH4_OP_FCMPEQ || in->id == SH4_OP_FCMPGT) {
		// The host's comparison; a NaN is the helper's. FPSCR.DN's flushing of denormalized numbers only
		// matters when neither number is as large as a normal one and one of them isn't 0: the helper's too.
		int const vn = HOST_FR(n), vm = HOST_FR(m);
		emit32(e, 0x1E202000u | (uint32_t) vm << 16 | (uint32_t) vn << 5);  // FCMP sn, sm
		fail[(*failCount)++] = aBcond(e, C_VS, NULL);
		aFmovWS(e, 1, vn);
		aFmovWS(e, 2, vm);
		aDp(e, A_ORR, 1, 1, 2, S_LSL, 0);
		aLslImm(e, 1, 1, 1);
		aDpImm(e, A_SUB_IMM, 1, 1, 1);
		aLsrImm(e, 1, 1, 24);
		fail[(*failCount)++] = aCbz(e, 1, NULL);
		loadField(e, 0, OFF(cpu.regs.fpscr), 4);
		logicConst(e, A_AND_IMM, A_AND, 0, 0, ~(0x3Fu << SH4_FPSCR_CAUSE_SHIFT));
		storeField(e, 0, OFF(cpu.regs.fpscr), 4);
		aCset(e, R_T, in->id == SH4_OP_FCMPEQ ? C_EQ : C_GT);
		return true;
	}
	if (in->id == SH4_OP_FDIV) {
		// A normal number by a normal number: the quotient rounded to double and then to single is
		// rounded once to single (53 bits being at least twice 24 and 2 more), and exact if it
		// times the divisor (exact in double) is the dividend; toward zero, one less in its last
		// place if that product's magnitude is the larger. A result that isn't a normal number, a
		// zero divisor and the rest to the helper; a zero dividend as sh4ArithS() works it.
		fpLoad(e, 0, n);
		fpLoad(e, 1, m);
		aFmovSW(e, 0, 0);
		aFmovSW(e, 1, 1);
		aUbfx(e, 2, 0, 23, 8);
		aUbfx(e, 3, 1, 23, 8);
		aDpImm(e, A_SUB_IMM, 4, 3, 1);
		aDpImm(e, A_SUBS_IMM, ZR, 4, 253);
		fail[(*failCount)++] = aBcond(e, C_HI, NULL);
		aDpImm(e, A_SUB_IMM, 4, 2, 1);
		aDpImm(e, A_SUBS_IMM, ZR, 4, 253);
		uint8_t* odd = aBcond(e, C_HI, NULL);
		aFcvtDS(e, 0, 0);
		aFcvtDS(e, 1, 1);
		aFpD(e, A_FDIV_D, 2, 0, 1);
		aFcvtSD(e, 3, 2);
		aFmovWS(e, 0, 3);
		aUbfx(e, 2, 0, 23, 8);
		aDpImm(e, A_SUB_IMM, 2, 2, 1);
		aDpImm(e, A_SUBS_IMM, ZR, 2, 253);
		fail[(*failCount)++] = aBcond(e, C_HI, NULL);
		aFcvtDS(e, 3, 3);
		aFpD(e, A_FMUL_D, 3, 3, 1);
		aFmovXD(e, 2, 3);
		aFmovXD(e, 3, 0);
		aLslImmX(e, 2, 2, 1);
		aLslImmX(e, 3, 3, 1);
		aDp(e, A_SUBS | W64, ZR, 2, 3, S_LSL, 0);
		aCset(e, 2, C_HI);
		aCset(e, 3, C_NE);
		if (fpscr & SH4_FPSCR_RM) {
			aDp(e, A_SUB, 0, 0, 2, S_LSL, 0);
			aUbfx(e, 4, 0, 23, 8);
			fail[(*failCount)++] = aCbz(e, 4, NULL);
		}
		fpStore(e, 0, n);
		aDp(e, A_ORR, 4, ZR, 3, S_LSL, SH4_FPSCR_CAUSE_SHIFT);
		aDp(e, A_ORR, 4, 4, 3, S_LSL, SH4_FPSCR_FLAG_SHIFT);
		loadField(e, 0, OFF(cpu.regs.fpscr), 4);
		logicConst(e, A_AND_IMM, A_AND, 0, 0, ~(0x3Fu << SH4_FPSCR_CAUSE_SHIFT));
		aDp(e, A_ORR, 0, 0, 4, S_LSL, 0);
		storeField(e, 0, OFF(cpu.regs.fpscr), 4);
		uint8_t* done = aB(e, NULL);
		patchHere(e, odd);
		aLslImm(e, 4, 0, 1);
		fail[(*failCount)++] = aCbnz(e, 4, NULL);
		aFpD(e, A_FDIV_S, 0, 0, 1);
		aFmovWS(e, 0, 0);
		fpStore(e, 0, n);
		loadField(e, 0, OFF(cpu.regs.fpscr), 4);
		logicConst(e, A_AND_IMM, A_AND, 0, 0, ~(0x3Fu << SH4_FPSCR_CAUSE_SHIFT));
		storeField(e, 0, OFF(cpu.regs.fpscr), 4);
		patchHere(e, done);
		return true;
	}
	if (in->id == SH4_OP_FMAC) {
		// FR0 times FRm plus FRn, rounded once (sh4Fmac()), with FR0 and FRm normal numbers and FRn
		// one or a zero: the product is exact in double, and when the error of the sum (by Knuth's
		// two-sum) is zero the double sum is exact, so fpuRoundExact() rounds it once. Anything else
		// (an inexact double sum included) to the helper.
		fpLoad(e, 0, 0);
		fpLoad(e, 1, m);
		fpLoad(e, 2, n);
		for (int i = 0; i < 2; ++i) {
			aUbfx(e, 3, i, 23, 8);
			aDpImm(e, A_SUB_IMM, 3, 3, 1);
			aDpImm(e, A_SUBS_IMM, ZR, 3, 253);
			fail[(*failCount)++] = aBcond(e, C_HI, NULL);
		}
		aLslImm(e, 3, 2, 1);
		uint8_t* zero = aCbz(e, 3, NULL);
		aUbfx(e, 3, 2, 23, 8);
		aDpImm(e, A_SUB_IMM, 3, 3, 1);
		aDpImm(e, A_SUBS_IMM, ZR, 3, 253);
		fail[(*failCount)++] = aBcond(e, C_HI, NULL);
		patchHere(e, zero);
		for (int i = 0; i < 3; ++i) {
			aFmovSW(e, i, i);
			aFcvtDS(e, i, i);
		}
		aFpD(e, A_FMUL_D, 5, 0, 1);  // p
		aFpD(e, A_FADD_D, 0, 5, 2);  // s = p + c
		aFpD(e, A_FSUB_D, 3, 0, 5);  // b' = s - p
		aFpD(e, A_FSUB_D, 4, 0, 3);  // s - b'
		aFpD(e, A_FSUB_D, 4, 5, 4);  // p - (s - b')
		aFpD(e, A_FSUB_D, 3, 2, 3);  // c - b'
		aFpD(e, A_FADD_D, 4, 4, 3);  // the error
		aFmovXD(e, 3, 4);
		aLslImmX(e, 3, 3, 1);
		fail[(*failCount)++] = aCbnzX(e, 3, NULL);
		fpuRoundExact(c, n, fail, failCount);
		return true;
	}
	fpLoad(e, 0, n);
	fpLoad(e, 1, m);
	if (in->id == SH4_OP_FSUB) {
		logicConst(e, A_EOR_IMM, A_EOR, 1, 1, 0x80000000);
	}
	aFmovSW(e, 0, 0);
	aFmovSW(e, 1, 1);
	aUbfx(e, 2, 0, 23, 8);
	aUbfx(e, 3, 1, 23, 8);
	uint8_t* odd[2];
	for (int i = 0; i < 2; ++i) {
		aDpImm(e, A_SUB_IMM, 4, 2 + i, 1);
		aDpImm(e, A_SUBS_IMM, ZR, 4, 253);
		odd[i] = aBcond(e, C_HI, NULL);  // not a normal number: a zero below, or the helper
	}
	if (in->id != SH4_OP_FMUL) {
		aDp(e, A_SUB, 4, 2, 3, S_LSL, 0);
		aDpImm(e, A_ADD_IMM, 4, 4, 29);
		aDpImm(e, A_SUBS_IMM, ZR, 4, 58);
		fail[(*failCount)++] = aBcond(e, C_HI, NULL);
	}
	aFcvtDS(e, 0, 0);
	aFcvtDS(e, 1, 1);
	aFpD(e, in->id == SH4_OP_FMUL ? A_FMUL_D : A_FADD_D, 0, 0, 1);  // FSUB's FRm was negated above
	fpuRoundExact(c, n, fail, failCount);
	uint8_t* done = aB(e, NULL);
	// A zero with a zero or a normal number, as sh4ArithS() works it: the host's single precision
	// (exact), no cause. Anything else (a denormalized number, an infinity, a NaN) to the helper.
	patchHere(e, odd[0]);
	patchHere(e, odd[1]);
	for (int i = 0; i < 2; ++i) {
		aLslImm(e, 4, i, 1);
		uint8_t* zero = aCbz(e, 4, NULL);
		aDpImm(e, A_SUB_IMM, 4, 2 + i, 1);
		aDpImm(e, A_SUBS_IMM, ZR, 4, 253);
		fail[(*failCount)++] = aBcond(e, C_HI, NULL);
		patchHere(e, zero);
	}
	aFpD(e, in->id == SH4_OP_FMUL ? A_FMUL_S : A_FADD_S, 0, 0, 1);  // (FSUB's FRm negated above)
	aFmovWS(e, 0, 0);
	fpStore(e, 0, n);
	loadField(e, 0, OFF(cpu.regs.fpscr), 4);
	logicConst(e, A_AND_IMM, A_AND, 0, 0, ~(0x3Fu << SH4_FPSCR_CAUSE_SHIFT));
	storeField(e, 0, OFF(cpu.regs.fpscr), 4);
	patchHere(e, done);
	return true;
}

// An FPU instruction's other way, for the cold code (FpuSlow): the sites jumping to it and the cycles
// it adds first (what it takes off again is known once the instruction is compiled).
static void fpuSlowWay(struct Compiler* c, const struct Inst* in, const void* helper, uint8_t* const* sites, int siteCount, int add) {
	struct FpuSlow* s = &c->fpuSlow[c->fpuSlowCount++];
	s->in = in;
	s->helper = helper;
	s->siteCount = siteCount;
	for (int i = 0; i < siteCount; ++i) {
		s->sites[i] = sites[i];
	}
	s->add = add;
	s->take = 0;
	s->resume = NULL;
	s->leave = false;
}

// The FPU instructions compiled (I_FPU). Their clocks are pending like any instruction's; the other
// ways (the exact CPU's when SR.FD is set or a pair is misaligned, a helper's when the arithmetic
// can't be done here, a store queue sent) are in the cold code, and add the cycles themselves. Without
// the fast map an access calls the memory routine inline, so the cycles, the instruction's too, are
// added before it as they always were.
static void emitFpu(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	uint8_t* slow[3] = { NULL };
	uint8_t* send = NULL;
	uint8_t* late[1] = { NULL };
	int slowCount = 0, lateCount = 0, lateAdd = 0;
	bool const fast = usesFast(c);
	clobberFlags(c);
	if (!fast) {
		flushPending(c);
	}
	int const before = c->pending;
	int const firstSlow = c->fpuSlowCount;
	if (in->id == SH4_OP_PREF) {
		// Only a store queue's address does anything (the operand cache isn't a cache here)
		aLsrImm(e, 16, hostReg[in->n], 26);
		aDpImm(e, A_SUBS_IMM, ZR, 16, 0x38);
		send = aBcond(e, C_EQ, NULL);
	} else if (!c->fdClear) {
		loadField(e, 16, OFF(cpu.regs.sr), 4);
		aLogicImm(e, A_ANDS_IMM, ZR, 16, SH4_SR_FD);
		slow[slowCount++] = aBcond(e, C_NE, NULL);
		c->fdClear = true;
	}
	pendAdd(c, (int) in->clocks);
	if (!fast) {
		flushPending(c);
	}
	// What compiled code has yet to add of the clocks up to the end of the instruction (all of them
	// pending, or none, flushed): a way out after this point adds that, less the instruction's own
	// where the exact CPU counts them.
	int const post = c->pending;
	int n = in->n, m = in->m;
	uint8_t* done[4] = { NULL };
	int doneCount = 0;
	switch (in->id) {
	case SH4_OP_PREF:
		break;
	case SH4_OP_FLDI0:
	case SH4_OP_FLDI1:
		if (in->id == SH4_OP_FLDI1) {
			aFmovOne(e, HOST_FR(n));
		} else {
			aFmovSW(e, HOST_FR(n), ZR);
		}
		break;
	case SH4_OP_FLDS:
		aStrS(e, HOST_FR(n), R_DC, OFF(cpu.regs.fpul));
		break;
	case SH4_OP_FSTS:
		aLdrS(e, HOST_FR(n), R_DC, OFF(cpu.regs.fpul));
		break;
	case SH4_OP_LDSFPUL:
		storeField(e, hostReg[n], OFF(cpu.regs.fpul), 4);
		break;
	case SH4_OP_STSFPUL:
		loadField(e, hostReg[n], OFF(cpu.regs.fpul), 4);
		break;
	case SH4_OP_FRCHG:
		// the banks swapped, FR flipped
		for (int i = 0; i < 16; i += 2) {
			loadField(e, 0, XF(i), 8);
			fpLoadPair(e, 0, i);
			aFmovXD(e, 1, 0);
			storeField(e, 1, XF(i), 8);
			aFmovDX(e, 1, 0);
			fpStorePair(e, 1, i);
		}
		loadField(e, 16, OFF(cpu.regs.fpscr), 4);
		aLogicImm(e, A_EOR_IMM, 16, 16, SH4_FPSCR_FR);
		storeField(e, 16, OFF(cpu.regs.fpscr), 4);
		break;
	case SH4_OP_FSCHG:
		c->szChecked = false;
		loadField(e, 16, OFF(cpu.regs.fpscr), 4);
		aLogicImm(e, A_EOR_IMM, 16, 16, SH4_FPSCR_SZ);
		storeField(e, 16, OFF(cpu.regs.fpscr), 4);
		break;
	case SH4_OP_FMOV:
	case SH4_OP_FMOVLD:
	case SH4_OP_FMOVLD0:
	case SH4_OP_FMOVLDP:
	case SH4_OP_FMOVST:
	case SH4_OP_FMOVSTM:
	case SH4_OP_FMOVST0: {
		// FMOV, by FPSCR.SZ: one register or a pair. Where SZ is known, only that way is compiled,
		// SZ checked once from the last way it could change on: when it differs, the exact CPU runs
		// the instruction and the block is left after it. (Not in a delay slot, which goes on at the
		// branch's target, nor in a careful copy, entered at any instruction.)
		uint8_t* pair = NULL;
		int const at = (int) (in - c->insts);
		bool const set = c->szSet[at];
		bool known = c->szKnown[at] && !in->slot && !c->careful;
		if (known) {
			if (!c->szChecked) {
				loadField(e, 16, OFF(cpu.regs.fpscr), 4);
				aLogicImm(e, A_ANDS_IMM, ZR, 16, SH4_FPSCR_SZ);
				uint8_t* other = aBcond(e, set ? C_EQ : C_NE, NULL);
				fpuSlowWay(c, in, NULL, &other, 1, post - (int) in->clocks);
				c->fpuSlow[c->fpuSlowCount - 1].leave = true;
				c->szChecked = true;
			}
			if (set) {
				goto pairs;
			}
		} else {
			loadField(e, 16, OFF(cpu.regs.fpscr), 4);
			pair = aTbnz(e, 16, 20, NULL);
		}
		if (in->id == SH4_OP_FMOV) {
			aFmovSS(e, HOST_FR(n), HOST_FR(m));
		} else {
			int const from = fast ? fpuBase(in) : 0;
			if (!from) {
				fpuAddress(c, in, 4);
			}
			if (fast) {
				emitFastFpu(c, in, in->load ? n : m, false, fpuAligned(c, in, 4, known), from);
			} else {
				fpuAccess(c, in, in->load ? n : m, 0);
				fpuWriteBack(c, in, 4);
			}
		}
		if (known) {
			break;
		}
		done[doneCount++] = aB(e, NULL);
		patchHere(e, pair);
	pairs:
		if (in->id == SH4_OP_FMOV) {
			fpLoadPair(e, 0, pairReg(m));
			fpStorePair(e, 0, pairReg(n));
		} else if (c->mmu) {
			// (with MMUCR.AT set, the exact CPU's: it makes one UTLB search for the pair, which two
			// accesses here would count twice)
			lateAdd = post - (int) in->clocks;
			late[lateCount++] = aB(e, NULL);
		} else {
			// a pair is two longwords, the even register's first; an address that isn't a multiple
			// of 8 is the exact CPU's address error
			int const from = fast ? fpuBase(in) : 0;
			if (!from) {
				fpuAddress(c, in, 8);
			}
			if (!fpuAligned(c, in, 8, known)) {
				aLogicImm(e, A_ANDS_IMM, ZR, from, 7);
				lateAdd = post - (int) in->clocks;
				late[lateCount++] = aBcond(e, C_NE, NULL);
			}
			int const reg = pairReg(in->load ? n : m);
			if (fast) {
				emitFastFpu(c, in, reg, true, true, from);
			} else {
				fpuAccess(c, in, reg, 0);
				fpuAddress(c, in, 8);
				fpuAccess(c, in, reg + 1, 4);
				fpuWriteBack(c, in, 8);
			}
		}
		break;
	}
	default: {  // the arithmetic, compiled or by its own helper
		uint8_t* fail[12];
		int failCount = 0;
		if (fpuNative(c, in, fail, &failCount)) {
			if (failCount) {
				// in a delay slot an exception needs the exact CPU's handling, which counts the clocks
				fpuSlowWay(c, in, in->slot ? NULL : dcJitFpuHelper(in->id), fail, failCount, in->slot ? post - (int) in->clocks : post);
			}
			break;
		}
		if (in->slot) {
			if (fast) {
				c->pending = before;
			} else {
				aAddImm(e, R_CYC, R_CYC, -(int32_t) in->clocks, 17);
			}
			emitExecute(c, in);
			break;
		}
		spill(c);
		aMovImm(e, 1, in->opcode);
		aMovImm(e, 2, in->address);
		callHelper(c, dcJitFpuHelper(in->id));
		aDpImm(e, A_ADDS_IMM, ZR, 0, 1);
		uint8_t* on = aBcond(e, C_EQ, NULL);
		aB(e, c->jit->dispatchKey);
		patchHere(e, on);
		break;
	}
	}
	if (send) {
		// a store queue sent, by its own helper (its branch is before the clocks were added)
		fpuSlowWay(c, in, jitHelperPref, &send, 1, before + (int) in->clocks);
	}
	if (slowCount) {
		fpuSlowWay(c, in, NULL, slow, slowCount, before);
	}
	// (a way out after the instruction's clocks were counted, flushed or still pending: the exact CPU
	// counts them again, so they come off first)
	if (lateCount) {
		fpuSlowWay(c, in, NULL, late, lateCount, lateAdd);
	}
	for (int i = 0; i < doneCount; ++i) {
		patchHere(e, done[i]);
	}
	// Each way has counted all the cycles up to the end of the instruction; compiled code has still
	// to add what is pending.
	for (int i = firstSlow; i < c->fpuSlowCount; ++i) {
		c->fpuSlow[i].resume = e->p;
		c->fpuSlow[i].take = c->pending;
	}
}

// An FpuSlow, in the cold code (nothing pending, T in w21)
static void emitFpuSlow(struct Compiler* c, const struct FpuSlow* s) {
	struct Emitter* e = &c->e;
	const struct Inst* in = s->in;
	for (int i = 0; i < s->siteCount; ++i) {
		patchHere(e, s->sites[i]);
	}
	if (s->add) {
		aAddImm(e, R_CYC, R_CYC, s->add, 17);
	}
	uint8_t* sent = NULL;
	if (s->helper == (const void*) jitHelperPref && !c->mmu && !c->block->user) {
		aMov(e, 0, hostReg[in->n]);
		aBl(e, c->jit->sendRoutine);
		sent = aCbnz(e, 0, NULL);
	}
	spill(c);
	if (s->helper) {
		// (the store queue's helper takes a delay slot's as the exact CPU does)
		aMovImm(e, 1, in->opcode);
		aMovImm(e, 2, in->address | (s->helper == (const void*) jitHelperPref ? in->slot : 0));
		callHelper(c, s->helper);
	} else {
		aMovImm(e, 1, in->opcode | (uint32_t) in->id << 16);
		aMovImm(e, 2, in->address | in->slot);
		callHelper(c, jitHelperExecute);
	}
	aDpImm(e, A_ADDS_IMM, ZR, 0, 1);
	uint8_t* on = aBcond(e, C_EQ, NULL);
	aB(e, c->jit->dispatchKey);
	patchHere(e, on);
	if (s->leave) {
		// all the cycles to the end of the instruction counted: on at the next one, events first
		aMovImm(e, 0, blockKey(in->address + 2, c->block->user));
		aB(e, c->jit->dispatchKey);
		return;
	}
	if (fpuStatic(c, in)) {
		emitCheckAfter(c, in, 0);
	}
	if (sent) {
		patchHere(e, sent);
	}
	if (s->take) {
		aAddImm(e, R_CYC, R_CYC, -s->take, 17);
	}
	aB(e, s->resume);
}

// An instruction left to the exact CPU: it runs it, and any after it that compiled code can't, and
// compiled code goes on where it got to.
static void emitStepExit(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	spill(c);
	aMovImm(e, 1, in->address);
	callHelper(c, jitHelperStepOne);
	aDpImm(e, A_ADDS_IMM, ZR, 0, 1);
	uint8_t* leave = aBcond(e, C_EQ, NULL);
	aB(e, c->jit->dispatchKey);
	patchHere(e, leave);
	storeFieldImm(e, OFF(exitReason), EXIT_EXACT, 4);
	aB(e, c->jit->exitRoutine);
}

// An instruction that writes SR, run by the exact CPU. Compiled code continues after it, in the mode
// it leaves, unless the exact CPU has to take over.
static void emitSystem(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	spill(c);
	aMovImm(e, 1, in->opcode);
	aMovImm(e, 2, in->address);
	callHelper(c, jitHelperSystem);
	aMovImm(e, 16, JIT_EXACT);
	aDp(e, A_SUBS, ZR, 0, 16, S_LSL, 0);
	uint8_t* exact = aBcond(e, C_EQ, NULL);
	aB(e, c->jit->dispatchKey);
	patchHere(e, exact);
	storeFieldImm(e, OFF(exitReason), EXIT_EXACT, 4);
	aB(e, c->jit->exitRoutine);
}

// A delayed branch's slot, which the exact CPU runs as part of its branch: compiled inline, or run by
// sh4Execute(), which counts its clocks.
static void emitSlot(struct Compiler* c, int index) {
	const struct Inst* slot = &c->insts[index];
	if (slot->kind == I_EXEC) {
		emitExecute(c, slot);
		return;
	}
	if (slot->kind == I_FPU) {
		emitFpu(c, slot);  // which counts its own clocks
		return;
	}
	pendAdd(c, slot->clocks);
	if (slot->kind == I_MEM) {
		emitMem(c, slot);
	} else {
		emitAlu(c, slot, index);
	}
}

// Whether a slot may change T, which its BT/S or BF/S read before it.
static bool slotWritesT(const struct Inst* slot) {
	return slot->kind == I_EXEC || slot->id == SH4_OP_FCMPEQ || slot->id == SH4_OP_FCMPGT || flagWrites(slot);
}

// Sets PR to the return address, for BSR, BSRF and JSR before their slot; what it was is kept for a slot
// that can take an exception (slotFailed()).
// (It also asks for the lookup table's entry the return will need: the table is large and the entries in use
// far apart, so that the return would wait for memory.)
static void emitSetPr(struct Compiler* c, const struct Inst* in, const struct Inst* slot) {
	struct Emitter* e = &c->e;
	if (slot->kind != I_ALU) {
		loadField(e, 16, OFF(cpu.regs.pr), 4);
		storeField(e, 16, OFF(jitPr), 4);
	}
	storeFieldImm(e, OFF(cpu.regs.pr), in->address + 4, 4);
	loadField(e, 1, OFF(lookup), 8);
	aMovImm(e, 16, lookupHash(blockKey(in->address + 4, c->block->user)) * (uint32_t) sizeof(struct LookupEntry));
	emit32(e, 0xF8A04800 | (16 << 16) | (1 << 5));  // prfm pldl1keep, [x1, w16, uxtw]
}

static void emitIndirect(struct Compiler* c, bool user);
static bool expectedTarget(const struct Compiler* c, int index, int reg, uint32_t* pc);

// Whether a slot's compiled code can't change PR.
static bool slotKeepsPr(const struct Inst* slot) {
	return (slot->kind == I_ALU || slot->kind == I_MEM || slot->kind == I_FPU) && slot->id != SH4_OP_LDSPR && slot->id != SH4_OP_LDSMPR;
}

static bool slotKeepsReg(const struct Compiler* c, const struct Inst* slot, int reg);

// The branches: a known target is a linked jump, a register's goes through the lookup. A delayed
// branch reads what it needs first, then runs its slot, then goes; BSR, BSRF and JSR set PR before
// the slot, keeping what it was for an exception there to put back.
static void emitBranch(struct Compiler* c, const struct Inst* in, int index) {
	struct Emitter* e = &c->e;
	bool user = c->block->user;
	uint32_t next = in->address + (in->delayed ? 4 : 2);
	switch (in->id) {
	case SH4_OP_BT:
	case SH4_OP_BF: {
		flushPending(c);
		uint8_t* taken = emitTJump(c, in->id == SH4_OP_BT);
		emitIdleMark(c, next);
		emitLinkTo(c, next);
		patchHere(e, taken);
		// A branch taken costs a cycle more.
		aDpImm(e, A_ADD_IMM, R_CYC, R_CYC, 1);
		emitIdleMark(c, in->target);
		emitLinkTo(c, in->target);
		return;
	}
	case SH4_OP_BTS:
	case SH4_OP_BFS: {
		const struct Inst* slot = &c->insts[index + 1];
		bool kept = slotWritesT(slot);
		clobberFlags(c);
		if (kept) {
			storeField(e, R_T, OFF(jitT), 4);
		}
		emitSlot(c, index + 1);
		clobberFlags(c);
		flushPending(c);
		uint8_t* taken;
		bool ifT = in->id == SH4_OP_BTS;
		if (kept) {
			loadField(e, 16, OFF(jitT), 4);
			taken = ifT ? aCbnz(e, 16, NULL) : aCbz(e, 16, NULL);
		} else {
			taken = emitTJump(c, ifT);
		}
		emitIdleMark(c, next);
		emitLinkTo(c, next);
		patchHere(e, taken);
		emitIdleMark(c, in->target);
		emitLinkTo(c, in->target);
		return;
	}
	case SH4_OP_BRA:
	case SH4_OP_BSR:
		if (in->id == SH4_OP_BSR) {
			emitSetPr(c, in, &c->insts[index + 1]);
		}
		emitSlot(c, index + 1);
		clobberFlags(c);
		flushPending(c);
		emitIdleMark(c, in->target);
		emitLinkTo(c, in->target);
		return;
	default: {
		// BRAF, BSRF, JMP, JSR, RTS. The target is read after the slot where that leaves it as it is, and
		// otherwise kept from before.
		const struct Inst* slot = &c->insts[index + 1];
		bool const relative = in->id == SH4_OP_BRAF || in->id == SH4_OP_BSRF;
		bool const after = in->id == SH4_OP_RTS ? slotKeepsPr(slot) : !relative && slotKeepsReg(c, slot, in->n);
		if (!after) {
			if (relative) {
				aAddImm(e, 16, hostReg[in->n], (int32_t) (in->address + 4), 17);
			} else if (in->id == SH4_OP_RTS) {
				loadField(e, 16, OFF(cpu.regs.pr), 4);
			} else {
				aMov(e, 16, hostReg[in->n]);
			}
			storeField(e, 16, OFF(jitTarget), 4);
		}
		if (in->id == SH4_OP_BSRF || in->id == SH4_OP_JSR) {
			emitSetPr(c, in, slot);
		}
		emitSlot(c, index + 1);
		clobberFlags(c);
		flushPending(c);
		if (!after) {
			loadField(e, 0, OFF(jitTarget), 4);
		} else if (in->id == SH4_OP_RTS) {
			loadField(e, 0, OFF(cpu.regs.pr), 4);
		} else {
			aMov(e, 0, hostReg[in->n]);
		}
		uint32_t expected;
		if ((in->id == SH4_OP_JSR || in->id == SH4_OP_JMP) && expectedTarget(c, index, in->n, &expected)) {
			aMovImm(e, 1, expected);
			aDp(e, A_SUBS, ZR, 0, 1, S_LSL, 0);
			uint8_t* other = aBcond(e, C_NE, NULL);
			emitLinkTo(c, expected);
			patchHere(e, other);
		}
		emitIndirect(c, user);
		return;
	}
	}
}

// Emits one instruction's code, by kind, with its clocks counted before it as the exact CPU counts
// them; those the exact CPU runs count their own.
static void emitOne(struct Compiler* c, const struct Inst* in, int index) {
	switch (in->kind) {
	case I_STEP:
		emitStepExit(c, in);
		return;
	case I_SYSTEM:
		emitSystem(c, in);
		return;
	case I_EXEC:
		emitExecute(c, in);
		return;
	case I_FPU:
		emitFpu(c, in);
		return;
	default:
		break;
	}
	pendAdd(c, in->clocks);
	switch (in->kind) {
	case I_ALU:
		emitAlu(c, in, index);
		break;
	case I_MEM:
		emitMem(c, in);
		break;
	case I_BRANCH:
		emitBranch(c, in, index);
		break;
	default:
		break;
	}
}

// The one of R0-R15 an instruction changes, or NO_REG; ANY_REG for one that changes more or moves its
// address register (stepOf()), or isn't listed.
enum { NO_REG = -1, ANY_REG = -2 };

static int writtenReg(const struct Inst* in) {
	switch (in->id) {
	case SH4_OP_CMPEQ: case SH4_OP_CMPHS: case SH4_OP_CMPGE: case SH4_OP_CMPHI: case SH4_OP_CMPGT: case SH4_OP_CMPPZ:
	case SH4_OP_CMPPL: case SH4_OP_CMPIM: case SH4_OP_CMPSTR: case SH4_OP_TST: case SH4_OP_TSTI: case SH4_OP_NOP:
	case SH4_OP_CLRT: case SH4_OP_SETT: case SH4_OP_DIV0S: case SH4_OP_DIV0U: case SH4_OP_MULL: case SH4_OP_MULSW:
	case SH4_OP_MULUW: case SH4_OP_DMULS: case SH4_OP_DMULU: case SH4_OP_LDSMACH: case SH4_OP_LDSMACL: case SH4_OP_LDSPR:
	case SH4_OP_LDSFPUL: case SH4_OP_MOVBS: case SH4_OP_MOVWS: case SH4_OP_MOVLS: case SH4_OP_MOVCAL: case SH4_OP_MOVBS4:
	case SH4_OP_MOVWS4: case SH4_OP_MOVLS4: case SH4_OP_MOVBS0: case SH4_OP_MOVWS0: case SH4_OP_MOVLS0: case SH4_OP_MOVBSG:
	case SH4_OP_MOVWSG: case SH4_OP_MOVLSG: case SH4_OP_PREF: case SH4_OP_FABS: case SH4_OP_FNEG: case SH4_OP_FADD:
	case SH4_OP_FSUB: case SH4_OP_FMUL: case SH4_OP_FDIV: case SH4_OP_FCMPEQ: case SH4_OP_FCMPGT: case SH4_OP_FMAC:
	case SH4_OP_FSQRT: case SH4_OP_FLOAT: case SH4_OP_FTRC: case SH4_OP_FCNVSD: case SH4_OP_FCNVDS: case SH4_OP_FIPR:
	case SH4_OP_FTRV: case SH4_OP_FSCA: case SH4_OP_FSRRA: case SH4_OP_FLDI0: case SH4_OP_FLDI1: case SH4_OP_FLDS:
	case SH4_OP_FSTS: case SH4_OP_FSCHG: case SH4_OP_FRCHG: case SH4_OP_FMOV: case SH4_OP_FMOVLD: case SH4_OP_FMOVLD0:
	case SH4_OP_FMOVST: case SH4_OP_FMOVST0:
		return NO_REG;
	case SH4_OP_MOV: case SH4_OP_MOVI: case SH4_OP_ADD: case SH4_OP_ADDI: case SH4_OP_ADDC: case SH4_OP_ADDV:
	case SH4_OP_SUB: case SH4_OP_SUBC: case SH4_OP_SUBV: case SH4_OP_NEG: case SH4_OP_NEGC: case SH4_OP_NOT:
	case SH4_OP_AND: case SH4_OP_OR: case SH4_OP_XOR: case SH4_OP_DT: case SH4_OP_DIV1: case SH4_OP_MOVT:
	case SH4_OP_SHLL: case SH4_OP_SHLR: case SH4_OP_SHAL: case SH4_OP_SHAR: case SH4_OP_SHAD: case SH4_OP_SHLD:
	case SH4_OP_SHLL2: case SH4_OP_SHLL8: case SH4_OP_SHLL16: case SH4_OP_SHLR2: case SH4_OP_SHLR8: case SH4_OP_SHLR16:
	case SH4_OP_ROTL: case SH4_OP_ROTR: case SH4_OP_ROTCL: case SH4_OP_ROTCR: case SH4_OP_EXTUB: case SH4_OP_EXTUW:
	case SH4_OP_EXTSB: case SH4_OP_EXTSW: case SH4_OP_SWAPB: case SH4_OP_SWAPW: case SH4_OP_XTRCT: case SH4_OP_STSMACH:
	case SH4_OP_STSMACL: case SH4_OP_STSPR: case SH4_OP_STSFPUL: case SH4_OP_MOVBL: case SH4_OP_MOVWL: case SH4_OP_MOVLL:
	case SH4_OP_MOVLL4: case SH4_OP_MOVBL0: case SH4_OP_MOVWL0: case SH4_OP_MOVLL0: case SH4_OP_MOVWPC: case SH4_OP_MOVLPC:
		return in->n;
	case SH4_OP_MOVA: case SH4_OP_ANDI: case SH4_OP_ORI: case SH4_OP_XORI: case SH4_OP_MOVBL4: case SH4_OP_MOVWL4:
	case SH4_OP_MOVBLG: case SH4_OP_MOVWLG: case SH4_OP_MOVLLG:
		return 0;
	default:
		return ANY_REG;
	}
}

// For an instruction that moves its address register: that register, and by how much; or NO_REG. (An
// FMOV moves it by 4 or 8, by FPSCR.SZ: 0 when that isn't known.)
static int stepOf(const struct Compiler* c, const struct Inst* in, int32_t* by) {
	int const at = (int) (in - c->insts);
	int const move = c->szKnown[at] ? c->szSet[at] ? 8 : 4 : 0;
	switch (in->id) {
	case SH4_OP_MOVBP: case SH4_OP_MOVWP: case SH4_OP_MOVLP:
		*by = in->size;
		return in->m;
	case SH4_OP_MOVBM: case SH4_OP_MOVWM: case SH4_OP_MOVLM:
		*by = -(int32_t) in->size;
		return in->n;
	case SH4_OP_STCMGBR: case SH4_OP_STSMMACH: case SH4_OP_STSMMACL: case SH4_OP_STSMPR:
		*by = -4;
		return in->n;
	case SH4_OP_LDCMGBR: case SH4_OP_LDSMMACH: case SH4_OP_LDSMMACL: case SH4_OP_LDSMPR:
		*by = 4;
		return in->n;
	case SH4_OP_FMOVLDP:
		*by = move;
		return in->m;
	case SH4_OP_FMOVSTM:
		*by = -move;
		return in->n;
	default:
		return NO_REG;
	}
}

// Whether an address register's load goes to a register too (MOV.x @Rm+,Rn), which may be the same one.
static bool loadsToo(const struct Inst* in) {
	return in->id == SH4_OP_MOVBP || in->id == SH4_OP_MOVWP || in->id == SH4_OP_MOVLP;
}

// Whether a slot's compiled code can't change one of R0-R15.
static bool slotKeepsReg(const struct Compiler* c, const struct Inst* slot, int reg) {
	if (slot->kind != I_ALU && slot->kind != I_MEM && slot->kind != I_FPU) {
		return false;
	}
	int32_t by;
	int const step = stepOf(c, slot, &by);
	if (step != NO_REG) {
		return step != reg && !(loadsToo(slot) && slot->n == reg);
	}
	int const written = writtenReg(slot);
	return written != ANY_REG && written != reg;
}

// The address JMP or JSR at index most likely goes to: its register was loaded with a constant from beside
// the code, which holds this now. (The game may change it, so the jump checks.)
static bool expectedTarget(const struct Compiler* c, int index, int reg, uint32_t* pc) {
	for (int i = index - 1; i >= 0 && !c->careful; --i) {
		const struct Inst* in = &c->insts[i];
		int32_t offset;
		if (in->id == SH4_OP_MOVLPC && in->n == reg) {
			if (!jitPlainRead(c->dc, in->target, 4, &offset)) {
				return false;
			}
			memcpy(pc, (const uint8_t*) c->dc + offset, 4);
			return !(*pc & 1) && !(c->block->user && *pc >= 0x80000000);
		}
		if (!slotKeepsReg(c, in, reg)) {
			return false;
		}
	}
	return false;
}

// What an instruction leaves R0-R15 known to be multiples of (Compiler.align), after any access it
// made has noted its base. One not listed may change any of them as far as this knows.
static void alignAfter(struct Compiler* c, const struct Inst* in) {
	uint8_t* al = c->align;
	int n = in->n, m = in->m;
	int32_t by;
	int const base = stepOf(c, in, &by);
	if (base != NO_REG) {
		// (an unknown move is by 4 or 8)
		uint8_t const lg = by ? (uint8_t) __builtin_ctz((uint32_t) by) : 2;
		al[base] = al[base] < lg ? al[base] : lg;
		if (loadsToo(in)) {
			al[n] = 0;
		}
		return;
	}
	if (in->id == SH4_OP_MOV) {
		al[n] = al[m];
	} else if (in->id == SH4_OP_ADD || in->id == SH4_OP_SUB) {
		al[n] = al[n] < al[m] ? al[n] : al[m];
	} else if (in->id == SH4_OP_ADDI) {
		uint8_t k = in->imm ? (uint8_t) __builtin_ctz((uint32_t) in->imm) : 3;
		al[n] = al[n] < k ? al[n] : k;
	} else {
		int const reg = writtenReg(in);
		if (reg == ANY_REG) {
			memset(al, 0, sizeof(c->align));
		} else if (reg != NO_REG) {
			al[reg] = 0;
		}
	}
}

// The word of RAM an address is in, for the map of what compiled code came from.
static void codeMapIndex(struct Compiler* c, int rd, int rn) {
	aUbfx(&c->e, rd, rn, 2, (unsigned) __builtin_popcount(c->dc->ramMask) - 2);
}

// A store of whole words through the fast map at a register and an offset, as emitMem() and
// emitFastFpu() compile it: its size, or 0.
static int storeOf(const struct Compiler* c, int index, int* base, int32_t* offset) {
	const struct Inst* in = &c->insts[index];
	int const move = c->szKnown[index] ? c->szSet[index] ? 8 : 4 : 0;
	*base = in->n;
	*offset = 0;
	switch (in->id) {
	case SH4_OP_MOVLS:
		return 4;
	case SH4_OP_MOVLS4:
		*offset = in->imm;
		return 4;
	case SH4_OP_MOVLM:
	case SH4_OP_STCMGBR:
	case SH4_OP_STSMMACH:
	case SH4_OP_STSMMACL:
	case SH4_OP_STSMPR:
		*offset = -4;
		return 4;
	case SH4_OP_FMOVST:
		return move;
	case SH4_OP_FMOVSTM:
		*offset = -move;
		return move;
	default:
		return 0;
	}
}

// At a store: when more follow in a straight line off the same register, moved only by known amounts,
// one check for all their words (up to 8), which they then leave out. Only compiling marks words, and
// nothing in a block compiles. A misaligned store still finds that out itself, and the memory routine
// checks its words. Where one of the words has code, the careful copy goes on, which checks each store.
static void emitRunCheck(struct Compiler* c, int index) {
	struct Emitter* e = &c->e;
	int reg, base, stores = 0, last = index;
	int32_t offset, moved = 0, low = 0, high = 0;
	if (c->careful || c->covered[index] || !usesFast(c) || !storeOf(c, index, &reg, &offset) || expectsQueue(c, &c->insts[index])) {
		return;
	}
	for (int i = index; i < c->count; ++i) {
		const struct Inst* in = &c->insts[i];
		if (in->slot || in->delayed || (in->kind != I_ALU && in->kind != I_MEM && in->kind != I_FPU)) {
			break;
		}
		int const size = storeOf(c, i, &base, &offset);
		if (size && base == reg) {
			offset += moved;
			int32_t const from = stores && low < offset ? low : offset;
			int32_t const to = stores && high > offset + size ? high : offset + size;
			if ((offset & 3) || to - from > 32) {
				break;
			}
			low = from;
			high = to;
			last = i;
			++stores;
		}
		int32_t by;
		int const step = stepOf(c, in, &by);
		if (step != NO_REG) {
			if ((step == reg && !by) || (loadsToo(in) && in->n == reg)) {
				break;
			}
			moved += step == reg ? by : 0;
		} else if (in->id == SH4_OP_ADDI) {
			moved += in->n == reg ? in->imm : 0;
		} else {
			int const written = writtenReg(in);
			if (written == ANY_REG || written == reg) {
				break;
			}
		}
	}
	if (stores < 2) {
		return;
	}
	for (int i = index; i <= last; ++i) {
		if (storeOf(c, i, &base, &offset) && base == reg) {
			c->covered[i] = true;
		}
	}
	clobberFlags(c);
	if (!pendingScalar(c)) {
		flushPending(c);
	}
	int const words = (high - low) / 4;
	aAddImm(e, 0, hostReg[reg], low, 16);
	codeMapIndex(c, 2, 0);
	loadField(e, 3, OFF(jitCodeMap), 8);
	aLdst(e, words > 4 ? L_LDRX : words > 2 ? L_LDR : L_LDRH, 2, 3, 2, L_UXTW);
	struct Stub* stub = &c->stubs[c->stubCount++];
	*stub = (struct Stub) { .site = aCbnzX(e, 2, NULL), .pc = c->insts[index].address, .pending = c->pending, .index = index, .run = true };
	stub->resume = e->p;
}

// Emits one instruction with what surrounds it: the entry point a careful copy needs before it, the
// check, and the cycle counting after it. A delay slot goes with its branch.
static void emitInst(struct Compiler* c, int index) {
	const struct Inst* in = &c->insts[index];
	if (in->slot || index < c->skipUntil) {
		return;
	}
	c->cur = index;
	if (index == 0 || c->careful) {
		c->fdClear = false;
		c->szChecked = false;
		c->prChecked = false;
		memset(c->align, 0, sizeof(c->align));
	}

	if (c->careful) {
		// Enters here between instructions, with T in w21 and nothing pending.
		c->block->entries[index] = c->e.p;
		emitCheck(c, index, ownCost(c, index));
	} else if (c->checkpoint[index]) {
		emitCheck(c, index, ahead(c, index));
	}
	emitRunCheck(c, index);
	emitOne(c, in, index);
	alignAfter(c, in);
	if (in->delayed && index + 1 < c->count) {
		alignAfter(c, &c->insts[index + 1]);
	}
	if (in->kind == I_SYSTEM || in->kind == I_EXEC || in->kind == I_STEP) {
		c->fdClear = false;
		c->szChecked = false;
		c->prChecked = false;
	}

	if (c->careful) {
		clobberFlags(c);
		flushPending(c);
	}
}

// At a waiting loop's start: when the last time round came back the same way, with no event run, the
// times round that end before the next event are skipped at once.
static void emitIdleSkip(struct Compiler* c) {
	struct Emitter* e = &c->e;
	uint8_t* again[16];
	int count = 0;
	loadField(e, 0, OFF(idleMark), 4);
	aMovImm(e, 1, blockKey(c->insts[0].address, c->block->user));
	aDp(e, A_SUBS, ZR, 0, 1, S_LSL, 0);
	again[count++] = aBcond(e, C_NE, NULL);
	loadField(e, 0, OFF(eventRuns), 4);
	loadField(e, 1, OFF(idleRuns), 4);
	aDp(e, A_SUBS, ZR, 0, 1, S_LSL, 0);
	again[count++] = aBcond(e, C_NE, NULL);
	loadField(e, 0, OFF(cpu.nextEvent), 8);
	loadField(e, 1, OFF(idleNext), 8);
	aDp(e, A_SUBS | W64, ZR, 0, 1, S_LSL, 0);
	again[count++] = aBcond(e, C_NE, NULL);
	// The loads through registers: from RAM or the boot ROM, which nothing but stores and DMA
	// changes.
	for (int i = 0; i < c->idleLoadCount; ++i) {
		int base = c->idleLoads[i].base;
		if (base == 16) {
			loadField(e, 2, OFF(cpu.regs.gbr), 4);
		} else {
			aMov(e, 2, hostReg[base]);
		}
		aAddImm(e, 2, 2, c->idleLoads[i].offset, 3);
		aLsrImm(e, 3, 2, 29);
		aDpImm(e, A_SUBS_IMM, ZR, 3, 7);
		again[count++] = aBcond(e, C_EQ, NULL);
		aUbfx(e, 3, 2, 26, 3);
		aDpImm(e, A_SUBS_IMM, ZR, 3, 3);
		uint8_t* ram = aBcond(e, C_EQ, NULL);
		aLogicImm(e, A_ANDS_IMM, ZR, 2, 0x1FE00000);
		again[count++] = aBcond(e, C_NE, NULL);
		patchHere(e, ram);
	}
	// w2 = one time round, w0 = the cycles before the next event minus one.
	loadField(e, 1, OFF(idleCycles), 4);
	aDp(e, A_SUBS, 2, R_CYC, 1, S_LSL, 0);
	again[count++] = aBcond(e, C_LE, NULL);
	aMvn(e, 0, R_CYC);
	again[count++] = aTbnz(e, 0, 31, NULL);
	aUdiv(e, 3, 0, 2);
	aMadd(e, 3, 3, 2, ZR);
	aDp(e, A_ADD, R_CYC, R_CYC, 3, S_LSL, 0);
	for (int i = 0; i < count; ++i) {
		patchHere(e, again[i]);
	}
	storeField(e, ZR, OFF(idleMark), 4);
	storeField(e, R_CYC, OFF(idleCycles), 4);
	loadField(e, 0, OFF(eventRuns), 4);
	storeField(e, 0, OFF(idleRuns), 4);
	loadField(e, 0, OFF(cpu.nextEvent), 8);
	storeField(e, 0, OFF(idleNext), 8);
}

// An idle loop's head (jitIsIdleHead): once events have run since the run loop last looked at it,
// it leaves for the run loop to look again.
static void emitIdleHead(struct Compiler* c) {
	struct Emitter* e = &c->e;
	loadField(e, 0, OFF(eventRuns), 4);
	loadField(e, 1, OFF(idleHeadRuns), 4);
	aDp(e, A_SUBS, ZR, 0, 1, S_LSL, 0);
	c->idleHead = aBcond(e, C_NE, NULL);
}

// An indirect branch to the address in w0: emitDispatchPc() and emitDispatchKey() at the branch's
// own site, so that each indirect branch has its own BR for the host to predict; what isn't plain
// (an odd address, or in user mode one above H'7FFFFFFF) goes to the shared ones.
static void emitIndirect(struct Compiler* c, bool user) {
	struct Emitter* e = &c->e;
	uint8_t* odd;
	if (user) {
		aLogicImm(e, A_ANDS_IMM, ZR, 0, 0x80000001u);
		odd = aBcond(e, C_NE, NULL);
		aLogicImm(e, A_ORR_IMM, 0, 0, 1);
	} else {
		odd = aTbnz(e, 0, 0, NULL);
	}
	uint8_t* miss = emitLookup(e);
	patchHere(e, odd);
	aB(e, user ? c->jit->dispatchUser : c->jit->dispatchPrivileged);
	patchHere(e, miss);
	aB(e, c->jit->lookupMiss);
}

// A longword or a pair stored through the fast map may be a store queue's, which the map can't hold: games
// make the tile accelerator's vertices there. So its way out of line looks for one first (H'E0000000-
// H'E3FFFFFF, aligned; w0 = the address, w1 = the value but for the FPU's), and stores it as the memory
// routine would. Returns the branch taken then, for the caller to bring to where the access is over and the
// pending cycles are as they were, or NULL where no such way was made. Uses w1, w2 and x3.
static uint8_t* emitQueueStore(struct Compiler* c, const struct SlowAccess* slow) {
	struct Emitter* e = &c->e;
	const struct Inst* in = slow->in;
	bool const fpu = in->kind == I_FPU, pair = fpu && slow->pair;
	if (!slow->access || in->load || (!fpu && slow->kind != MEM_STORE32) || memRoutine(c, MEM_STORE32) != c->jit->memRoutines[MEM_STORE32]) {
		return NULL;
	}
	aLogicImm(e, A_EOR_IMM, 2, 0, 0xE0000000);
	aLogicImm(e, A_ANDS_IMM, ZR, 2, pair ? 0xFC000007 : 0xFC000003);
	uint8_t* other = aBcond(e, C_NE, NULL);
	aLogicImm(e, A_AND_IMM, 2, 2, 0x3C);
	fieldAddress(e, 3, OFF(cpu.sq));
	if (pair) {
		aDp(e, A_ADD | W64, 3, 3, 2, S_LSL, 0);
		for (int half = 0; half < 2; ++half) {
			fpLoad(e, 1, slow->reg + half);
			aStr(e, 1, 3, 4 * (unsigned) half);
		}
	} else {
		if (fpu) {
			fpLoad(e, 1, slow->reg);
		}
		aLdst(e, L_STR, 1, 3, 2, L_UXTW);
	}
	uint8_t* done = aB(e, NULL);
	patchHere(e, other);
	return done;
}

// An FPU load or store's way out of line (the pending cycles added): through the memory routine, a pair
// as two longwords, the even register's first. queued: emitQueueStore()'s branch.
static void emitSlowFpu(struct Compiler* c, const struct SlowAccess* slow, uint8_t* queued) {
	struct Emitter* e = &c->e;
	const struct Inst* in = slow->in;
	int const size = slow->pair ? 8 : 4;
	for (int half = 0; half < size; half += 4) {
		if (half) {
			fpuAddress(c, in, size);
		}
		fpuAccess(c, in, slow->reg + half / 4, half);
	}
	if (slow->pending) {
		aAddImm(e, R_CYC, R_CYC, -slow->pending, 17);
	}
	if (queued) {
		patchHere(e, queued);
	}
	fpuWriteBack(c, in, size);
	if (slow->check) {
		emitCheckAfter(c, in, slow->pending);
	}
	aB(e, slow->after);
}

// Compiles a block into the stretch being filled: the analysis, then each instruction, then the cold
// code the instructions left for the end (slow paths, exits and stubs). A careful copy goes whole
// with the cold code. Fails if the block doesn't fit, writing nothing past either part.
static bool compileInStretch(struct Jit* jit, struct Block* block, struct Inst* insts, int count) {
	struct Compiler c = {
		.jit = jit,
		.dc = jit->dc,
		.block = block,
		.insts = insts,
		.count = count,
	};
	if (block->careful) {
		c.e = (struct Emitter) { .start = jit->coldNext, .p = jit->coldNext, .end = jit->coldEnd };
	} else {
		c.e = (struct Emitter) { .start = jit->codeNext, .p = jit->codeNext, .end = jit->hotEnd };
	}
	c.careful = block->careful;
	c.mmu = (jit->dc->cpu.mmucr & 1) != 0;
	c.lastUnit = count > 1 && insts[count - 1].slot ? count - 2 : count - 1;
	resetPending(&c);
	bool szKnown = true, szSet = (jit->dc->cpu.regs.fpscr & SH4_FPSCR_SZ) != 0;
	for (int i = 0; i <= count; ++i) {
		c.szKnown[i] = szKnown;
		c.szSet[i] = szSet;
		if (i < count) {
			szSet ^= insts[i].id == SH4_OP_FSCHG;
			szKnown &= insts[i].id != SH4_OP_LDSFPSCR && insts[i].id != SH4_OP_LDSMFPSCR;
		}
	}
	analyze(&c);
	c.idleExit = c.mmu ? 0 : idleExit(&c);

	block->entry = c.e.p;
	if (jitIsIdleHead(jit, blockKey(block->pc, block->user))) {
		emitIdleHead(&c);
	}
	if (c.idleExit) {
		emitIdleSkip(&c);
	}
	for (int i = 0; i < count; ++i) {
		emitInst(&c, i);
	}
	const struct Inst* last = &insts[c.lastUnit];
	if (!isTerminator(last)) {
		clobberFlags(&c);
		flushPending(&c);
		emitLinkTo(&c, block->end);
	}

	// Cold code: memory accesses that missed the inline path, cycle-check exits, and unlinked
	// branches.
	struct Emitter* e = &c.e;
	uint8_t* bodyEnd = e->p;
	if (e->p > e->end) {
		abandon(&c);
		return false;
	}
	if (!c.careful) {
		e->p = jit->coldNext;
		e->end = jit->coldEnd;
	}
	uint8_t* cold = e->p;
	block->cold = c.careful ? block->entry : cold;
	resetPending(&c);
	c.hostFlags = false;
	for (int i = 0; i < c.slowCount; ++i) {
		struct SlowAccess* slow = &c.slow[i];
		const struct Inst* in = slow->in;
		if (slow->access) {
			jitRecordFast(block, slow->access, e->p);
		}
		for (int s = 0; s < slow->siteCount; ++s) {
			patchHere(e, slow->sites[s]);
		}
		moveOperands(e, slow->from, slow->value);
		uint8_t* queued = emitQueueStore(&c, slow);
		if (slow->pending) {
			aAddImm(e, R_CYC, R_CYC, slow->pending, 17);
		}
		if (in->kind == I_FPU) {
			emitSlowFpu(&c, slow, queued);
			continue;
		}
		aBl(e, memRoutine(&c, slow->kind));
		jitRecordSite(block, (uint32_t) (e->p - block->entry), in->address, in->slot ? in->address - 2 : in->address);
		if (slow->pending) {
			aAddImm(e, R_CYC, R_CYC, -slow->pending, 17);
		}
		if (slow->dest) {
			aMov(e, slow->dest, 0);
		}
		if (queued) {
			patchHere(e, queued);
		}
		if (slow->check) {
			// the rest of the instruction, then the check before the next
			emitMemTail(&c, in, slow->dest);
			emitCheckAfter(&c, in, slow->pending);
			aB(e, slow->after);
		} else {
			aB(e, slow->resume);
		}
	}
	for (int i = 0; i < c.fpuSlowCount; ++i) {
		emitFpuSlow(&c, &c.fpuSlow[i]);
	}
	if (c.idleHead) {
		patchHere(e, c.idleHead);
		storeFieldImm(e, OFF(exitPc), blockKey(insts[0].address, block->user), 4);
		storeFieldImm(e, OFF(exitReason), EXIT_LOOKUP, 4);
		aB(e, jit->exitRoutine);
	}
	for (int i = 0; i < c.stubCount; ++i) {
		struct Stub* stub = &c.stubs[i];
		patchHere(e, stub->site);
		if (stub->run) {
			aUbfx(e, 2, 0, 26, 3);
			aDpImm(e, A_SUBS_IMM, ZR, 2, 3);
			aBcond(e, C_NE, stub->resume);
		}
		if (stub->pending) {
			aAddImm(e, R_CYC, R_CYC, stub->pending, 17);
		}
		if (!block->careful) {
			// Continues in the careful copy from the same instruction, once there is one.
			struct Link* link = &c.links[c.linkCount];
			c.linkSites[c.linkCount++] = aB(e, NULL);
			link->targetKey = blockKey(stub->pc, block->user);
			link->careful = true;
			link->index = stub->index;
			link->from = block;
			continue;
		}
		// The events due at this boundary run here; then compiled code goes on, or the exact CPU
		// takes an interrupt, or compiled code leaves.
		aBl(e, jit->spillRoutine);
		aMovX(e, 0, R_DC);
		aMovImm64(e, 1, (uint64_t) (uintptr_t) block);
		callAbs(e, jitHelperCareful);
		aBl(e, jit->reloadRoutine);
		aDpImm(e, A_SUBS_IMM, ZR, 0, CAREFUL_RUN);
		aBcond(e, C_EQ, stub->resume);
		aDpImm(e, A_SUBS_IMM, ZR, 0, CAREFUL_LEAVE);
		uint8_t* leaveHere = aBcond(e, C_EQ, NULL);
		// The exact CPU runs the instruction with the interrupt before it; compiled code continues
		// after it, here if the copy is still there.
		aBl(e, jit->spillRoutine);
		aMovX(e, 0, R_DC);
		aMovImm(e, 1, stub->pc);
		callAbs(e, jitHelperStepOne);
		aBl(e, jit->reloadRoutine);
		aDpImm(e, A_ADDS_IMM, ZR, 0, 1);
		uint8_t* leave = aBcond(e, C_EQ, NULL);
		int following = stub->index + 1;
		if (following < count && !insts[following].slot && !isTerminator(&insts[stub->index])) {
			aMovImm(e, 1, blockKey(insts[following].address, block->user));
			aDp(e, A_SUBS, ZR, 0, 1, S_LSL, 0);
			uint8_t* elsewhere = aBcond(e, C_NE, NULL);
			aMovImm64(e, 1, (uint64_t) (uintptr_t) &block->valid);
			aLdrb(e, 1, 1, 0);
			uint8_t* gone = aCbz(e, 1, NULL);
			aB(e, block->entries[following]);
			patchHere(e, elsewhere);
			patchHere(e, gone);
		}
		aB(e, jit->dispatchKey);
		patchHere(e, leave);
		storeFieldImm(e, OFF(exitReason), EXIT_EXACT, 4);
		aB(e, jit->exitRoutine);
		// Leaves between instructions, for the run loop.
		patchHere(e, leaveHere);
		storeFieldImm(e, OFF(exitPc), blockKey(stub->pc, block->user), 4);
		storeFieldImm(e, OFF(exitReason), EXIT_LOOKUP, 4);
		aB(e, jit->exitRoutine);
	}
	block->outCount = c.linkCount;
	block->out = malloc((size_t) (c.linkCount ? c.linkCount : 1) * sizeof(*block->out));
	if (!block->out) {
		abandon(&c);
		return false;
	}
	memcpy(block->out, c.links, (size_t) c.linkCount * sizeof(*block->out));
	for (int i = 0; i < block->outCount; ++i) {
		struct Link* link = &block->out[i];
		link->site = c.linkSites[i];
		link->stub = e->p;
		// ldr x0, =link
		emit32(e, 0x58000000 | (2 << 5));
		aB(e, jit->exitLinkRoutine);
		uint64_t pointer = (uintptr_t) link;
		emit32(e, (uint32_t) pointer);
		emit32(e, (uint32_t) (pointer >> 32));
	}
	if (e->p > e->end) {
		abandon(&c);
		return false;
	}
	for (int i = 0; i < block->outCount; ++i) {
		patchBranch(block->out[i].site, block->out[i].stub);
	}
	if (c.careful) {
		flushCode(c.e.start, e->p);
	} else {
		flushCode(c.e.start, bodyEnd);
		flushCode(cold, e->p);
		jit->codeNext = bodyEnd;
	}
	jitNameBlock(block, bodyEnd, cold, e->p);
	jit->coldNext = e->p;
	return true;
}
