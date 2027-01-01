/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "../jit-internal.h"
#include "x64/emit.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

// The x86-64 backend, laid out as arqGBA's is (its src/cpu/x64/backend.c).
//
// Register use in generated code:
//   r15  the machine (struct DC)      r14d  cycles counted from the next event (cpu.cycles - cpu.nextEvent)
//   ebp  T, 0 or 1 (or in the host flags, under hostCc, while hostFlags)
//   rbx rsi rdi r8-r12  R0-R7 of the bank in use     r13d  R15
//   rax rcx rdx  scratch; memory routines take the address in ecx and a store value in edx,
//   return a load in eax and clobber only these three

#define OFF(field) ((int32_t) offsetof(struct DC, field))
#define REG(n) (OFF(cpu.regs.r) + 4 * (n))

static const int8_t hostReg[16] = { RBX, RSI, RDI, R8, R9, R10, R11, R12, -1, -1, -1, -1, -1, -1, -1, R13 };
static const int pinned[] = { RBX, RSI, RDI, R8, R9, R10, R11, R12, R13 };
static const int pinnedGuest[] = { 0, 1, 2, 3, 4, 5, 6, 7, 15 };

// Where a guest register lives: its host register, or its slot in the CPU state.
static struct Opnd guest(int r) {
	return hostReg[r] >= 0 ? R(hostReg[r]) : M(R15, REG(r));
}

// Calls a C function anywhere in the address space.
static void callAbs(struct Emitter* e, const void* fn) {
	xMovI64(e, RAX, (uint64_t) (uintptr_t) fn);
	xCallR(e, RAX);
}

// Points the branch at site somewhere else. This is how blocks are linked and unlinked.
void backendPatchJump(uint8_t* site, const void* target) {
	patchRel32(site, target);
}

// The fast map's access becomes a jump to its way through the memory routine: the jump goes over the
// load of the map's address before it (FAST_BASE_BYTES), which is long enough.
enum { FAST_BASE_BYTES = 7 };
_Static_assert(OFF(jitFast) > 127, "the fast map's address loads with a 32-bit displacement");

uint8_t* backendFastPatch(uint8_t* access, uint8_t* slow) {
	uint8_t* at = access - FAST_BASE_BYTES;
	at[0] = 0xE9;
	patchRel32(at + 1, slow);
	return slow;
}

// Shared routines.

// The cycle counter into the CPU state: cycles = nextEvent + r14d, in 64 bits. Uses rax.
static void storeCycles(struct Emitter* e) {
	xMovsxd(e, RAX, R(R14));
	xAluRM(e, X_ADD, 8, RAX, M(R15, OFF(cpu.nextEvent)));
	xStore(e, 8, M(R15, OFF(cpu.cycles)), RAX);
}

// And back: r14d = cycles - nextEvent, which is within a frame or two of 0. Uses reg.
static void loadCycles(struct Emitter* e, int reg) {
	xLoad(e, 8, reg, M(R15, OFF(cpu.cycles)));
	xAluRM(e, X_SUB, 8, reg, M(R15, OFF(cpu.nextEvent)));
	xMovRR(e, 4, R14, reg);
}

// The routine that stores the guest registers held in host registers, the cycle counter and T to
// the CPU state.
static void emitSpill(struct Emitter* e) {
	for (int i = 0; i < 9; ++i) {
		xStore(e, 4, M(R15, REG(pinnedGuest[i])), pinned[i]);
	}
	storeCycles(e);
	xLoad(e, 4, RDX, M(R15, OFF(cpu.regs.sr)));
	xAluI(e, X_AND, 4, R(RDX), ~(int32_t) SH4_SR_T);
	xAluRR(e, X_OR, 4, R(RDX), RBP);
	xStore(e, 4, M(R15, OFF(cpu.regs.sr)), RDX);
	xRet(e);
}

// Preserves rax.
static void emitReload(struct Emitter* e) {
	for (int i = 0; i < 9; ++i) {
		xLoad(e, 4, pinned[i], M(R15, REG(pinnedGuest[i])));
	}
	loadCycles(e, RCX);
	xLoad(e, 4, RBP, M(R15, OFF(cpu.regs.sr)));
	xAluI(e, X_AND, 4, R(RBP), SH4_SR_T);
	xRet(e);
}

// The routine C calls to run compiled code: saves the host's registers, loads the guest's, and
// jumps to the given block.
static void emitEnter(struct Jit* jit, struct Emitter* e) {
	xPush(e, RBX);
	xPush(e, RBP);
	xPush(e, R12);
	xPush(e, R13);
	xPush(e, R14);
	xPush(e, R15);
	xAluI(e, X_SUB, 8, R(RSP), 8);
	xMovRR(e, 8, R15, RDI);
	xStore(e, 8, M(R15, OFF(hostStack)), RSP);
	xMovRR(e, 8, RAX, RSI);
	xCall(e, jit->reloadRoutine);
	xJmpR(e, RAX);
}

// The way back out: stores the guest registers, restores the host's, and returns the reason.
static void emitExit(struct Jit* jit, struct Emitter* e) {
	xLoad(e, 8, RSP, M(R15, OFF(hostStack)));
	xCall(e, jit->spillRoutine);
	xLoad(e, 4, RAX, M(R15, OFF(exitReason)));
	xAluI(e, X_ADD, 8, R(RSP), 8);
	xPop(e, R15);
	xPop(e, R14);
	xPop(e, R13);
	xPop(e, R12);
	xPop(e, RBP);
	xPop(e, RBX);
	xRet(e);
}

// The shared tail of the exit stubs of unlinked branches; rax holds the link.
static void emitExitLink(struct Jit* jit, struct Emitter* e) {
	xLoad(e, 4, RCX, M(RAX, offsetof(struct Link, targetKey)));
	xStore(e, 4, M(R15, OFF(exitPc)), RCX);
	xStore(e, 8, M(R15, OFF(exitLink)), RAX);
	xStoreI(e, 4, M(R15, OFF(exitReason)), EXIT_LINK);
	xJmp(e, jit->exitRoutine);
}

// Looks up the block for a key in eax and jumps to it, or leaves for the run loop to find or compile
// it.
static void emitDispatchKey(struct Jit* jit, struct Emitter* e) {
	xMovRR(e, 4, RDX, RAX);
	xShiftI(e, X_SHR, 4, R(RDX), 13);
	xAluRR(e, X_XOR, 4, R(RDX), RAX);
	xAluI(e, X_AND, 4, R(RDX), LOOKUP_SIZE - 1);
	xShiftI(e, X_SHL, 4, R(RDX), 4);
	xLoad(e, 8, RCX, M(R15, OFF(lookup)));
	xAluRM(e, X_CMP, 4, RAX, MI(RCX, RDX, 1, 0));
	uint8_t* miss = xJcc(e, CC_NE, NULL);
	xJmpM(e, MI(RCX, RDX, 1, 8));
	patchHere(e, miss);
	jit->lookupMiss = e->p;
	xStore(e, 4, M(R15, OFF(exitPc)), RAX);
	xStoreI(e, 4, M(R15, OFF(exitReason)), EXIT_LOOKUP);
	xJmp(e, jit->exitRoutine);
}

// An indirect branch's target address in eax: in privileged mode its key is the address; in user
// mode, the address with bit 0 set. An odd address, or one above H'7FFFFFFF in user mode, is the exact
// CPU's to raise an address error for, with the PC as it stands.
static void emitDispatchPc(struct Jit* jit, struct Emitter* e, bool user, uint8_t* exact) {
	xTestI(e, 1, R(RAX), 1);
	xJcc(e, CC_NE, exact);
	if (user) {
		xTest(e, 4, R(RAX), RAX);
		xJcc(e, CC_S, exact);
		xAluI(e, X_OR, 4, R(RAX), 1);
	}
	xJmp(e, jit->dispatchKey);
}

// Leaves with the PC in eax, for the exact CPU.
static uint8_t* emitExactPc(struct Jit* jit, struct Emitter* e) {
	uint8_t* start = e->p;
	xStore(e, 4, M(R15, OFF(cpu.regs.pc)), RAX);
	xStoreI(e, 4, M(R15, OFF(exitReason)), EXIT_EXACT);
	xJmp(e, jit->exitRoutine);
	return start;
}

// Calls a C function from inside a routine, preserving guest registers, rax and rdx: ecx in, ecx
// out. The stack is 16-byte aligned on entry when aligned is set, otherwise 8 bytes off.
static void emitPreserveCall(struct Emitter* e, const void* fn, void (*args)(struct Emitter*), bool aligned) {
	static const int saved[] = { RAX, RDX, RSI, RDI, R8, R9, R10, R11 };
	for (int i = 0; i < 8; ++i) {
		xPush(e, saved[i]);
	}
	if (!aligned) {
		xAluI(e, X_SUB, 8, R(RSP), 8);
	}
	storeCycles(e);
	xMovRR(e, 8, RDI, R15);
	args(e);
	callAbs(e, fn);
	xMovRR(e, 4, RCX, RAX);
	loadCycles(e, RAX);
	if (!aligned) {
		xAluI(e, X_ADD, 8, R(RSP), 8);
	}
	for (int i = 7; i >= 0; --i) {
		xPop(e, saved[i]);
	}
}

// The helper called when a store lands on compiled code takes the address.
static void codeWriteArgs(struct Emitter* e) {
	xMovRR(e, 4, RSI, RCX);
}

// Memory access routines. An SH-4 access costs nothing past its instruction's clocks, which compiled
// code counts before it, so the inline paths only find the memory: RAM, the boot ROM for loads, and
// the store queues for 32-bit stores. Everything else, and every access the exact CPU would take an
// exception for, goes through jitSlowAccess.

// Goes through the bus, registers and all; ecx = address, edx = a value to store. An access that
// faults leaves compiled code before its instruction (jitSlowAccess).
static void emitSlowPath(struct Jit* jit, struct Emitter* e, int kind) {
	// The return address identifies the guest instruction.
	xLoad(e, 8, RAX, M(RSP, 0));
	xStore(e, 8, M(R15, OFF(siteReturn)), RAX);
	storeCycles(e);
	static const int saved[] = { RSI, RDI, R8, R9, R10, R11 };
	for (int i = 0; i < 6; ++i) {
		xPush(e, saved[i]);
	}
	// Aligns the stack.
	xPush(e, RCX);
	xMovRR(e, 8, RDI, R15);
	xMovI(e, RSI, (uint32_t) kind);
	xMovRR(e, 4, RAX, RDX);
	xMovRR(e, 4, RDX, RCX);
	xMovRR(e, 4, RCX, RAX);
	callAbs(e, jitSlowAccess);
	if (kind == MEM_LOADS8) {
		xMovsx(e, RAX, 1, R(RAX));
	} else if (kind == MEM_LOADS16) {
		xMovsx(e, RAX, 2, R(RAX));
	}
	xPop(e, RCX);
	for (int i = 5; i >= 0; --i) {
		xPop(e, saved[i]);
	}
	loadCycles(e, RDX);
	xAluI(e, X_CMP, 1, M(R15, OFF(jitFault)), 0);
	uint8_t* fine = xJcc(e, CC_E, NULL);
	xStoreI(e, 4, M(R15, OFF(exitReason)), EXIT_STEP);
	xJmp(e, jit->exitRoutine);
	patchHere(e, fine);
	xRet(e);
}

// Loads data into eax from [r15 + rax + disp], sign-extended as the kind says.
static void emitLoadData(struct Emitter* e, int kind, int32_t disp) {
	switch (kind) {
	case MEM_LOAD32:
		xLoad(e, 4, RAX, MI(R15, RAX, 1, disp));
		break;
	case MEM_LOADS16:
		xMovsx(e, RAX, 2, MI(R15, RAX, 1, disp));
		break;
	default:
		xMovsx(e, RAX, 1, MI(R15, RAX, 1, disp));
		break;
	}
}

// Jumps to toSlow unless ecx is an aligned address in RAM (area 3, in P0-P3). Uses eax.
static void emitRamGuard(struct Emitter* e, int size, uint8_t** toSlow, int* slowCount) {
	xAluI(e, X_CMP, 4, R(RCX), (int32_t) 0xE0000000);
	toSlow[(*slowCount)++] = xJcc(e, CC_AE, NULL);
	xMovRR(e, 4, RAX, RCX);
	xAluI(e, X_AND, 4, R(RAX), 0x1C000000 | (size - 1));
	xAluI(e, X_CMP, 4, R(RAX), 0x0C000000);
	toSlow[(*slowCount)++] = xJcc(e, CC_NE, NULL);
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
	uint8_t* toSlow[8];
	int slowCount = 0;
	if (size > 1) {
		xTestI(e, 1, R(RCX), (uint32_t) (size - 1));
		toSlow[slowCount++] = xJcc(e, CC_NE, NULL);
	}
	uint8_t* toQueue = NULL;
	if (kind == MEM_STORE32) {
		// The store queues, H'E0000000-H'E3FFFFFF
		xMovRR(e, 4, RAX, RCX);
		xShiftI(e, X_SHR, 4, R(RAX), 26);
		xAluI(e, X_CMP, 4, R(RAX), 0x38);
		toQueue = xJcc(e, CC_E, NULL);
	}
	xAluI(e, X_CMP, 4, R(RCX), (int32_t) 0xE0000000);
	toSlow[slowCount++] = xJcc(e, CC_AE, NULL);
	xMovRR(e, 4, RAX, RCX);
	xAluI(e, X_AND, 4, R(RAX), 0x1C000000);
	xAluI(e, X_CMP, 4, R(RAX), 0x0C000000);
	uint8_t* toRam = xJcc(e, CC_E, NULL);
	if (!store) {
		// The boot ROM: physical addresses below H'00200000
		xTestI(e, 4, R(RCX), 0x1FE00000);
		toSlow[slowCount++] = xJcc(e, CC_NE, NULL);
		xMovRR(e, 4, RAX, RCX);
		xAluI(e, X_AND, 4, R(RAX), DC_BIOS_SIZE - 1);
		emitLoadData(e, kind, OFF(bios));
		xRet(e);
	} else {
		toSlow[slowCount++] = xJmp(e, NULL);
	}
	patchHere(e, toRam);
	xMovRR(e, 4, RAX, RCX);
	xAluI(e, X_AND, 4, R(RAX), jit->dc->ramMask);
	if (store) {
		xStore(e, size, MI(R15, RAX, 1, OFF(ram)), RDX);
		xShiftI(e, X_SHR, 4, R(RAX), 2);
		xAluI(e, X_CMP, 1, MI(R15, RAX, 1, OFF(ramCode)), 0);
		uint8_t* clean = xJcc(e, CC_E, NULL);
		xLoad(e, 8, RAX, M(RSP, 0));
		xStore(e, 8, M(R15, OFF(siteReturn)), RAX);
		emitPreserveCall(e, jitHelperCodeWrite, codeWriteArgs, false);
		patchHere(e, clean);
	} else {
		emitLoadData(e, kind, OFF(ram));
	}
	xRet(e);
	if (toQueue) {
		patchHere(e, toQueue);
		xMovRR(e, 4, RAX, RCX);
		xAluI(e, X_AND, 4, R(RAX), 0x3C);
		xStore(e, 4, MI(R15, RAX, 1, OFF(cpu.sq)), RDX);
		xRet(e);
	}
	for (int i = 0; i < slowCount; ++i) {
		patchHere(e, toSlow[i]);
	}
	emitSlowPath(jit, e, kind);
	return start;
}

// The routines for code compiled with MMUCR.AT set: an address the MMU translates goes through the
// MMU's pages (dc->jitMmuMap, which holds only RAM's), counting the UTLB search the exact CPU would
// make; privileged code's others go to the ordinary routine, and user mode's to the exact CPU.
static uint8_t* emitMmuRoutine(struct Jit* jit, struct Emitter* e, int kind, bool user) {
	uint8_t* start = e->p;
	bool store = kind >= MEM_STORE32;
	int size = accessSize(kind);
	uint8_t* toSlow[6];
	int slowCount = 0;
	if (size > 1) {
		xTestI(e, 1, R(RCX), (uint32_t) (size - 1));
		toSlow[slowCount++] = xJcc(e, CC_NE, NULL);
	}
	xMovRR(e, 4, RAX, RCX);
	xShiftI(e, X_SHR, 4, R(RAX), 26);
	xAluI(e, X_CMP, 4, R(RAX), 0x1F);
	if (user) {
		toSlow[slowCount++] = xJcc(e, CC_AE, NULL);
	} else {
		// translated: below H'7C000000, and P3 (H'C0000000-H'DFFFFFFF)
		uint8_t* toMap = xJcc(e, CC_B, NULL);
		if (kind == MEM_STORE32) {
			xAluI(e, X_CMP, 4, R(RAX), 0x38);
			toSlow[slowCount++] = xJcc(e, CC_E, NULL);
		}
		xShiftI(e, X_SHR, 4, R(RAX), 3);
		xAluI(e, X_CMP, 4, R(RAX), 6);
		xJcc(e, CC_NE, jit->memRoutines[kind]);
		patchHere(e, toMap);
	}
	xLoad(e, 8, RAX, M(R15, OFF(jitMmuMap)));
	xTest(e, 8, R(RAX), RAX);
	toSlow[slowCount++] = xJcc(e, CC_E, NULL);
	xPush(e, RCX);
	xShiftI(e, X_SHR, 4, R(RCX), 12);
	xLoad(e, 4, RAX, MI(RAX, RCX, 4, 0));
	xPop(e, RCX);
	xTestI(e, 1, R(RAX), (store ? 2u : 1u) << (user ? 2 : 0));
	toSlow[slowCount++] = xJcc(e, CC_E, NULL);
	// the physical address, in ecx from here, and RAM's offset in it
	xAluI(e, X_AND, 4, R(RAX), (int32_t) 0xFFFFF000);
	xAluI(e, X_AND, 4, R(RCX), 0xFFF);
	xAluRR(e, X_OR, 4, R(RCX), RAX);
	xAluI(e, X_ADD, 4, M(R15, OFF(utlbSearches)), 1);
	xMovRR(e, 4, RAX, RCX);
	xAluI(e, X_AND, 4, R(RAX), jit->dc->ramMask);
	if (store) {
		xStore(e, size, MI(R15, RAX, 1, OFF(ram)), RDX);
		xShiftI(e, X_SHR, 4, R(RAX), 2);
		xAluI(e, X_CMP, 1, MI(R15, RAX, 1, OFF(ramCode)), 0);
		uint8_t* clean = xJcc(e, CC_E, NULL);
		xLoad(e, 8, RAX, M(RSP, 0));
		xStore(e, 8, M(R15, OFF(siteReturn)), RAX);
		emitPreserveCall(e, jitHelperCodeWrite, codeWriteArgs, false);
		patchHere(e, clean);
	} else {
		emitLoadData(e, kind, OFF(ram));
	}
	xRet(e);
	for (int i = 0; i < slowCount; ++i) {
		patchHere(e, toSlow[i]);
	}
	emitSlowPath(jit, e, kind);
	return start;
}

// Emits everything shared: the entry and exit, the dispatchers, and the memory routines. They are
// emitted once and sit before the first block.
bool backendInit(struct Jit* jit) {
	struct Emitter e = { .start = jit->codeNext, .p = jit->codeNext, .end = jit->codeEnd };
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
	if (e.p > e.end) {
		return false;
	}
	// For ARQDC_PERFMAP.
	static const char* const kinds[6] = { "load32", "loadS16", "loadS8", "store32", "store16", "store8" };
	jitNameCode(jit->spillRoutine, jit->reloadRoutine, "spill");
	jitNameCode(jit->reloadRoutine, (void*) jit->enter, "reload");
	jitNameCode((void*) jit->enter, jit->exitRoutine, "enter");
	jitNameCode(jit->exitRoutine, jit->exitLinkRoutine, "exit");
	jitNameCode(jit->exitLinkRoutine, jit->dispatchKey, "exitLink");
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
};

struct Compiler {
	struct Jit* jit;
	struct DC* dc;
	struct Block* block;
	// MMUCR.AT is set: memory goes through the MMU routines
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

	// Where T is: in ebp, or in the host flags as condition hostCc.
	bool hostFlags;
	int hostCc;

	uint8_t liveAfter[MAX_BLOCK_INSTS];
	bool checkpoint[MAX_BLOCK_INSTS + 1];
	int cur;
	// SR.FD seen clear by compiled code since the block (or this instruction of a careful copy) was
	// entered: its check is left out. A check that finds it set always leaves (the exact CPU takes the
	// FPU's exception), and only the exact CPU's instructions that write SR (I_SYSTEM) change it.
	bool fdClear;
	// Cycles counted but not yet added to r14d.
	int pending;
	// Instructions before this one were compiled with an earlier one (a division's steps, divRun()).
	int skipUntil;
	struct Stub stubs[MAX_BLOCK_INSTS + 2];
	int stubCount;
	// A conditional branch needs two.
	struct Link links[2 * MAX_BLOCK_INSTS + 8];
	uint8_t* linkSites[2 * MAX_BLOCK_INSTS + 8];
	int linkCount;
	// Accesses whose inline path missed (through the fast map, or without one through R15): they go
	// through the memory routine in the cold code. access: the fast map's instruction, or NULL. An FMOV
	// has three (one register, or a pair), and a delay slot can be compiled twice.
	// pending: the cycles compiled code hasn't added yet, added for the routine and taken off again.
	struct SlowAccess {
		const struct Inst* in;
		int kind;
		uint8_t* sites[3];
		int siteCount;
		uint8_t* resume;
		uint8_t* access;
		int pending;
	} slow[6 * MAX_BLOCK_INSTS];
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
	} fpuSlow[4 * MAX_BLOCK_INSTS];
	int fpuSlowCount;
};

#include "../jit-compile.h"
#include "../jit-layout.h"

// T.

// Moves T from the host's flags to ebp.
static void captureFlags(struct Compiler* c) {
	xSetcc(&c->e, c->hostCc, R(RBP));
}

// Called before emitting anything that changes the host flags.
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

// Jumps when T is set (or clear). Leaves T in ebp.
static uint8_t* emitTJump(struct Compiler* c, bool set) {
	struct Emitter* e = &c->e;
	if (c->hostFlags) {
		captureFlags(c);
		c->hostFlags = false;
		return xJcc(e, set ? c->hostCc : c->hostCc ^ 1, NULL);
	}
	xTest(e, 4, R(RBP), RBP);
	return xJcc(e, set ? CC_NE : CC_E, NULL);
}

// Adds the cycles counted so far to the cycle counter, leaving the flags alone.
static void flushPending(struct Compiler* c) {
	if (c->pending) {
		xLea(&c->e, 4, R14, M(R14, c->pending));
	}
	resetPending(c);
}

// Values.

static void loadGuest(struct Compiler* c, int dst, int r) {
	if (hostReg[r] >= 0) {
		xMovRR(&c->e, 4, dst, hostReg[r]);
	} else {
		xLoad(&c->e, 4, dst, guest(r));
	}
}

static void storeGuest(struct Compiler* c, int r, int src) {
	if (hostReg[r] >= 0) {
		xMovRR(&c->e, 4, hostReg[r], src);
	} else {
		xStore(&c->e, 4, guest(r), src);
	}
}

static void storeGuestImm(struct Compiler* c, int r, uint32_t value) {
	if (hostReg[r] >= 0) {
		xMovIKeepFlags(&c->e, hostReg[r], value);
	} else {
		xStoreI(&c->e, 4, guest(r), value);
	}
}

// A host register holding guest register r: its own, or scratch loaded with it.
static int srcReg(struct Compiler* c, int r, int scratch) {
	if (hostReg[r] >= 0) {
		return hostReg[r];
	}
	xLoad(&c->e, 4, scratch, guest(r));
	return scratch;
}

// Leaves for the exact CPU unless the instructions up to the next check end before the next event.
static void emitCheck(struct Compiler* c, int index, int ahead) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	if (!pendingScalar(c)) {
		flushPending(c);
	}
	xAluI(e, X_CMP, 4, R(R14), -(c->pending + ahead));
	struct Stub* stub = &c->stubs[c->stubCount++];
	stub->site = xJcc(e, CC_GE, NULL);
	stub->pc = c->insts[index].address;
	stub->pending = c->pending;
	stub->index = index;
	stub->resume = e->p;
}

// Calls a runtime helper with the guest state in memory: after spill(), with its arguments set.
static void callHelper(struct Compiler* c, const void* fn) {
	struct Emitter* e = &c->e;
	xMovRR(e, 8, RDI, R15);
	callAbs(e, fn);
	xCall(e, c->jit->reloadRoutine);
}

// Before calling C: brings T and cycles up to date and stores the guest registers.
static void spill(struct Compiler* c) {
	clobberFlags(c);
	flushPending(c);
	xCall(&c->e, c->jit->spillRoutine);
}

// Jumps to the block at a guest address. It is emitted as a jump to a stub that looks the block up,
// and is patched to go straight there once the block exists.
static void emitLinkTo(struct Compiler* c, uint32_t pc) {
	struct Link* link = &c->links[c->linkCount];
	c->linkSites[c->linkCount++] = xJmp(&c->e, NULL);
	link->targetKey = blockKey(pc, c->block->user);
	link->from = c->block;
}

// On a waiting loop's way back to its start.
static void emitIdleMark(struct Compiler* c, uint32_t to) {
	if (c->idleExit && c->cur == c->lastUnit && to == c->idleExit) {
		xStoreI(&c->e, 4, M(R15, OFF(idleMark)), blockKey(c->insts[0].address, c->block->user));
	}
}

// Compiles an instruction on registers. T is worked out only if something later reads it, and the
// host's own flags are used where they come out the same.
static void emitAlu(struct Compiler* c, const struct Inst* in, int index);

// k pairs of divRun() at once, worked as the AArch64 backend's emitDivRun() says: with M clear and the
// restoring remainder r0 = Rhi + (Q ? Rd : 0) below Rd, one division of r0 << k | Rlo's top k bits by
// Rd; otherwise the steps one by one.
static void emitDivRun(struct Compiler* c, int index, int pairs) {
	struct Emitter* e = &c->e;
	int lo = c->insts[index].n, hi = c->insts[index + 1].n, d = c->insts[index + 1].m;
	int k = pairs;
	clobberFlags(c);
	xLoad(e, 4, RDX, M(R15, OFF(cpu.regs.sr)));
	xBtI(e, 4, R(RDX), 9);  // M
	uint8_t* signedSteps = xJcc(e, CC_B, NULL);
	xMovRR(e, 4, RAX, RDX);
	xShiftI(e, X_SHR, 4, R(RAX), 8);
	xAluI(e, X_AND, 4, R(RAX), 1);  // Q
	xNeg(e, 4, R(RAX));
	xAluRM(e, X_AND, 4, RAX, guest(d));
	xAluRM(e, X_ADD, 4, RAX, guest(hi));  // r0
	xAluRM(e, X_CMP, 4, RAX, guest(d));
	uint8_t* outside = xJcc(e, CC_AE, NULL);
	xShiftI(e, X_SHL, 8, R(RAX), k);
	if (k < 32) {
		loadGuest(c, RCX, lo);
		xShiftI(e, X_SHR, 4, R(RCX), 32 - k);
		xAluRR(e, X_OR, 8, R(RAX), RCX);
	} else {
		loadGuest(c, RCX, lo);
		xAluRR(e, X_OR, 8, R(RAX), RCX);
	}
	loadGuest(c, RCX, d);
	xAluRR(e, X_XOR, 4, R(RDX), RDX);
	xDiv(e, 8, R(RCX));  // the quotient's k bits in eax, the remainder in edx
	// Rlo: its bits moved up k places, T and the quotient's other bits in below
	if (k < 32) {
		loadGuest(c, RCX, lo);
		xShiftI(e, X_SHL, 4, R(RCX), k);
		xShiftI(e, X_SHL, 4, R(RBP), k - 1);
		xAluRR(e, X_OR, 4, R(RCX), RBP);
	} else {
		xMovRR(e, 4, RCX, RBP);
		xShiftI(e, X_SHL, 4, R(RCX), 31);
	}
	xMovRR(e, 4, RBP, RAX);
	xShiftI(e, X_SHR, 4, R(RBP), 1);
	xAluRR(e, X_OR, 4, R(RCX), RBP);
	storeGuest(c, lo, RCX);
	// T, and Rhi: the remainder, less Rd when T is clear
	xMovRR(e, 4, RBP, RAX);
	xAluI(e, X_AND, 4, R(RBP), 1);
	xMovRR(e, 4, RCX, RDX);
	xAluRM(e, X_SUB, 4, RCX, guest(d));
	xTest(e, 4, R(RBP), RBP);
	xCmov(e, CC_E, 4, RDX, R(RCX));
	storeGuest(c, hi, RDX);
	// Q, the opposite of T
	xMovRR(e, 4, RAX, RBP);
	xAluI(e, X_XOR, 4, R(RAX), 1);
	xShiftI(e, X_SHL, 4, R(RAX), 8);
	xAluI(e, X_AND, 4, M(R15, OFF(cpu.regs.sr)), ~(int32_t) SH4_SR_Q);
	xAluRR(e, X_OR, 4, M(R15, OFF(cpu.regs.sr)), RAX);
	uint8_t* done = xJmp(e, NULL);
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
	// Those that leave the host flags alone.
	switch (in->id) {
	case SH4_OP_MOV:
		if (n != m) {
			storeGuest(c, n, srcReg(c, m, RAX));
		}
		return;
	case SH4_OP_MOVI:
		storeGuestImm(c, n, (uint32_t) in->imm);
		return;
	case SH4_OP_MOVA:
		storeGuestImm(c, 0, in->target);
		return;
	case SH4_OP_EXTSB:
	case SH4_OP_EXTSW:
	case SH4_OP_EXTUB:
	case SH4_OP_EXTUW: {
		int width = in->id == SH4_OP_EXTSB || in->id == SH4_OP_EXTUB ? 1 : 2;
		if (in->id == SH4_OP_EXTSB || in->id == SH4_OP_EXTSW) {
			xMovsx(e, RAX, width, guest(m));
		} else {
			xMovzx(e, RAX, width, guest(m));
		}
		storeGuest(c, n, RAX);
		return;
	}
	case SH4_OP_NOP:
	case SH4_OP_OCBI:
	case SH4_OP_OCBP:
	case SH4_OP_OCBWB:
		return;
	case SH4_OP_LDCGBR:
	case SH4_OP_LDSMACH:
	case SH4_OP_LDSMACL:
	case SH4_OP_LDSPR: {
		int32_t field = in->id == SH4_OP_LDCGBR ? OFF(cpu.regs.gbr) : in->id == SH4_OP_LDSMACH ? OFF(cpu.regs.mach) : in->id == SH4_OP_LDSMACL ? OFF(cpu.regs.macl) : OFF(cpu.regs.pr);
		xStore(e, 4, M(R15, field), srcReg(c, n, RAX));
		return;
	}
	case SH4_OP_STCGBR:
	case SH4_OP_STSMACH:
	case SH4_OP_STSMACL:
	case SH4_OP_STSPR: {
		int32_t field = in->id == SH4_OP_STCGBR ? OFF(cpu.regs.gbr) : in->id == SH4_OP_STSMACH ? OFF(cpu.regs.mach) : in->id == SH4_OP_STSMACL ? OFF(cpu.regs.macl) : OFF(cpu.regs.pr);
		if (hostReg[n] >= 0) {
			xLoad(e, 4, hostReg[n], M(R15, field));
		} else {
			xLoad(e, 4, RAX, M(R15, field));
			storeGuest(c, n, RAX);
		}
		return;
	}
	case SH4_OP_CLRMAC:
		xStoreI(e, 4, M(R15, OFF(cpu.regs.mach)), 0);
		xStoreI(e, 4, M(R15, OFF(cpu.regs.macl)), 0);
		return;
	default:
		break;
	}
	clobberFlags(c);
	switch (in->id) {
	case SH4_OP_MOVT:
		storeGuest(c, n, RBP);
		return;
	case SH4_OP_CLRT:
		xAluRR(e, X_XOR, 4, R(RBP), RBP);
		return;
	case SH4_OP_SETT:
		xMovI(e, RBP, 1);
		return;
	case SH4_OP_CLRS:
		xAluI(e, X_AND, 4, M(R15, OFF(cpu.regs.sr)), ~(int32_t) SH4_SR_S);
		return;
	case SH4_OP_SETS:
		xAluI(e, X_OR, 4, M(R15, OFF(cpu.regs.sr)), SH4_SR_S);
		return;
	case SH4_OP_STCSR:
		xLoad(e, 4, RAX, M(R15, OFF(cpu.regs.sr)));
		xAluI(e, X_AND, 4, R(RAX), ~(int32_t) SH4_SR_T);
		xAluRR(e, X_OR, 4, R(RAX), RBP);
		storeGuest(c, n, RAX);
		return;
	case SH4_OP_ADD:
		xAluRR(e, X_ADD, 4, guest(n), srcReg(c, m, RAX));
		return;
	case SH4_OP_ADDI:
		xAluI(e, X_ADD, 4, guest(n), in->imm);
		return;
	case SH4_OP_SUB:
		xAluRR(e, X_SUB, 4, guest(n), srcReg(c, m, RAX));
		return;
	case SH4_OP_AND:
		xAluRR(e, X_AND, 4, guest(n), srcReg(c, m, RAX));
		return;
	case SH4_OP_OR:
		xAluRR(e, X_OR, 4, guest(n), srcReg(c, m, RAX));
		return;
	case SH4_OP_XOR:
		xAluRR(e, X_XOR, 4, guest(n), srcReg(c, m, RAX));
		return;
	case SH4_OP_ANDI:
		xAluI(e, X_AND, 4, guest(0), in->imm);
		return;
	case SH4_OP_ORI:
		xAluI(e, X_OR, 4, guest(0), in->imm);
		return;
	case SH4_OP_XORI:
		xAluI(e, X_XOR, 4, guest(0), in->imm);
		return;
	case SH4_OP_NOT:
		loadGuest(c, RAX, m);
		xNot(e, 4, R(RAX));
		storeGuest(c, n, RAX);
		return;
	case SH4_OP_NEG:
		loadGuest(c, RAX, m);
		xNeg(e, 4, R(RAX));
		storeGuest(c, n, RAX);
		return;
	case SH4_OP_ADDC:
	case SH4_OP_SUBC: {
		int src = srcReg(c, m, RAX);
		xBtI(e, 4, R(RBP), 0);
		xAluRR(e, in->id == SH4_OP_ADDC ? X_ADC : X_SBB, 4, guest(n), src);
		setT(c, index, CC_B);
		return;
	}
	case SH4_OP_NEGC: {
		int src = srcReg(c, m, RCX);
		xAluRR(e, X_XOR, 4, R(RAX), RAX);
		xBtI(e, 4, R(RBP), 0);
		xAluRR(e, X_SBB, 4, R(RAX), src);
		storeGuest(c, n, RAX);
		setT(c, index, CC_B);
		return;
	}
	case SH4_OP_ADDV:
		xAluRR(e, X_ADD, 4, guest(n), srcReg(c, m, RAX));
		setT(c, index, CC_O);
		return;
	case SH4_OP_SUBV:
		xAluRR(e, X_SUB, 4, guest(n), srcReg(c, m, RAX));
		setT(c, index, CC_O);
		return;
	case SH4_OP_CMPEQ:
	case SH4_OP_CMPHS:
	case SH4_OP_CMPGE:
	case SH4_OP_CMPHI:
	case SH4_OP_CMPGT: {
		static const int cc[] = { CC_E, CC_AE, CC_GE, CC_A, CC_G };
		int which = in->id == SH4_OP_CMPEQ ? 0 : in->id == SH4_OP_CMPHS ? 1 : in->id == SH4_OP_CMPGE ? 2 : in->id == SH4_OP_CMPHI ? 3 : 4;
		xAluRR(e, X_CMP, 4, guest(n), srcReg(c, m, RAX));
		setT(c, index, cc[which]);
		return;
	}
	case SH4_OP_CMPPZ:
		xAluI(e, X_CMP, 4, guest(n), 0);
		setT(c, index, CC_GE);
		return;
	case SH4_OP_CMPPL:
		xAluI(e, X_CMP, 4, guest(n), 0);
		setT(c, index, CC_G);
		return;
	case SH4_OP_CMPIM:
		xAluI(e, X_CMP, 4, guest(0), in->imm);
		setT(c, index, CC_E);
		return;
	case SH4_OP_TST:
		xTest(e, 4, guest(n), srcReg(c, m, RAX));
		setT(c, index, CC_E);
		return;
	case SH4_OP_TSTI:
		xTestI(e, 4, guest(0), (uint32_t) in->imm);
		setT(c, index, CC_E);
		return;
	case SH4_OP_CMPSTR: {
		// A byte of Rn ^ Rm that is 0: (x - H'01010101) & ~x & H'80808080 is not 0 exactly then.
		int src = srcReg(c, m, RCX);
		loadGuest(c, RAX, n);
		xAluRR(e, X_XOR, 4, R(RAX), src);
		xLea(e, 4, RCX, M(RAX, -0x01010101));
		xNot(e, 4, R(RAX));
		xAluRR(e, X_AND, 4, R(RAX), RCX);
		xTestI(e, 4, R(RAX), 0x80808080u);
		setT(c, index, CC_NE);
		return;
	}
	case SH4_OP_DT:
		xAluI(e, X_SUB, 4, guest(n), 1);
		setT(c, index, CC_E);
		return;
	case SH4_OP_DIV0S:
		// Q from Rn's top bit, M from Rm's, T = Q ^ M.
		loadGuest(c, RAX, n);
		xShiftI(e, X_SHR, 4, R(RAX), 31);
		loadGuest(c, RCX, m);
		xShiftI(e, X_SHR, 4, R(RCX), 31);
		xMovRR(e, 4, RBP, RAX);
		xAluRR(e, X_XOR, 4, R(RBP), RCX);
		xLoad(e, 4, RDX, M(R15, OFF(cpu.regs.sr)));
		xAluI(e, X_AND, 4, R(RDX), ~(int32_t) (SH4_SR_Q | SH4_SR_M));
		xShiftI(e, X_SHL, 4, R(RAX), 8);
		xAluRR(e, X_OR, 4, R(RDX), RAX);
		xShiftI(e, X_SHL, 4, R(RCX), 9);
		xAluRR(e, X_OR, 4, R(RDX), RCX);
		xStore(e, 4, M(R15, OFF(cpu.regs.sr)), RDX);
		return;
	case SH4_OP_DIV0U:
		xAluI(e, X_AND, 4, M(R15, OFF(cpu.regs.sr)), ~(int32_t) (SH4_SR_Q | SH4_SR_M));
		xAluRR(e, X_XOR, 4, R(RBP), RBP);
		return;
	case SH4_OP_DIV1:
		// Without a branch (Q flips with the data). Rn shifted left through T; then, when Q = M, Rm taken
		// away as Rn + ~Rm + 1, else Rm added: C is then the carry, or no borrow. Folding the
		// interpreter's table, T = out ^ C ^ (Q != M) and the new Q = !T ^ M (out: Rn's old top bit).
		loadGuest(c, RCX, m);
		xAluRR(e, X_XOR, 4, R(RAX), RAX);
		xBtI(e, 4, R(RBP), 0);
		xShiftI(e, X_RCL, 4, guest(n), 1);
		xSetcc(e, CC_B, R(RAX));  // out
		xLoad(e, 4, RDX, M(R15, OFF(cpu.regs.sr)));
		xMovRR(e, 4, RBP, RDX);
		xShiftI(e, X_SHR, 4, R(RBP), 1);
		xAluRR(e, X_XOR, 4, R(RBP), RDX);
		xShiftI(e, X_SHR, 4, R(RBP), 8);
		xAluI(e, X_AND, 4, R(RBP), 1);  // Q != M
		xAluRR(e, X_XOR, 4, R(RAX), RBP);
		xAluI(e, X_XOR, 4, R(RBP), 1);  // Q = M: taken away
		xNeg(e, 4, R(RBP));
		xAluRR(e, X_XOR, 4, R(RCX), RBP);  // Rm or ~Rm
		xNeg(e, 4, R(RBP));  // 0 or 1 again, and C with it
		xAluRR(e, X_ADC, 4, guest(n), RCX);
		xSetcc(e, CC_B, R(RBP));
		xAluRR(e, X_XOR, 4, R(RBP), RAX);  // T
		xMovRR(e, 4, RAX, RDX);
		xShiftI(e, X_SHR, 4, R(RAX), 9);
		xAluRR(e, X_XOR, 4, R(RAX), RBP);
		xAluI(e, X_XOR, 4, R(RAX), 1);
		xAluI(e, X_AND, 4, R(RAX), 1);
		xShiftI(e, X_SHL, 4, R(RAX), 8);
		xAluI(e, X_AND, 4, R(RDX), ~(int32_t) SH4_SR_Q);
		xAluRR(e, X_OR, 4, R(RDX), RAX);
		xStore(e, 4, M(R15, OFF(cpu.regs.sr)), RDX);
		return;
	case SH4_OP_MULL:
		loadGuest(c, RAX, n);
		xImul(e, 4, RAX, guest(m));
		xStore(e, 4, M(R15, OFF(cpu.regs.macl)), RAX);
		return;
	case SH4_OP_MULSW:
	case SH4_OP_MULUW:
		if (in->id == SH4_OP_MULSW) {
			xMovsx(e, RAX, 2, guest(n));
			xMovsx(e, RCX, 2, guest(m));
		} else {
			xMovzx(e, RAX, 2, guest(n));
			xMovzx(e, RCX, 2, guest(m));
		}
		xImul(e, 4, RAX, R(RCX));
		xStore(e, 4, M(R15, OFF(cpu.regs.macl)), RAX);
		return;
	case SH4_OP_DMULS:
	case SH4_OP_DMULU:
		loadGuest(c, RAX, n);
		xMulWide(e, 4, guest(m), in->id == SH4_OP_DMULS);
		xStore(e, 4, M(R15, OFF(cpu.regs.macl)), RAX);
		xStore(e, 4, M(R15, OFF(cpu.regs.mach)), RDX);
		return;
	case SH4_OP_SWAPB:
		loadGuest(c, RAX, m);
		xShiftI(e, X_ROL, 2, R(RAX), 8);
		storeGuest(c, n, RAX);
		return;
	case SH4_OP_SWAPW:
		loadGuest(c, RAX, m);
		xShiftI(e, X_ROL, 4, R(RAX), 16);
		storeGuest(c, n, RAX);
		return;
	case SH4_OP_XTRCT:
		loadGuest(c, RAX, m);
		xShiftI(e, X_SHL, 4, R(RAX), 16);
		loadGuest(c, RCX, n);
		xShiftI(e, X_SHR, 4, R(RCX), 16);
		xAluRR(e, X_OR, 4, R(RAX), RCX);
		storeGuest(c, n, RAX);
		return;
	case SH4_OP_SHAL:
	case SH4_OP_SHLL:
		xShiftI(e, X_SHL, 4, guest(n), 1);
		setT(c, index, CC_B);
		return;
	case SH4_OP_SHAR:
		xShiftI(e, X_SAR, 4, guest(n), 1);
		setT(c, index, CC_B);
		return;
	case SH4_OP_SHLR:
		xShiftI(e, X_SHR, 4, guest(n), 1);
		setT(c, index, CC_B);
		return;
	case SH4_OP_SHLL2:
	case SH4_OP_SHLL8:
	case SH4_OP_SHLL16:
		xShiftI(e, X_SHL, 4, guest(n), in->id == SH4_OP_SHLL2 ? 2 : in->id == SH4_OP_SHLL8 ? 8 : 16);
		return;
	case SH4_OP_SHLR2:
	case SH4_OP_SHLR8:
	case SH4_OP_SHLR16:
		xShiftI(e, X_SHR, 4, guest(n), in->id == SH4_OP_SHLR2 ? 2 : in->id == SH4_OP_SHLR8 ? 8 : 16);
		return;
	case SH4_OP_ROTL:
		xShiftI(e, X_ROL, 4, guest(n), 1);
		setT(c, index, CC_B);
		return;
	case SH4_OP_ROTR:
		xShiftI(e, X_ROR, 4, guest(n), 1);
		setT(c, index, CC_B);
		return;
	case SH4_OP_ROTCL:
	case SH4_OP_ROTCR:
		if (in->id == SH4_OP_ROTCL && index >= c->skipUntil) {
			int pairs = divRun(c, index);
			if (pairs) {
				// (this ROTCL's clocks are counted already, as each of the others' will be)
				c->pending -= in->clocks;
				emitDivRun(c, index, pairs);
				return;
			}
		}
		xBtI(e, 4, R(RBP), 0);
		xShiftI(e, in->id == SH4_OP_ROTCL ? X_RCL : X_RCR, 4, guest(n), 1);
		setT(c, index, CC_B);
		return;
	case SH4_OP_SHAD:
	case SH4_OP_SHLD: {
		// Left by Rm's low 5 bits when Rm >= 0; right by 32 - those bits otherwise, all the way when
		// they are 0.
		bool arithmetic = in->id == SH4_OP_SHAD;
		loadGuest(c, RCX, m);
		xTest(e, 4, R(RCX), RCX);
		uint8_t* right = xJcc(e, CC_S, NULL);
		xShiftCl(e, X_SHL, 4, guest(n));
		uint8_t* done = xJmp(e, NULL);
		patchHere(e, right);
		xNeg(e, 4, R(RCX));
		xAluI(e, X_AND, 4, R(RCX), 31);
		uint8_t* all = xJcc(e, CC_E, NULL);
		xShiftCl(e, arithmetic ? X_SAR : X_SHR, 4, guest(n));
		uint8_t* done2 = xJmp(e, NULL);
		patchHere(e, all);
		if (arithmetic) {
			xShiftI(e, X_SAR, 4, guest(n), 31);
		} else {
			storeGuestImm(c, n, 0);
		}
		patchHere(e, done);
		patchHere(e, done2);
		return;
	}
	default:
		noCode(in);
		return;
	}
}

// The field a load or store through a control or system register moves.
static int32_t systemField(unsigned id) {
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

// An access through the fast map (dc->jitFast) in privileged code: ecx = the address, edx = a store's
// value; a load's result in eax. A misaligned address, or a store to a word compiled code came from,
// goes through the memory routine in the cold code; so does an address the map doesn't hold, whose
// access faults and is made a jump there (backendFastPatch()). Uses rax.
static void emitFastAccess(struct Compiler* c, const struct Inst* in, int kind) {
	struct Emitter* e = &c->e;
	int const size = accessSize(kind);
	if (c->slowCount == (int) (sizeof(c->slow) / sizeof(c->slow[0]))) {
		// (no room for its way out of line: through the routine, with the pending cycles added)
		if (c->pending) {
			xLea(e, 4, R14, M(R14, c->pending));
		}
		xCall(e, memRoutine(c, kind));
		jitRecordSite(c->block, (uint32_t) (e->p - c->block->entry), in->address, in->slot ? in->address - 2 : in->address);
		if (c->pending) {
			xLea(e, 4, R14, M(R14, -c->pending));
		}
		return;
	}
	struct SlowAccess* slow = &c->slow[c->slowCount++];
	slow->in = in;
	slow->kind = kind;
	slow->siteCount = 0;
	slow->pending = c->pending;
	if (size > 1) {
		xTestI(e, 1, R(RCX), (uint32_t) (size - 1));
		slow->sites[slow->siteCount++] = xJcc(e, CC_NE, NULL);
	}
	if (kind >= MEM_STORE32) {
		xMovRR(e, 4, RAX, RCX);
		xShiftI(e, X_SHR, 4, R(RAX), 2);
		xAluI(e, X_AND, 4, R(RAX), c->dc->ramMask >> 2);
		xAluI(e, X_CMP, 1, MI(R15, RAX, 1, OFF(ramCode)), 0);
		slow->sites[slow->siteCount++] = xJcc(e, CC_NE, NULL);
	}
	xLoad(e, 8, RAX, M(R15, OFF(jitFast)));
	slow->access = e->p;
	struct Opnd const at = MI(RAX, RCX, 1, 0);
	switch (kind) {
	case MEM_LOAD32:
		xLoad(e, 4, RAX, at);
		break;
	case MEM_LOADS16:
		xMovsx(e, RAX, 2, at);
		break;
	case MEM_LOADS8:
		xMovsx(e, RAX, 1, at);
		break;
	default:
		xStore(e, accessSize(kind), at, RDX);
		break;
	}
	slow->resume = e->p;
}

// Compiles a load or store: works out the address, calls the shared routine (or takes the inline
// path for the stack), and then writes the result and the base back, so an access that faults
// leaves the registers as they were.
static void emitMem(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int n = in->n;
	int m = in->m;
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
				xAluI(e, X_ADD, 4, M(R15, OFF(utlbSearches)), 1);
			}
			if (in->size == 4) {
				xLoad(e, 4, RAX, M(R15, offset));
			} else {
				xMovsx(e, RAX, 2, M(R15, offset));
			}
		} else {
			flushPending(c);
			xMovI(e, RCX, in->target);
			xCall(e, memRoutine(c, kind));
			jitRecordSite(c->block, (uint32_t) (e->p - c->block->entry), in->address, at);
		}
		storeGuest(c, n, RAX);
		return;
	}
	// The address into ecx, a store's value into edx; base: the register the address comes from.
	int base = -1;
	switch (in->id) {
	case SH4_OP_MOVBS:
	case SH4_OP_MOVWS:
	case SH4_OP_MOVLS:
		base = n;
		loadGuest(c, RCX, n);
		loadGuest(c, RDX, m);
		break;
	case SH4_OP_MOVCAL:
		base = n;
		loadGuest(c, RCX, n);
		loadGuest(c, RDX, 0);
		break;
	case SH4_OP_MOVBL:
	case SH4_OP_MOVWL:
	case SH4_OP_MOVLL:
	case SH4_OP_MOVBP:
	case SH4_OP_MOVWP:
	case SH4_OP_MOVLP:
		base = m;
		loadGuest(c, RCX, m);
		break;
	case SH4_OP_MOVBM:
	case SH4_OP_MOVWM:
	case SH4_OP_MOVLM:
		base = n;
		loadGuest(c, RCX, n);
		xLea(e, 4, RCX, M(RCX, -in->size));
		loadGuest(c, RDX, m);
		break;
	case SH4_OP_STCMGBR:
	case SH4_OP_STSMMACH:
	case SH4_OP_STSMMACL:
	case SH4_OP_STSMPR:
		base = n;
		loadGuest(c, RCX, n);
		xLea(e, 4, RCX, M(RCX, -4));
		xLoad(e, 4, RDX, M(R15, systemField(in->id)));
		break;
	case SH4_OP_LDCMGBR:
	case SH4_OP_LDSMMACH:
	case SH4_OP_LDSMMACL:
	case SH4_OP_LDSMPR:
		base = n;
		loadGuest(c, RCX, n);
		break;
	case SH4_OP_MOVBS4:
	case SH4_OP_MOVWS4:
		base = m;
		loadGuest(c, RCX, m);
		xLea(e, 4, RCX, M(RCX, in->imm));
		loadGuest(c, RDX, 0);
		break;
	case SH4_OP_MOVLS4:
		base = n;
		loadGuest(c, RCX, n);
		xLea(e, 4, RCX, M(RCX, in->imm));
		loadGuest(c, RDX, m);
		break;
	case SH4_OP_MOVBL4:
	case SH4_OP_MOVWL4:
	case SH4_OP_MOVLL4:
		base = m;
		loadGuest(c, RCX, m);
		xLea(e, 4, RCX, M(RCX, in->imm));
		break;
	case SH4_OP_MOVBS0:
	case SH4_OP_MOVWS0:
	case SH4_OP_MOVLS0:
		loadGuest(c, RCX, n);
		xLea(e, 4, RCX, MI(RCX, hostReg[0], 1, 0));
		loadGuest(c, RDX, m);
		break;
	case SH4_OP_MOVBL0:
	case SH4_OP_MOVWL0:
	case SH4_OP_MOVLL0:
		loadGuest(c, RCX, m);
		xLea(e, 4, RCX, MI(RCX, hostReg[0], 1, 0));
		break;
	case SH4_OP_MOVBSG:
	case SH4_OP_MOVWSG:
	case SH4_OP_MOVLSG:
		xLoad(e, 4, RCX, M(R15, OFF(cpu.regs.gbr)));
		xLea(e, 4, RCX, M(RCX, in->imm));
		loadGuest(c, RDX, 0);
		break;
	default:
		// MOVBLG, MOVWLG, MOVLLG
		xLoad(e, 4, RCX, M(R15, OFF(cpu.regs.gbr)));
		xLea(e, 4, RCX, M(RCX, in->imm));
		break;
	}
	if (fast) {
		emitFastAccess(c, in, kind);
	} else if (base == 15 && in->size == 4 && !c->block->user && !c->mmu) {
		// Through the stack pointer, which points into RAM: inline when it lands there aligned and,
		// for a store, misses compiled code; otherwise through the memory routine out of line.
		struct SlowAccess* slow = &c->slow[c->slowCount++];
		slow->in = in;
		slow->kind = kind;
		slow->siteCount = 0;
		slow->access = NULL;
		slow->pending = c->pending;
		emitRamGuard(e, 4, slow->sites, &slow->siteCount);
		xMovRR(e, 4, RAX, RCX);
		xAluI(e, X_AND, 4, R(RAX), c->dc->ramMask & ~3u);
		if (!in->load) {
			xShiftI(e, X_SHR, 4, R(RAX), 2);
			xAluI(e, X_CMP, 1, MI(R15, RAX, 1, OFF(ramCode)), 0);
			slow->sites[slow->siteCount++] = xJcc(e, CC_NE, NULL);
			xMovRR(e, 4, RAX, RCX);
			xAluI(e, X_AND, 4, R(RAX), c->dc->ramMask & ~3u);
			xStore(e, 4, MI(R15, RAX, 1, OFF(ram)), RDX);
		} else {
			xLoad(e, 4, RAX, MI(R15, RAX, 1, OFF(ram)));
		}
		slow->resume = e->p;
	} else {
		xCall(e, memRoutine(c, kind));
		jitRecordSite(c->block, (uint32_t) (e->p - c->block->entry), in->address, at);
	}
	// What the instruction writes back, after the access.
	switch (in->id) {
	case SH4_OP_MOVBL:
	case SH4_OP_MOVWL:
	case SH4_OP_MOVLL:
	case SH4_OP_MOVLL4:
	case SH4_OP_MOVBL0:
	case SH4_OP_MOVWL0:
	case SH4_OP_MOVLL0:
		storeGuest(c, n, RAX);
		break;
	case SH4_OP_MOVBL4:
	case SH4_OP_MOVWL4:
	case SH4_OP_MOVBLG:
	case SH4_OP_MOVWLG:
	case SH4_OP_MOVLLG:
		storeGuest(c, 0, RAX);
		break;
	case SH4_OP_MOVBP:
	case SH4_OP_MOVWP:
	case SH4_OP_MOVLP:
		if (n != m) {
			xAluI(e, X_ADD, 4, guest(m), in->size);
		}
		storeGuest(c, n, RAX);
		break;
	case SH4_OP_MOVBM:
	case SH4_OP_MOVWM:
	case SH4_OP_MOVLM:
	case SH4_OP_STCMGBR:
	case SH4_OP_STSMMACH:
	case SH4_OP_STSMMACL:
	case SH4_OP_STSMPR:
		xAluI(e, X_SUB, 4, guest(n), in->size);
		break;
	case SH4_OP_LDCMGBR:
	case SH4_OP_LDSMMACH:
	case SH4_OP_LDSMMACL:
	case SH4_OP_LDSMPR:
		xStore(e, 4, M(R15, systemField(in->id)), RAX);
		xAluI(e, X_ADD, 4, guest(n), 4);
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
	xMovI(e, RSI, in->opcode | (uint32_t) in->id << 16);
	xMovI(e, RDX, in->address | in->slot);
	callHelper(c, jitHelperExecute);
	xAluI(e, X_CMP, 4, R(RAX), -1);
	xJcc(e, CC_NE, c->jit->dispatchKey);
}

// The FPU's register fields in the CPU state.
#define FR(n) (OFF(cpu.regs.fr) + 4 * (n))
#define XF(n) (OFF(cpu.regs.xf) + 4 * (n))

// Where FMOV's register n is with FPSCR.SZ set: DRn's first half for an even n, XDn's for an odd one.
static int32_t pairField(int n) {
	return n & 1 ? XF(n & 14) : FR(n & 14);
}

// An FPU access's address into ecx: FMOV's @Rm, @Rm+, @(R0,Rm), @Rn, @-Rn (less size) or @(R0,Rn).
static void fpuAddress(struct Compiler* c, const struct Inst* in, int size) {
	struct Emitter* e = &c->e;
	switch (in->id) {
	case SH4_OP_FMOVLD:
	case SH4_OP_FMOVLDP:
		loadGuest(c, RCX, in->m);
		break;
	case SH4_OP_FMOVLD0:
		loadGuest(c, RCX, in->m);
		xLea(e, 4, RCX, MI(RCX, hostReg[0], 1, 0));
		break;
	case SH4_OP_FMOVST:
		loadGuest(c, RCX, in->n);
		break;
	case SH4_OP_FMOVSTM:
		loadGuest(c, RCX, in->n);
		xLea(e, 4, RCX, M(RCX, -size));
		break;
	default:  // FMOVST0
		loadGuest(c, RCX, in->n);
		xLea(e, 4, RCX, MI(RCX, hostReg[0], 1, 0));
		break;
	}
}

// One 32-bit FPU load or store through the memory routine: to or from the field at offset (the address
// in ecx, plus 4 for a pair's second half).
static void fpuAccess(struct Compiler* c, const struct Inst* in, int32_t field, int plus) {
	struct Emitter* e = &c->e;
	if (plus) {
		xLea(e, 4, RCX, M(RCX, plus));
	}
	if (!in->load) {
		xLoad(e, 4, RDX, M(R15, field));
	}
	if (usesFast(c)) {
		emitFastAccess(c, in, in->load ? MEM_LOAD32 : MEM_STORE32);
	} else {
		xCall(e, memRoutine(c, in->load ? MEM_LOAD32 : MEM_STORE32));
		jitRecordSite(c->block, (uint32_t) (e->p - c->block->entry), in->address, in->slot ? in->address - 2 : in->address);
	}
	if (in->load) {
		xStore(e, 4, M(R15, field), RAX);
	}
}

// What an FPU load or store does to its address register afterwards.
static void fpuWriteBack(struct Compiler* c, const struct Inst* in, int size) {
	if (in->id == SH4_OP_FMOVLDP) {
		xAluI(&c->e, X_ADD, 4, guest(in->m), size);
	} else if (in->id == SH4_OP_FMOVSTM) {
		xAluI(&c->e, X_SUB, 4, guest(in->n), size);
	}
}

// An FPU move, compiled (I_FPU). Its clocks are counted on the compiled path; the other path is
// emitExecute()'s, where sh4Execute() counts them.
// The FPU arithmetic compiled code does itself: FNEG and FABS always; FADD, FSUB and FMUL in single
// precision of two normal numbers to a normal number (an add's exponents at most 29 apart, so that
// the sum is exact as a double), and FCMP/EQ and FCMP/GT of two numbers that are neither NaNs nor
// denormalized, the FPSCR it was compiled with (rounding, precision, enables) still being FPSCR's.
// Anything else jumps to fail, for the instruction's helper. Returns false if it emitted nothing.
static bool fpuNative(struct Compiler* c, const struct Inst* in, uint8_t** fail, int* failCount) {
	struct Emitter* e = &c->e;
	int n = in->n, m = in->m;
	uint32_t fpscr = c->dc->cpu.regs.fpscr, mask;
	switch (in->id) {
	case SH4_OP_FNEG:
		xAluI(e, X_XOR, 4, M(R15, FR(n)), (int32_t) 0x80000000);
		return true;
	case SH4_OP_FABS:
		xAluI(e, X_AND, 4, M(R15, FR(n)), 0x7FFFFFFF);
		return true;
	case SH4_OP_FCMPEQ:
	case SH4_OP_FCMPGT:
		mask = SH4_FPSCR_PR;
		break;
	case SH4_OP_FTRC:
		mask = SH4_FPSCR_PR;
		break;
	case SH4_OP_FADD:
	case SH4_OP_FSUB:
	case SH4_OP_FMUL:
		if (c->dc->leanFloat) {
			mask = SH4_FPSCR_PR;
			break;
		}
		mask = SH4_FPSCR_PR | SH4_FPSCR_RM | 0x1Fu << SH4_FPSCR_ENABLE_SHIFT;
		if ((fpscr & SH4_FPSCR_RM) > 1) {
			return false;
		}
		break;
	case SH4_OP_FDIV:
	case SH4_OP_FMAC:
	case SH4_OP_FSQRT:
	case SH4_OP_FSRRA:
		if (!c->dc->leanFloat) {
			return false;
		}
		mask = SH4_FPSCR_PR;
		break;
	default:
		return false;  // FIPR and FTRV, Balanced or not, by their helpers
	}
	if (fpscr & mask & ~(uint32_t) SH4_FPSCR_RM) {
		return false;  // double precision or an exception enabled
	}
	if (mask == SH4_FPSCR_PR) {
		xTestI(e, 4, M(R15, OFF(cpu.regs.fpscr)), SH4_FPSCR_PR);
	} else {
		xLoad(e, 4, RAX, M(R15, OFF(cpu.regs.fpscr)));
		xAluI(e, X_AND, 4, R(RAX), (int32_t) mask);
		xAluI(e, X_CMP, 4, R(RAX), (int32_t) (fpscr & mask));
	}
	fail[(*failCount)++] = xJcc(e, CC_NE, NULL);
	if (in->id == SH4_OP_FTRC) {
		// as the a64 backend's: in range, toward zero into FPUL, the cause cleared
		xLoad(e, 4, RAX, M(R15, FR(n)));
		xMovRR(e, 4, RCX, RAX);
		xAluI(e, X_AND, 4, R(RCX), 0x7FFFFFFF);
		xMovRR(e, 4, RDX, RAX);
		xShiftI(e, X_SHR, 4, R(RDX), 31);
		xAluI(e, X_ADD, 4, R(RDX), 0x4EFFFFFF);
		xAluRR(e, X_CMP, 4, R(RCX), RDX);
		fail[(*failCount)++] = xJcc(e, CC_A, NULL);
		xMovToXmm(e, 4, 0, RAX);
		xCvttss2si(e, RAX, 0);
		xStore(e, 4, M(R15, OFF(cpu.regs.fpul)), RAX);
		xAluI(e, X_AND, 4, M(R15, OFF(cpu.regs.fpscr)), ~(0x3F << SH4_FPSCR_CAUSE_SHIFT));
		return true;
	}
	if (c->dc->leanFloat && in->id != SH4_OP_FCMPEQ && in->id != SH4_OP_FCMPGT) {
		// Balanced float, as sh4FpuOp() does it: the host's single precision, nothing else
		xLoad(e, 4, RAX, M(R15, FR(n)));
		xMovToXmm(e, 4, 0, RAX);
		if (in->id == SH4_OP_FSQRT) {
			xSseS(e, 0x51, 0, 0);
		} else if (in->id == SH4_OP_FSRRA) {
			xSseS(e, 0x51, 0, 0);  // 1 over the square root
			xMovI(e, RAX, 0x3F800000);
			xMovToXmm(e, 4, 1, RAX);
			xSseS(e, X_DIVSD, 1, 0);
			xMovFromXmm(e, 4, RAX, 1);
			xStore(e, 4, M(R15, FR(n)), RAX);
			return true;
		} else {
			xLoad(e, 4, RAX, M(R15, FR(m)));
			xMovToXmm(e, 4, 1, RAX);
			if (in->id == SH4_OP_FMAC) {
				xLoad(e, 4, RAX, M(R15, FR(0)));
				xMovToXmm(e, 4, 2, RAX);
				xSseS(e, X_MULSD, 2, 1);  // FR0 * FRm, then + FRn
				xSseS(e, X_ADDSD, 2, 0);
				xMovFromXmm(e, 4, RAX, 2);
				xStore(e, 4, M(R15, FR(n)), RAX);
				return true;
			}
			xSseS(e, in->id == SH4_OP_FADD ? X_ADDSD : in->id == SH4_OP_FSUB ? X_SUBSD : in->id == SH4_OP_FMUL ? X_MULSD : X_DIVSD, 0, 1);
		}
		xMovFromXmm(e, 4, RAX, 0);
		xStore(e, 4, M(R15, FR(n)), RAX);
		return true;
	}
	if (in->id == SH4_OP_FCMPEQ || in->id == SH4_OP_FCMPGT) {
		// each as an integer that orders as the number does: its magnitude, negated if negative
		for (int i = 0; i < 2; ++i) {
			int key = i ? RCX : RDX;
			xLoad(e, 4, RAX, M(R15, FR(i ? m : n)));
			xMovRR(e, 4, key, RAX);
			xAluI(e, X_AND, 4, R(key), 0x7FFFFFFF);
			xAluI(e, X_CMP, 4, R(key), 0x7F800000);
			fail[(*failCount)++] = xJcc(e, CC_A, NULL);  // a NaN
			xLea(e, 4, RAX, M(key, -1));
			xAluI(e, X_CMP, 4, R(RAX), 0x7FFFFF);
			fail[(*failCount)++] = xJcc(e, CC_B, NULL);  // denormalized
			xLoad(e, 4, RAX, M(R15, FR(i ? m : n)));
			xShiftI(e, X_SAR, 4, R(RAX), 31);
			xAluRR(e, X_XOR, 4, R(key), RAX);
			xAluRR(e, X_SUB, 4, R(key), RAX);
		}
		xAluI(e, X_AND, 4, M(R15, OFF(cpu.regs.fpscr)), ~(0x3F << SH4_FPSCR_CAUSE_SHIFT));
		xAluRR(e, X_CMP, 4, R(RDX), RCX);
		xSetcc(e, in->id == SH4_OP_FCMPEQ ? CC_E : CC_G, R(RBP));
		return true;
	}
	xLoad(e, 4, RAX, M(R15, FR(n)));
	xLoad(e, 4, RCX, M(R15, FR(m)));
	if (in->id == SH4_OP_FSUB) {
		xAluI(e, X_XOR, 4, R(RCX), (int32_t) 0x80000000);
	}
	xMovToXmm(e, 4, 0, RAX);
	xMovToXmm(e, 4, 1, RCX);
	xShiftI(e, X_SHR, 4, R(RAX), 23);
	xAluI(e, X_AND, 4, R(RAX), 0xFF);
	xShiftI(e, X_SHR, 4, R(RCX), 23);
	xAluI(e, X_AND, 4, R(RCX), 0xFF);
	for (int i = 0; i < 2; ++i) {
		xLea(e, 4, RDX, M(i ? RCX : RAX, -1));
		xAluI(e, X_CMP, 4, R(RDX), 253);
		fail[(*failCount)++] = xJcc(e, CC_A, NULL);  // not a normal number
	}
	if (in->id != SH4_OP_FMUL) {
		xAluRR(e, X_SUB, 4, R(RAX), RCX);
		xAluI(e, X_ADD, 4, R(RAX), 29);
		xAluI(e, X_CMP, 4, R(RAX), 58);
		fail[(*failCount)++] = xJcc(e, CC_A, NULL);
	}
	xCvtss2sd(e, 0, 0);
	xCvtss2sd(e, 1, 1);
	xSseD(e, in->id == SH4_OP_FMUL ? X_MULSD : X_ADDSD, 0, 1);  // FSUB's FRm was negated above
	// the exact result in xmm0; rounded to the nearest single in eax, which must be a normal number
	xCvtsd2ss(e, 1, 0);
	xMovFromXmm(e, 4, RAX, 1);
	xMovRR(e, 4, RDX, RAX);
	xShiftI(e, X_SHR, 4, R(RDX), 23);
	xAluI(e, X_AND, 4, R(RDX), 0xFF);
	xAluI(e, X_SUB, 4, R(RDX), 1);
	xAluI(e, X_CMP, 4, R(RDX), 253);
	fail[(*failCount)++] = xJcc(e, CC_A, NULL);
	// inexact if it differs from the exact result; rounded away from zero if its magnitude is larger
	xCvtss2sd(e, 1, 1);
	xMovFromXmm(e, 8, RCX, 1);
	xMovFromXmm(e, 8, RDX, 0);
	xShiftI(e, X_SHL, 8, R(RCX), 1);
	xShiftI(e, X_SHL, 8, R(RDX), 1);
	xAluRR(e, X_CMP, 8, R(RCX), RDX);
	xSetcc(e, CC_A, R(RCX));
	xSetcc(e, CC_NE, R(RDX));
	xMovzx(e, RCX, 1, R(RCX));
	xMovzx(e, RDX, 1, R(RDX));
	if (fpscr & SH4_FPSCR_RM) {
		// toward zero: one less in magnitude, which may leave the normal numbers
		xAluRR(e, X_SUB, 4, R(RAX), RCX);
		xTestI(e, 4, R(RAX), 0x7F800000);
		fail[(*failCount)++] = xJcc(e, CC_E, NULL);
	}
	xStore(e, 4, M(R15, FR(n)), RAX);
	// FPSCR: the cause cleared, then inexact's cause and flag if it was
	xLea(e, 4, RAX, MI(RDX, RDX, 1, 0));
	xShiftI(e, X_SHL, 4, R(RDX), SH4_FPSCR_CAUSE_SHIFT);
	xShiftI(e, X_SHL, 4, R(RAX), SH4_FPSCR_FLAG_SHIFT - 1);
	xAluRR(e, X_OR, 4, R(RAX), RDX);
	xLoad(e, 4, RCX, M(R15, OFF(cpu.regs.fpscr)));
	xAluI(e, X_AND, 4, R(RCX), ~(0x3F << SH4_FPSCR_CAUSE_SHIFT));
	xAluRR(e, X_OR, 4, R(RCX), RAX);
	xStore(e, 4, M(R15, OFF(cpu.regs.fpscr)), RCX);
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
		loadGuest(c, RAX, in->n);
		xShiftI(e, X_SHR, 4, R(RAX), 26);
		xAluI(e, X_CMP, 4, R(RAX), 0x38);
		send = xJcc(e, CC_E, NULL);
	} else if (!c->fdClear) {
		xTestI(e, 4, M(R15, OFF(cpu.regs.sr)), SH4_SR_FD);
		slow[slowCount++] = xJcc(e, CC_NE, NULL);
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
	uint8_t* done[4];
	int doneCount = 0;
	switch (in->id) {
	case SH4_OP_PREF:
		break;
	case SH4_OP_FLDI0:
	case SH4_OP_FLDI1:
		xStoreI(e, 4, M(R15, FR(n)), in->id == SH4_OP_FLDI1 ? 0x3F800000 : 0);
		break;
	case SH4_OP_FLDS:
		xLoad(e, 4, RAX, M(R15, FR(n)));
		xStore(e, 4, M(R15, OFF(cpu.regs.fpul)), RAX);
		break;
	case SH4_OP_FSTS:
		xLoad(e, 4, RAX, M(R15, OFF(cpu.regs.fpul)));
		xStore(e, 4, M(R15, FR(n)), RAX);
		break;
	case SH4_OP_LDSFPUL:
		loadGuest(c, RAX, n);
		xStore(e, 4, M(R15, OFF(cpu.regs.fpul)), RAX);
		break;
	case SH4_OP_STSFPUL:
		xLoad(e, 4, RAX, M(R15, OFF(cpu.regs.fpul)));
		storeGuest(c, n, RAX);
		break;
	case SH4_OP_FRCHG:
		// the banks swapped, FR flipped
		for (int i = 0; i < 16; i += 2) {
			xLoad(e, 8, RAX, M(R15, FR(i)));
			xLoad(e, 8, RCX, M(R15, XF(i)));
			xStore(e, 8, M(R15, FR(i)), RCX);
			xStore(e, 8, M(R15, XF(i)), RAX);
		}
		xAluI(e, X_XOR, 4, M(R15, OFF(cpu.regs.fpscr)), SH4_FPSCR_FR);
		break;
	case SH4_OP_FSCHG:
		xAluI(e, X_XOR, 4, M(R15, OFF(cpu.regs.fpscr)), SH4_FPSCR_SZ);
		break;
	case SH4_OP_FMOV:
	case SH4_OP_FMOVLD:
	case SH4_OP_FMOVLD0:
	case SH4_OP_FMOVLDP:
	case SH4_OP_FMOVST:
	case SH4_OP_FMOVSTM:
	case SH4_OP_FMOVST0: {
		// FMOV, by FPSCR.SZ: one register or a pair
		xTestI(e, 4, M(R15, OFF(cpu.regs.fpscr)), SH4_FPSCR_SZ);
		uint8_t* pair = xJcc(e, CC_NE, NULL);
		if (in->id == SH4_OP_FMOV) {
			xLoad(e, 4, RAX, M(R15, FR(m)));
			xStore(e, 4, M(R15, FR(n)), RAX);
		} else {
			fpuAddress(c, in, 4);
			fpuAccess(c, in, in->load ? FR(n) : FR(m), 0);
			fpuWriteBack(c, in, 4);
		}
		done[doneCount++] = xJmp(e, NULL);
		patchHere(e, pair);
		if (in->id == SH4_OP_FMOV) {
			xLoad(e, 8, RAX, M(R15, pairField(m)));
			xStore(e, 8, M(R15, pairField(n)), RAX);
		} else if (c->mmu) {
			// (with MMUCR.AT set, the exact CPU's: it makes one UTLB search for the pair, which two
			// accesses here would count twice)
			lateAdd = post - (int) in->clocks;
			late[lateCount++] = xJmp(e, NULL);
		} else {
			// a pair is two longwords, the even register's first; an address that isn't a multiple
			// of 8 is the exact CPU's address error
			fpuAddress(c, in, 8);
			xTestI(e, 1, R(RCX), 7);
			lateAdd = post - (int) in->clocks;
			late[lateCount++] = xJcc(e, CC_NE, NULL);
			int32_t field = in->load ? pairField(n) : pairField(m);
			fpuAccess(c, in, field, 0);
			fpuAddress(c, in, 8);
			fpuAccess(c, in, field + 4, 4);
			fpuWriteBack(c, in, 8);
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
				xLea(e, 4, R14, M(R14, -in->clocks));
			}
			emitExecute(c, in);
			break;
		}
		spill(c);
		xMovI(e, RSI, in->opcode);
		xMovI(e, RDX, in->address);
		callHelper(c, dcJitFpuHelper(in->id));
		xAluI(e, X_CMP, 4, R(RAX), -1);
		xJcc(e, CC_NE, c->jit->dispatchKey);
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

// An FpuSlow, in the cold code (nothing pending, T in its register)
static void emitFpuSlow(struct Compiler* c, const struct FpuSlow* s) {
	struct Emitter* e = &c->e;
	const struct Inst* in = s->in;
	for (int i = 0; i < s->siteCount; ++i) {
		patchHere(e, s->sites[i]);
	}
	if (s->add) {
		xLea(e, 4, R14, M(R14, s->add));
	}
	spill(c);
	if (s->helper) {
		// (the store queue's helper takes a delay slot's as the exact CPU does)
		xMovI(e, RSI, in->opcode);
		xMovI(e, RDX, in->address | (s->helper == (const void*) jitHelperPref ? in->slot : 0));
		callHelper(c, s->helper);
	} else {
		xMovI(e, RSI, in->opcode | (uint32_t) in->id << 16);
		xMovI(e, RDX, in->address | in->slot);
		callHelper(c, jitHelperExecute);
	}
	xAluI(e, X_CMP, 4, R(RAX), -1);
	xJcc(e, CC_NE, c->jit->dispatchKey);
	if (s->take) {
		xLea(e, 4, R14, M(R14, -s->take));
	}
	xJmp(e, s->resume);
}

// An instruction left to the exact CPU: it runs it, and any after it that compiled code can't, and
// compiled code goes on where it got to.
static void emitStepExit(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	spill(c);
	xMovI(e, RSI, in->address);
	callHelper(c, jitHelperStepOne);
	xAluI(e, X_CMP, 4, R(RAX), -1);
	uint8_t* leave = xJcc(e, CC_E, NULL);
	xJmp(e, c->jit->dispatchKey);
	patchHere(e, leave);
	xStoreI(e, 4, M(R15, OFF(exitReason)), EXIT_EXACT);
	xJmp(e, c->jit->exitRoutine);
}

// An instruction that writes SR, run by the exact CPU. Compiled code continues after it, in the mode
// it leaves, unless the exact CPU has to take over.
static void emitSystem(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	spill(c);
	xMovI(e, RSI, in->opcode);
	xMovI(e, RDX, in->address);
	callHelper(c, jitHelperSystem);
	xAluI(e, X_CMP, 4, R(RAX), (int32_t) JIT_EXACT);
	uint8_t* exact = xJcc(e, CC_E, NULL);
	xJmp(e, c->jit->dispatchKey);
	patchHere(e, exact);
	xStoreI(e, 4, M(R15, OFF(exitReason)), EXIT_EXACT);
	xJmp(e, c->jit->exitRoutine);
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
	return slot->kind == I_EXEC || slot->kind == I_FPU || flagWrites(slot);  // FCMP writes T
}

static void emitIndirect(struct Compiler* c, bool user);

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
		xLea(e, 4, R14, M(R14, 1));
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
			xStore(e, 4, M(R15, OFF(jitT)), RBP);
		}
		emitSlot(c, index + 1);
		clobberFlags(c);
		flushPending(c);
		uint8_t* taken;
		bool ifT = in->id == SH4_OP_BTS;
		if (kept) {
			xAluI(e, X_CMP, 4, M(R15, OFF(jitT)), 0);
			taken = xJcc(e, ifT ? CC_NE : CC_E, NULL);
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
			xLoad(e, 4, RAX, M(R15, OFF(cpu.regs.pr)));
			xStore(e, 4, M(R15, OFF(jitPr)), RAX);
			xStoreI(e, 4, M(R15, OFF(cpu.regs.pr)), in->address + 4);
		}
		emitSlot(c, index + 1);
		clobberFlags(c);
		flushPending(c);
		emitIdleMark(c, in->target);
		emitLinkTo(c, in->target);
		return;
	default: {
		// BRAF, BSRF, JMP, JSR, RTS
		switch (in->id) {
		case SH4_OP_BRAF:
		case SH4_OP_BSRF:
			loadGuest(c, RAX, in->n);
			xLea(e, 4, RAX, M(RAX, (int32_t) (in->address + 4)));
			break;
		case SH4_OP_RTS:
			xLoad(e, 4, RAX, M(R15, OFF(cpu.regs.pr)));
			break;
		default:
			loadGuest(c, RAX, in->n);
			break;
		}
		xStore(e, 4, M(R15, OFF(jitTarget)), RAX);
		if (in->id == SH4_OP_BSRF || in->id == SH4_OP_JSR) {
			xLoad(e, 4, RAX, M(R15, OFF(cpu.regs.pr)));
			xStore(e, 4, M(R15, OFF(jitPr)), RAX);
			xStoreI(e, 4, M(R15, OFF(cpu.regs.pr)), in->address + 4);
		}
		emitSlot(c, index + 1);
		clobberFlags(c);
		flushPending(c);
		xLoad(e, 4, RAX, M(R15, OFF(jitTarget)));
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
	}
	if (c->careful) {
		// Enters here between instructions, with T in ebp and nothing pending.
		c->block->entries[index] = c->e.p;
		emitCheck(c, index, ownCost(c, index));
	} else if (c->checkpoint[index]) {
		emitCheck(c, index, ahead(c, index));
	}
	emitOne(c, in, index);
	if (in->kind == I_SYSTEM || in->kind == I_EXEC || in->kind == I_STEP) {
		c->fdClear = false;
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
	xAluI(e, X_CMP, 4, M(R15, OFF(idleMark)), (int32_t) blockKey(c->insts[0].address, c->block->user));
	again[count++] = xJcc(e, CC_NE, NULL);
	xLoad(e, 4, RAX, M(R15, OFF(eventRuns)));
	xAluRM(e, X_CMP, 4, RAX, M(R15, OFF(idleRuns)));
	again[count++] = xJcc(e, CC_NE, NULL);
	xLoad(e, 8, RAX, M(R15, OFF(cpu.nextEvent)));
	xAluRM(e, X_CMP, 8, RAX, M(R15, OFF(idleNext)));
	again[count++] = xJcc(e, CC_NE, NULL);
	// The loads through registers: from RAM or the boot ROM, which nothing but stores and DMA
	// changes.
	for (int i = 0; i < c->idleLoadCount; ++i) {
		int base = c->idleLoads[i].base;
		if (base == 16) {
			xLoad(e, 4, RDX, M(R15, OFF(cpu.regs.gbr)));
		} else {
			loadGuest(c, RDX, base);
		}
		xLea(e, 4, RDX, M(RDX, c->idleLoads[i].offset));
		xAluI(e, X_CMP, 4, R(RDX), (int32_t) 0xE0000000);
		again[count++] = xJcc(e, CC_AE, NULL);
		xMovRR(e, 4, RAX, RDX);
		xAluI(e, X_AND, 4, R(RAX), 0x1C000000);
		xAluI(e, X_CMP, 4, R(RAX), 0x0C000000);
		uint8_t* ram = xJcc(e, CC_E, NULL);
		xTestI(e, 4, R(RDX), 0x1FE00000);
		again[count++] = xJcc(e, CC_NE, NULL);
		patchHere(e, ram);
	}
	// ecx = one time round, eax = the cycles before the next event minus one.
	xMovRR(e, 4, RCX, R14);
	xAluRM(e, X_SUB, 4, RCX, M(R15, OFF(idleCycles)));
	again[count++] = xJcc(e, CC_LE, NULL);
	xMovRR(e, 4, RAX, R14);
	xNot(e, 4, R(RAX));
	xTest(e, 4, R(RAX), RAX);
	again[count++] = xJcc(e, CC_S, NULL);
	xAluRR(e, X_XOR, 4, R(RDX), RDX);
	xDiv(e, 4, R(RCX));
	xImul(e, 4, RAX, R(RCX));
	xAluRR(e, X_ADD, 4, R(R14), RAX);
	for (int i = 0; i < count; ++i) {
		patchHere(e, again[i]);
	}
	xStoreI(e, 4, M(R15, OFF(idleMark)), 0);
	xStore(e, 4, M(R15, OFF(idleCycles)), R14);
	xLoad(e, 4, RAX, M(R15, OFF(eventRuns)));
	xStore(e, 4, M(R15, OFF(idleRuns)), RAX);
	xLoad(e, 8, RAX, M(R15, OFF(cpu.nextEvent)));
	xStore(e, 8, M(R15, OFF(idleNext)), RAX);
}

// An idle loop's head (jitIsIdleHead): once events have run since the run loop last looked at it,
// it leaves for the run loop to look again.
static void emitIdleHead(struct Compiler* c) {
	struct Emitter* e = &c->e;
	xLoad(e, 4, RAX, M(R15, OFF(eventRuns)));
	xAluRM(e, X_CMP, 4, RAX, M(R15, OFF(idleHeadRuns)));
	uint8_t* same = xJcc(e, CC_E, NULL);
	xStoreI(e, 4, M(R15, OFF(exitPc)), blockKey(c->insts[0].address, c->block->user));
	xStoreI(e, 4, M(R15, OFF(exitReason)), EXIT_LOOKUP);
	xJmp(e, c->jit->exitRoutine);
	patchHere(e, same);
}

// An indirect branch to the address in eax: emitDispatchPc() and emitDispatchKey() at the branch's
// own site, so that each indirect branch has its own jump for the host to predict; what isn't plain
// (an odd address, or in user mode one above H'7FFFFFFF) goes to the shared ones.
static void emitIndirect(struct Compiler* c, bool user) {
	struct Emitter* e = &c->e;
	xTestI(e, 4, R(RAX), user ? (int32_t) 0x80000001u : 1);
	uint8_t* plain = xJcc(e, CC_E, NULL);
	xJmp(e, user ? c->jit->dispatchUser : c->jit->dispatchPrivileged);
	patchHere(e, plain);
	if (user) {
		xAluI(e, X_OR, 4, R(RAX), 1);
	}
	xMovRR(e, 4, RDX, RAX);
	xShiftI(e, X_SHR, 4, R(RDX), 13);
	xAluRR(e, X_XOR, 4, R(RDX), RAX);
	xAluI(e, X_AND, 4, R(RDX), LOOKUP_SIZE - 1);
	xShiftI(e, X_SHL, 4, R(RDX), 4);
	xLoad(e, 8, RCX, M(R15, OFF(lookup)));
	xAluRM(e, X_CMP, 4, RAX, MI(RCX, RDX, 1, 0));
	uint8_t* miss = xJcc(e, CC_NE, NULL);
	xJmpM(e, MI(RCX, RDX, 1, 8));
	patchHere(e, miss);
	xJmp(e, c->jit->lookupMiss);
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
	analyze(&c);
	c.idleExit = idleExit(&c);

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
		if (slow->pending) {
			xLea(e, 4, R14, M(R14, slow->pending));
		}
		xCall(e, memRoutine(&c, slow->kind));
		jitRecordSite(block, (uint32_t) (e->p - block->entry), in->address, in->slot ? in->address - 2 : in->address);
		if (slow->pending) {
			xLea(e, 4, R14, M(R14, -slow->pending));
		}
		xJmp(e, slow->resume);
	}
	for (int i = 0; i < c.fpuSlowCount; ++i) {
		emitFpuSlow(&c, &c.fpuSlow[i]);
	}
	for (int i = 0; i < c.stubCount; ++i) {
		struct Stub* stub = &c.stubs[i];
		patchHere(e, stub->site);
		if (stub->pending) {
			xLea(e, 4, R14, M(R14, stub->pending));
		}
		if (!block->careful) {
			// Continues in the careful copy from the same instruction, once there is one.
			struct Link* link = &c.links[c.linkCount];
			c.linkSites[c.linkCount++] = xJmp(e, NULL);
			link->targetKey = blockKey(stub->pc, block->user);
			link->careful = true;
			link->index = stub->index;
			link->from = block;
			continue;
		}
		// The events due at this boundary run here; then compiled code goes on, or the exact CPU
		// takes an interrupt, or compiled code leaves.
		xCall(e, jit->spillRoutine);
		xMovRR(e, 8, RDI, R15);
		xMovI64(e, RSI, (uint64_t) (uintptr_t) block);
		callAbs(e, jitHelperCareful);
		xCall(e, jit->reloadRoutine);
		xAluI(e, X_CMP, 4, R(RAX), CAREFUL_RUN);
		xJcc(e, CC_E, stub->resume);
		xAluI(e, X_CMP, 4, R(RAX), CAREFUL_LEAVE);
		uint8_t* leaveHere = xJcc(e, CC_E, NULL);
		// The exact CPU runs the instruction with the interrupt before it; compiled code continues
		// after it, here if the copy is still there.
		xCall(e, jit->spillRoutine);
		xMovRR(e, 8, RDI, R15);
		xMovI(e, RSI, stub->pc);
		callAbs(e, jitHelperStepOne);
		xCall(e, jit->reloadRoutine);
		xAluI(e, X_CMP, 4, R(RAX), -1);
		uint8_t* leave = xJcc(e, CC_E, NULL);
		int following = stub->index + 1;
		if (following < count && !insts[following].slot && !isTerminator(&insts[stub->index])) {
			xAluI(e, X_CMP, 4, R(RAX), (int32_t) blockKey(insts[following].address, block->user));
			uint8_t* elsewhere = xJcc(e, CC_NE, NULL);
			xMovI64(e, RCX, (uint64_t) (uintptr_t) &block->valid);
			xAluI(e, X_CMP, 1, M(RCX, 0), 0);
			uint8_t* gone = xJcc(e, CC_E, NULL);
			xJmp(e, block->entries[following]);
			patchHere(e, elsewhere);
			patchHere(e, gone);
		}
		xJmp(e, jit->dispatchKey);
		patchHere(e, leave);
		xStoreI(e, 4, M(R15, OFF(exitReason)), EXIT_EXACT);
		xJmp(e, jit->exitRoutine);
		// Leaves between instructions, for the run loop.
		patchHere(e, leaveHere);
		xStoreI(e, 4, M(R15, OFF(exitPc)), blockKey(stub->pc, block->user));
		xStoreI(e, 4, M(R15, OFF(exitReason)), EXIT_LOOKUP);
		xJmp(e, jit->exitRoutine);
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
		xMovI64(e, RAX, (uint64_t) (uintptr_t) link);
		xJmp(e, jit->exitLinkRoutine);
	}
	if (e->p > e->end) {
		abandon(&c);
		return false;
	}
	for (int i = 0; i < block->outCount; ++i) {
		patchRel32(block->out[i].site, block->out[i].stub);
	}
	if (!c.careful) {
		jit->codeNext = bodyEnd;
	}
	jitNameBlock(block, bodyEnd, cold, e->p);
	jit->coldNext = e->p;
	return true;
}
