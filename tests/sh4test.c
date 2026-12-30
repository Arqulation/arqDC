/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The SH-4 interpreter's own tests, each from what the SH-4 Software Manual says (section numbers are
// its own): the examples of section 9, the exceptions of section 5, the FPU's rounding and exceptions of
// section 6, and the store queues of the SH7750 hardware manual. The SingleStepTests set (sh4sst) can't
// check these: it takes no exceptions, and its FPU is the host's.
//
// The CPU runs with the real bus: P0-P3 to 29-bit addresses, P4 in the CPU, and every physical address
// on a 64 KB RAM, mirrored.

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sh4/sh4.h"

static uint8_t ram[0x10000];

static uint32_t rd(uint32_t a, unsigned size) {
	uint32_t v = 0;
	for (unsigned i = 0; i < size; ++i) {
		v |= (uint32_t) ram[(a + i) & 0xFFFF] << (8 * i);
	}
	return v;
}

static void wr(uint32_t a, uint32_t v, unsigned size) {
	for (unsigned i = 0; i < size; ++i) {
		ram[(a + i) & 0xFFFF] = (uint8_t) (v >> (8 * i));
	}
}

static int exceptions;

#define SH4_FETCH(S, a) ((uint16_t) rd(a, 2))
#define SH4_READ8(S, a) rd(a, 1)
#define SH4_READ16(S, a) rd(a, 2)
#define SH4_READ32(S, a) rd(a, 4)
#define SH4_READ64(S, a) (rd(a, 4) | (uint64_t) rd((a) + 4, 4) << 32)
#define SH4_WRITE8(S, a, v) wr(a, v, 1)
#define SH4_WRITE16(S, a, v) wr(a, v, 2)
#define SH4_WRITE32(S, a, v) wr(a, v, 4)
#define SH4_WRITE64(S, a, v) (wr(a, (uint32_t) (v), 4), wr((a) + 4, (uint32_t) ((v) >> 32), 4))
#define SH4_ON_EXCEPTION(S, code) (++exceptions)
#include "sh4/sh4.inc"

static int failures, checks;

#define CHECK(what, got, want)                                                                          \
	do {                                                                                                \
		unsigned long long g_ = (unsigned long long) (got), w_ = (unsigned long long) (want);           \
		++checks;                                                                                       \
		if (g_ != w_) {                                                                                 \
			++failures;                                                                                 \
			printf("FAIL %s:%d %s: %s is %llX, should be %llX\n", __func__, __LINE__, what, #got, g_, w_); \
		}                                                                                               \
	} while (0)

// Code goes at H'8C001000 (P1, so in RAM), data at H'8C002000.
enum { CODE = 0x8C001000, DATA = 0x8C002000 };

static struct SH4 cpu;

// A fresh CPU in privileged mode, bank 0, exceptions allowed, VBR at H'8C000000, round to nearest.
static void fresh(void) {
	memset(ram, 0, sizeof(ram));
	sh4Reset(&cpu);
	sh4SetSR(&cpu, SH4_SR_MD);
	sh4SetFPSCR(&cpu, 0);
	cpu.regs.vbr = 0x8C000000;
	cpu.regs.pc = CODE;
	exceptions = 0;
}

static void code(uint32_t at, const uint16_t* ops, int n) {
	for (int i = 0; i < n; ++i) {
		wr(at + 2 * i, ops[i], 2);
	}
}

// Runs the code until the PC reaches end (or a limit of steps).
static void runTo(uint32_t end) {
	for (int i = 0; i < 10000 && cpu.regs.pc != end; ++i) {
		sh4Step(&cpu);
	}
}

// One instruction at CODE.
static void one(uint16_t op) {
	uint16_t ops[] = { op, 0x0009 };
	code(CODE, ops, 2);
	cpu.regs.pc = CODE;
	sh4Step(&cpu);
}

static uint32_t f2u(float f) {
	return sh4FBits(f);
}

static uint64_t d2u(double d) {
	return sh4DBits(d);
}

// ---- Decoding

static void testDecode(void) {
	CHECK("encodings don't overlap", sh4DecodeInit(), 1);
	unsigned defined = 0;
	for (unsigned i = 0; i < 65536; ++i) {
		defined += sh4OpOf[i] != 0;
	}
	// section 8's list, FSCA and FSRRA: the same 59002 encodings as the SingleStepTests set with
	// LDTLB, MAC.L, MAC.W and PREF, which it leaves out
	CHECK("defined encodings", defined, 59002);
	CHECK("H'FFFD is undefined", sh4OpOf[0xFFFD], 0);
	CHECK("H'0009 is NOP", sh4OpOf[0x0009], SH4_OP_NOP);
}

// ---- Integer

// Example 1 of DIV1 (9.19): 32 bits by 16, unsigned. Example 2: 64 bits by 32, unsigned.
static void testDiv1(void) {
	uint32_t seed = 12345;
	for (int t = 0; t < 2000; ++t) {
		seed = seed * 1103515245 + 12345;
		uint32_t divisor = (seed >> 8) & 0xFFFF;
		if (!divisor) {
			divisor = 1;
		}
		seed = seed * 1103515245 + 12345;
		uint32_t dividend = (seed % (divisor << 16));
		fresh();
		uint16_t ops[1 + 1 + 16 + 2];
		int n = 0;
		ops[n++] = 0x4028;  // SHLL16 R0
		ops[n++] = 0x0019;  // DIV0U
		for (int i = 0; i < 16; ++i) {
			ops[n++] = 0x3104;  // DIV1 R0,R1
		}
		ops[n++] = 0x4124;  // ROTCL R1
		ops[n++] = 0x611D;  // EXTU.W R1,R1
		code(CODE, ops, n);
		cpu.regs.r[0] = divisor;
		cpu.regs.r[1] = dividend;
		runTo(CODE + 2 * n);
		if (cpu.regs.r[1] != dividend / divisor) {
			CHECK("32/16 quotient", cpu.regs.r[1], dividend / divisor);
			break;
		}
	}
	for (int t = 0; t < 2000; ++t) {
		seed = seed * 1103515245 + 12345;
		uint32_t divisor = seed | 1;
		seed = seed * 1103515245 + 12345;
		uint32_t high = seed % divisor;
		seed = seed * 1103515245 + 12345;
		uint32_t low = seed;
		fresh();
		uint16_t ops[1 + 64 + 1];
		int n = 0;
		ops[n++] = 0x0019;  // DIV0U
		for (int i = 0; i < 32; ++i) {
			ops[n++] = 0x4224;  // ROTCL R2
			ops[n++] = 0x3104;  // DIV1 R0,R1
		}
		ops[n++] = 0x4224;  // ROTCL R2
		code(CODE, ops, n);
		cpu.regs.r[0] = divisor;
		cpu.regs.r[1] = high;
		cpu.regs.r[2] = low;
		runTo(CODE + 2 * n);
		uint64_t want = ((uint64_t) high << 32 | low) / divisor;
		if (cpu.regs.r[2] != (uint32_t) want) {
			CHECK("64/32 quotient", cpu.regs.r[2], want);
			break;
		}
	}
	++checks;
}

// MAC.L and MAC.W (9.54, 9.55): the example's tables, then saturation.
static void testMac(void) {
	fresh();
	wr(DATA, 0x1234ABCD, 4);
	wr(DATA + 4, 0x5678EF01, 4);
	wr(DATA + 8, 0x0123ABCD, 4);
	wr(DATA + 12, 0x4567DEF0, 4);
	uint16_t ops[] = { 0x0028, 0x010F, 0x010F };  // CLRMAC; MAC.L @R0+,@R1+ twice
	code(CODE, ops, 3);
	cpu.regs.r[0] = DATA;
	cpu.regs.r[1] = DATA + 8;
	runTo(CODE + 6);
	int64_t want = (int64_t) 0x1234ABCD * 0x0123ABCD + (int64_t) 0x5678EF01 * 0x4567DEF0;
	CHECK("MAC.L sum", (uint64_t) cpu.regs.mach << 32 | cpu.regs.macl, want);
	CHECK("MAC.L Rm", cpu.regs.r[0], DATA + 8);
	CHECK("MAC.L Rn", cpu.regs.r[1], DATA + 16);

	// S set: 48 bits, saturating; MACH's upper half left alone
	fresh();
	wr(DATA, 0x7FFFFFFF, 4);
	wr(DATA + 4, 0x7FFFFFFF, 4);
	cpu.regs.sr |= SH4_SR_S;
	cpu.regs.mach = 0xABCD7FFF;
	cpu.regs.macl = 0xFFFF0000;
	cpu.regs.r[0] = DATA;
	cpu.regs.r[1] = DATA + 4;
	one(0x010F);
	CHECK("MAC.L saturated MACH", cpu.regs.mach, 0xABCD7FFF);
	CHECK("MAC.L saturated MACL", cpu.regs.macl, 0xFFFFFFFF);

	// with n = m, the second operand is the next longword
	fresh();
	wr(DATA, 3, 4);
	wr(DATA + 4, 5, 4);
	cpu.regs.r[2] = DATA;
	one(0x022F);  // MAC.L @R2+,@R2+
	CHECK("MAC.L Rn,Rn product", cpu.regs.macl, 15);
	CHECK("MAC.L Rn,Rn address", cpu.regs.r[2], DATA + 8);

	// MAC.W with S set: 32 bits, saturating, MACH's bit 0 set on an overflow
	fresh();
	wr(DATA, 0x7FFF, 2);
	wr(DATA + 2, 0x7FFF, 2);
	cpu.regs.sr |= SH4_SR_S;
	cpu.regs.mach = 0x12345670;
	cpu.regs.macl = 0x7FFF0000;
	cpu.regs.r[0] = DATA;
	cpu.regs.r[1] = DATA + 2;
	one(0x410F);  // MAC.W @R0+,@R1+
	CHECK("MAC.W saturated", cpu.regs.macl, 0x7FFFFFFF);
	CHECK("MAC.W overflow in MACH", cpu.regs.mach, 0x12345671);
	// and without S, 64 bits
	fresh();
	wr(DATA, 0xFFFF, 2);
	wr(DATA + 2, 0x0002, 2);
	cpu.regs.mach = 0;
	cpu.regs.macl = 1;
	cpu.regs.r[0] = DATA;
	cpu.regs.r[1] = DATA + 2;
	one(0x410F);
	CHECK("MAC.W -2 + 1 (MACH)", cpu.regs.mach, 0xFFFFFFFF);
	CHECK("MAC.W -2 + 1 (MACL)", cpu.regs.macl, 0xFFFFFFFF);
}

// ---- Banks

static void testBanks(void) {
	fresh();
	for (int i = 0; i < 8; ++i) {
		cpu.regs.r[i] = 0x100 + i;
		cpu.regs.rbank[i] = 0x200 + i;
	}
	cpu.regs.r[1] = SH4_SR_MD | SH4_SR_RB;
	one(0x410E);  // LDC R1,SR
	CHECK("bank 1 after RB set", cpu.regs.r[0], 0x200);
	CHECK("bank 0 in rbank", cpu.regs.rbank[1], SH4_SR_MD | SH4_SR_RB);
	one(0x0182);  // STC R0_BANK,R1 (bank 0's R0)
	CHECK("STC R0_BANK", cpu.regs.r[1], 0x100);
	// user mode is bank 0 whatever RB says (2.2)
	cpu.regs.r[3] = SH4_SR_RB;
	one(0x430E);  // LDC R3,SR
	CHECK("user mode is bank 0", cpu.regs.r[0], 0x100);
	CHECK("RB kept in user mode", cpu.regs.sr, SH4_SR_RB);
}

// ---- Exceptions (5)

static void testExceptions(void) {
	// TRAPA: a completion type exception, back to the next instruction
	fresh();
	cpu.regs.r[15] = 0x1234;
	cpu.regs.sr |= SH4_SR_T;
	one(0xC321);  // TRAPA #H'21
	CHECK("TRAPA's EXPEVT", cpu.expevt, SH4_EXC_TRAPA);
	CHECK("TRAPA's TRA", cpu.tra, 0x21 << 2);
	CHECK("TRAPA's SPC", cpu.regs.spc, CODE + 2);
	CHECK("TRAPA's SSR", cpu.regs.ssr, SH4_SR_MD | SH4_SR_T);
	CHECK("TRAPA's SGR", cpu.regs.sgr, 0x1234);
	CHECK("TRAPA's PC", cpu.regs.pc, 0x8C000100);
	CHECK("TRAPA's SR", cpu.regs.sr, SH4_SR_MD | SH4_SR_RB | SH4_SR_BL | SH4_SR_T);

	// An undefined instruction, and a privileged one in user mode
	fresh();
	one(0xFFFD);
	CHECK("undefined", cpu.expevt, SH4_EXC_ILLEGAL);
	CHECK("undefined's SPC", cpu.regs.spc, CODE);
	fresh();
	sh4SetSR(&cpu, 0);
	cpu.regs.pc = 0x0C001000;
	{
		uint16_t ops[] = { 0x0002 };  // STC SR,R0
		code(0x0C001000, ops, 1);
		sh4Step(&cpu);
	}
	CHECK("privileged in user mode", cpu.expevt, SH4_EXC_ILLEGAL);
	CHECK("privileged in user mode, MD", (cpu.regs.sr & SH4_SR_MD) != 0, 1);

	// A branch in a delay slot: slot illegal, SPC at the branch
	fresh();
	{
		uint16_t ops[] = { 0xA010, 0xA010 };  // BRA; BRA
		code(CODE, ops, 2);
		sh4Step(&cpu);
	}
	CHECK("branch in a slot", cpu.expevt, SH4_EXC_SLOT_ILLEGAL);
	CHECK("branch in a slot's SPC", cpu.regs.spc, CODE);
	// a PC-relative load in a slot is slot illegal too (5.6)
	fresh();
	{
		uint16_t ops[] = { 0xA010, 0xD001 };  // BRA; MOV.L @(4,PC),R0
		code(CODE, ops, 2);
		sh4Step(&cpu);
	}
	CHECK("PC-relative in a slot", cpu.expevt, SH4_EXC_SLOT_ILLEGAL);

	// An address error in BSR's slot: SPC at BSR, PR as it was, TEA the address
	fresh();
	cpu.regs.pr = 0x5555;
	cpu.regs.r[1] = DATA + 1;
	{
		uint16_t ops[] = { 0xB010, 0x6012 };  // BSR; MOV.L @R1,R0
		code(CODE, ops, 2);
		sh4Step(&cpu);
	}
	CHECK("address error in a slot", cpu.expevt, SH4_EXC_ADDRESS_READ);
	CHECK("its SPC", cpu.regs.spc, CODE);
	CHECK("its PR", cpu.regs.pr, 0x5555);
	CHECK("its TEA", cpu.tea, DATA + 1);
	// a write's address error
	fresh();
	cpu.regs.r[1] = DATA + 2;
	one(0x2102);  // MOV.L R0,@R1
	CHECK("address error on a write", cpu.expevt, SH4_EXC_ADDRESS_WRITE);
	// user mode can't reach P1
	fresh();
	sh4SetSR(&cpu, 0);
	cpu.regs.r[1] = DATA;
	cpu.regs.pc = 0x0C001000;
	{
		uint16_t ops[] = { 0x6012 };  // MOV.L @R1,R0
		code(0x0C001000, ops, 1);
		sh4Step(&cpu);
	}
	CHECK("user mode in P1", cpu.expevt, SH4_EXC_ADDRESS_READ);
	// but can reach the store queues while MMUCR.SQMD is clear
	fresh();
	sh4SetSR(&cpu, 0);
	cpu.regs.r[1] = 0xE0000004;
	cpu.regs.r[0] = 0xCAFE;
	cpu.regs.pc = 0x0C001000;
	{
		uint16_t ops[] = { 0x2102 };  // MOV.L R0,@R1
		code(0x0C001000, ops, 1);
		sh4Step(&cpu);
	}
	CHECK("user mode in the store queues", exceptions, 0);
	CHECK("the store queue written", cpu.sq[0][1], 0xCAFE);

	// An exception with BL set: a manual reset
	fresh();
	cpu.regs.sr |= SH4_SR_BL;
	one(0xFFFD);
	CHECK("BL set: manual reset", cpu.expevt, SH4_EXC_MANUAL_RESET);
	CHECK("BL set: PC", cpu.regs.pc, 0xA0000000);

	// FPU disabled, in and out of a slot
	fresh();
	cpu.regs.sr |= SH4_SR_FD;
	one(0xF120);  // FADD FR2,FR1
	CHECK("FPU disabled", cpu.expevt, SH4_EXC_FPU_DISABLE);
	CHECK("FPU disabled's vector", cpu.regs.pc, 0x8C000100);
	fresh();
	cpu.regs.sr |= SH4_SR_FD;
	{
		uint16_t ops[] = { 0xA010, 0xF120 };  // BRA; FADD FR2,FR1
		code(CODE, ops, 2);
		sh4Step(&cpu);
	}
	CHECK("FPU disabled in a slot", cpu.expevt, SH4_EXC_SLOT_FPU_DISABLE);
}

// ---- RTE, SLEEP and interrupts

static void testRteSleep(void) {
	// RTE: SR comes back from SSR for the slot (7.1); the PC from SPC after it
	fresh();
	for (int i = 0; i < 8; ++i) {
		cpu.regs.r[i] = 0x100 + i;
		cpu.regs.rbank[i] = 0x200 + i;
	}
	cpu.regs.ssr = SH4_SR_MD | SH4_SR_RB;
	cpu.regs.spc = CODE + 0x40;
	{
		uint16_t ops[] = { 0x002B, 0xE07B };  // RTE; MOV #H'7B,R0
		code(CODE, ops, 2);
		sh4Step(&cpu);
	}
	CHECK("RTE's slot on the new bank", cpu.regs.r[0], 0x7B);
	CHECK("RTE's slot leaves the old bank", cpu.regs.rbank[0], 0x100);
	CHECK("RTE's PC", cpu.regs.pc, CODE + 0x40);

	// SLEEP, woken by an interrupt: SPC is the instruction after it
	fresh();
	cpu.regs.sr &= ~SH4_SR_IMASK;
	one(0x001B);
	CHECK("asleep", cpu.sleeping, 1);
	sh4Step(&cpu);
	CHECK("still asleep", cpu.regs.pc, CODE + 2);
	CHECK("masked interrupt refused", sh4Interrupt(&cpu, 0x400, 0) || cpu.sleeping == false, 0);
	CHECK("interrupt taken", sh4Interrupt(&cpu, 0x400, 9), 1);
	CHECK("awake", cpu.sleeping, 0);
	CHECK("interrupt's SPC", cpu.regs.spc, CODE + 2);
	CHECK("interrupt's INTEVT", cpu.intevt, 0x400);
	CHECK("interrupt's PC", cpu.regs.pc, 0x8C000600);
	CHECK("interrupt blocks the next", sh4Interrupt(&cpu, 0x420, 15), 0);
	// IMASK: only a higher level gets in
	fresh();
	cpu.regs.sr = (cpu.regs.sr & ~SH4_SR_IMASK) | (9 << 4);
	CHECK("level 9 under IMASK 9", sh4Interrupt(&cpu, 0x400, 9), 0);
	CHECK("level 10 over IMASK 9", sh4Interrupt(&cpu, 0x400, 10), 1);
}

// ---- P4: the CCN's registers and the store queues

static void testP4(void) {
	fresh();
	cpu.regs.r[1] = 0xFF000020;  // TRA
	cpu.regs.r[0] = 0xFFFFFFFF;
	one(0x2102);  // MOV.L R0,@R1
	CHECK("TRA's bits", cpu.tra, 0x3FC);
	cpu.regs.r[1] = 0xFF000038;  // QACR0
	cpu.regs.r[0] = 0x0000000C;  // area 3
	one(0x2102);
	one(0x6212);  // MOV.L @R1,R2
	CHECK("QACR0 read back", cpu.regs.r[2], 0x0C);

	// a store queue filled and sent: to QACR0's area with the address's bits 25-5
	for (int i = 0; i < 8; ++i) {
		cpu.regs.r[1] = 0xE0000000 + 4 * i;
		cpu.regs.r[0] = 0x11111111 * (uint32_t) (i + 1);
		one(0x2102);
	}
	cpu.regs.r[1] = 0xE0002000;
	one(0x0183);  // PREF @R1
	CHECK("store queue's burst", rd(0x2000, 4), 0x11111111);
	CHECK("store queue's last longword", rd(0x201C, 4), 0x88888888);
	CHECK("no exception", exceptions, 0);
}

// The MMU (the hardware manual's section 3): LDTLB, translation with MMUCR.AT, the exceptions, the
// instruction TLB filled from the unified one, and the memory-mapped arrays.
static void mmuEntry(uint32_t urc, uint32_t pteh, uint32_t ptel) {
	cpu.mmucr = (cpu.mmucr & ~0xFC00u) | urc << 10;
	cpu.pteh = pteh;
	cpu.ptel = ptel;
	uint32_t pc = cpu.regs.pc;
	one(0x0038);  // LDTLB
	cpu.regs.pc = pc;
}

static void testMmu(void) {
	// V, a 4 KB page, PR 3 (anyone reads and writes), C, D
	enum { V = 0x100, SZ4K = 0x10, PR3 = 0x60, C = 0x8, D = 0x4 };
	fresh();
	mmuEntry(0, 0x00400000, 0x0C003000 | V | SZ4K | PR3 | C | D);
	CHECK("LDTLB's address", cpu.utlb[0].address, 0x00400000);
	CHECK("LDTLB's data", cpu.utlb[0].data, 0x0C003000 | V | SZ4K | PR3 | C | D);
	cpu.regs.r[1] = 0xFF000010;  // MMUCR: AT
	cpu.regs.r[0] = 1;
	one(0x2102);  // MOV.L R0,@R1
	CHECK("MMUCR.AT", cpu.mmucr & 1, 1);

	// a read through the page: its offset kept
	wr(0x3010, 0xCAFEBABE, 4);
	cpu.regs.r[1] = 0x00400010;
	one(0x6212);  // MOV.L @R1,R2
	CHECK("translated read", cpu.regs.r[2], 0xCAFEBABE);
	CHECK("no exception", exceptions, 0);
	cpu.regs.r[0] = 0x12345678;
	cpu.regs.r[1] = 0x00400020;
	one(0x2102);
	CHECK("translated write", rd(0x3020, 4), 0x12345678);
	// P1 isn't translated
	cpu.regs.r[1] = 0x8C003010;
	one(0x6212);
	CHECK("P1 untranslated", cpu.regs.r[2], 0xCAFEBABE);

	// a miss: EXPEVT H'040 for a read, to VBR + H'400, with TEA and PTEH's VPN
	cpu.pteh = 0x23;
	cpu.regs.r[1] = 0x00512344;
	one(0x6212);
	CHECK("miss's EXPEVT", cpu.expevt, SH4_EXC_TLB_MISS_READ);
	CHECK("miss's PC", cpu.regs.pc, 0x8C000400);
	CHECK("miss's SPC", cpu.regs.spc, CODE);
	CHECK("miss's TEA", cpu.tea, 0x00512344);
	CHECK("miss's PTEH", cpu.pteh, 0x00512023);
	sh4SetSR(&cpu, SH4_SR_MD);
	cpu.pteh = 0;
	cpu.regs.r[1] = 0x00512344;
	one(0x2102);
	CHECK("write miss's EXPEVT", cpu.expevt, SH4_EXC_TLB_MISS_WRITE);
	sh4SetSR(&cpu, SH4_SR_MD);

	// a page not yet written: the initial page write exception, to VBR + H'100
	mmuEntry(1, 0x00600000, 0x0C004000 | V | SZ4K | PR3 | C);
	cpu.regs.r[1] = 0x00600000;
	one(0x6212);
	CHECK("read of a clean page", exceptions, 2);
	one(0x2102);
	CHECK("initial page write", cpu.expevt, SH4_EXC_INITIAL_PAGE_WRITE);
	CHECK("initial page write's PC", cpu.regs.pc, 0x8C000100);
	sh4SetSR(&cpu, SH4_SR_MD);

	// protection: PR 0 is privileged mode's read only; PR 2 lets user mode read but not write
	mmuEntry(2, 0x00700000, 0x0C005000 | V | SZ4K | C | D);
	cpu.regs.r[1] = 0x00700000;
	one(0x2102);
	CHECK("privileged write to PR 0", cpu.expevt, SH4_EXC_TLB_PROTECT_WRITE);
	sh4SetSR(&cpu, SH4_SR_MD);
	mmuEntry(3, 0x00800000, 0x0C005000 | V | SZ4K | 0x40 | C | D);
	sh4SetSR(&cpu, 0);
	{
		uint16_t ops[] = { 0x6212, 0x2102 };
		code(0x0C001000, ops, 2);
	}
	cpu.regs.pc = 0x8C001000;
	sh4SetSR(&cpu, SH4_SR_MD);
	cpu.utlb[4] = (struct SH4Tlb) { 0x00001000, 0x0C001000 | V | SZ4K | PR3 | C | D, 0 };  // the code's page
	sh4SetSR(&cpu, 0);
	cpu.regs.pc = 0x00001000;
	cpu.regs.r[1] = 0x00800000;
	int before = exceptions;
	sh4Step(&cpu);
	CHECK("user read of PR 2", exceptions, before);
	sh4Step(&cpu);
	CHECK("user write to PR 2", cpu.expevt, SH4_EXC_TLB_PROTECT_WRITE);
	CHECK("user write's SPC", cpu.regs.spc, 0x00001002);

	// instruction fetches: the ITLB takes the UTLB's entry on a miss, entry 3 first by LRUI (all 0)
	CHECK("ITLB filled", cpu.itlb[3].address, 0x00001000);
	CHECK("ITLB's data", cpu.itlb[3].data, (0x0C001000 | V | SZ4K | PR3 | C | D) & 0x1FFFFDDA);
	CHECK("LRUI after entry 3", cpu.mmucr >> 26, 0x0B);

	// the arrays: the UTLB's address array read back with V and D, and an associative write clearing V
	sh4SetSR(&cpu, SH4_SR_MD);
	cpu.regs.pc = CODE;
	cpu.regs.r[1] = 0xF6000000;  // UTLB entry 0's address array
	one(0x6212);
	CHECK("UTLB address array", cpu.regs.r[2], 0x00400000 | V | D << 7);
	cpu.regs.r[1] = 0xF7000100;  // entry 1's data array 1
	one(0x6212);
	CHECK("UTLB data array", cpu.regs.r[2], 0x0C004000 | V | SZ4K | PR3 | C);
	cpu.regs.r[1] = 0xF6000080;  // associative: the page at H'00400000 made invalid
	cpu.regs.r[0] = 0x00400000;
	one(0x2102);
	CHECK("associative write", cpu.utlb[0].data & V, 0);
	cpu.regs.r[1] = 0x00400010;
	one(0x6212);
	CHECK("invalid entry misses", cpu.expevt, SH4_EXC_TLB_MISS_READ);
	sh4SetSR(&cpu, SH4_SR_MD);

	// TI invalidates every entry
	cpu.regs.r[1] = 0xFF000010;
	cpu.regs.r[0] = 5;
	one(0x2102);
	CHECK("TI", (cpu.utlb[1].data | cpu.utlb[4].data | cpu.itlb[3].data) & V, 0);
	CHECK("TI reads as 0", cpu.mmucr & 4, 0);

	// a store queue's burst with AT: the UTLB gives the address
	mmuEntry(5, 0xE0000000, 0x0C006000 | V | SZ4K | PR3 | C | D);
	for (int i = 0; i < 8; ++i) {
		cpu.regs.r[1] = 0xE0000000 + 4 * i;
		cpu.regs.r[0] = 0x01010101 * (uint32_t) (i + 1);
		one(0x2102);
	}
	cpu.regs.r[1] = 0xE0000000;
	one(0x0183);  // PREF @R1
	CHECK("store queue through the UTLB", rd(0x6000, 4), 0x01010101);
	CHECK("store queue's last through the UTLB", rd(0x601C, 4), 0x08080808);

	// a fetch filling the ITLB leaves URC alone, and one that finds nothing moves it on
	memset(cpu.utlb, 0, sizeof(cpu.utlb));
	memset(cpu.itlb, 0, sizeof(cpu.itlb));
	sh4SetSR(&cpu, SH4_SR_MD);
	cpu.pteh = 0;
	cpu.mmucr = 1 | 7u << 10;
	cpu.utlb[7] = (struct SH4Tlb) { 0x00A00000, 0x0C001000 | V | SZ4K | PR3 | C | D, 0 };
	uint32_t pa = 0;
	CHECK("fetch through the UTLB", sh4ItlbAccess(&cpu, 0x00A00004, 0, &pa), 1);
	CHECK("fetch's address", pa, 0x0C001004);
	CHECK("URC after a fetch found", cpu.mmucr >> 10 & 63, 7);
	int copy = -1;
	for (int i = 0; i < 4; ++i) {
		copy = cpu.itlb[i].data & V ? i : copy;
	}
	CHECK("ITLB has a copy", copy >= 0, 1);
	// the UTLB's entry replaced (LDTLB, at URC): the ITLB's copy goes with it
	cpu.pteh = 0x00B00000;
	cpu.ptel = 0x0C002000 | V | SZ4K | PR3 | C | D;
	cpu.regs.pc = 0x8C000000 | (CODE & 0x1FFFFFFF);
	code(CODE, (uint16_t[]) { 0x0038, 0x0009 }, 2);
	sh4Step(&cpu);
	CHECK("LDTLB's entry", cpu.utlb[7].address, 0x00B00000);
	CHECK("ITLB's copy gone", cpu.itlb[copy < 0 ? 0 : copy].data & V, 0);
	CHECK("fetch of the page replaced", sh4ItlbAccess(&cpu, 0x00A00004, 0, &pa), 0);
	CHECK("URC after a fetch missed", cpu.mmucr >> 10 & 63, 8);
}

// The operand cache's RAM (the hardware manual's 4.3.6): with CCR.ORA set, H'7C000000-H'7FFFFFFF is
// 8 KB on the chip, RAM areas 1 and 2 by address bit 13 (bit 25 with CCR.OIX), each repeated.
static void testOcRam(void) {
	fresh();
	cpu.regs.r[1] = 0xFF00001C;  // CCR
	cpu.regs.r[0] = 0x21;        // OCE, ORA
	one(0x2102);                 // MOV.L R0,@R1
	cpu.regs.r[1] = 0x7C001800;  // area 1, H'800 in
	cpu.regs.r[0] = 0x12345678;
	one(0x2102);
	one(0x6212);  // MOV.L @R1,R2
	CHECK("read back", cpu.regs.r[2], 0x12345678);
	CHECK("not on the bus", rd(0x1800, 4), 0);
	CHECK("area 1 again 4 KB below", sh4Rd32(&cpu, 0x7C000800), 0x12345678);
	CHECK("and 16 KB on", sh4Rd32(&cpu, 0x7C005800), 0x12345678);
	CHECK("area 2 is another", sh4Rd32(&cpu, 0x7C002800), 0);
	sh4Wr8(&cpu, 0x7C003001, 0xAB);
	sh4Wr16(&cpu, 0x7C003002, 0xCDEF);
	CHECK("bytes and words", sh4Rd32(&cpu, 0x7C002000), 0xCDEFAB00);
	sh4Wr64(&cpu, 0x7C001008, 0x0123456789ABCDEFull);
	CHECK("quadwords", sh4Rd64(&cpu, 0x7C000008), 0x0123456789ABCDEFull);
	cpu.ccr = 0xA1;  // OIX too: the area by bit 25
	CHECK("index mode: bit 13 no longer chooses", sh4Rd32(&cpu, 0x7C002800), 0x12345678);
	CHECK("index mode: bit 25 does", sh4Rd32(&cpu, 0x7E000000), 0xCDEFAB00);
	cpu.ccr = 0x01;  // ORA clear: P0, out to the bus
	sh4Wr32(&cpu, 0x7C001800, 0x55AA55AA);
	CHECK("without ORA: the bus", rd(0x1800, 4), 0x55AA55AA);
	cpu.ccr = 0x21;
	CHECK("the RAM kept", sh4Rd32(&cpu, 0x7C001800), 0x12345678);
	CHECK("no exception", exceptions, 0);
}

// ---- The on-chip modules (the hardware manual's sections, appendix A for the reset values)

static void testModules(void) {
	// power-on values
	fresh();
	CHECK("FRQCR's power-on value", sh4Rd16(&cpu, 0xFFC00000), 0x0E0A);
	CHECK("BCR2's power-on value", sh4Rd16(&cpu, 0xFF800004), 0x3FFC);
	CHECK("WCR1's power-on value", sh4Rd32(&cpu, 0xFF800008), 0x77777777);
	CHECK("TCOR0's power-on value", sh4Rd32(&cpu, 0xFFD80008), 0xFFFFFFFF);
	CHECK("SCFSR2's power-on value", sh4Rd16(&cpu, 0xFFE80010), 0x0060);
	CHECK("RCR2's power-on value", sh4Rd8(&cpu, 0xFFC8003C), 0x09);
	CHECK("the bus at half the CPU's clock", cpu.busClocks, 2);
	CHECK("the peripherals at a quarter", cpu.peripheralClocks, 4);

	// the refresh timer (13.2.11-13.2.15): RTCOR 10 and CKIO / 4, so a match every 80 CPU clocks
	fresh();
	sh4Wr16(&cpu, 0xFF800024, 0xA50A);  // RTCOR
	sh4Wr16(&cpu, 0xFF800028, 0xA400);  // RFCR
	sh4Wr16(&cpu, 0xFF80001C, 0xA508);  // RTCSR: CKIO / 4
	cpu.cycles += 830;
	CHECK("RFCR counts matches", sh4Rd16(&cpu, 0xFF800028), 10);
	CHECK("RTCNT counts on", sh4Rd16(&cpu, 0xFF800020), 3);
	CHECK("CMF", sh4Rd16(&cpu, 0xFF80001C) & SH4_RTCSR_CMF, SH4_RTCSR_CMF);
	sh4Wr16(&cpu, 0xFF800024, 0x0005);  // no key
	sh4Wr8(&cpu, 0xFF800024, 0x05);     // not a word
	CHECK("RTCOR wants its key, in a word", sh4Rd16(&cpu, 0xFF800024), 10);
	sh4Wr16(&cpu, 0xFF80001C, 0xA508);  // CMF written 0
	CHECK("CMF cleared by a 0", sh4Rd16(&cpu, 0xFF80001C) & SH4_RTCSR_CMF, 0);
	// past 512 with LMTS: cleared, and OVF
	sh4Wr16(&cpu, 0xFF80001C, 0xA509);
	sh4Wr16(&cpu, 0xFF800020, 0xA500);
	sh4Wr16(&cpu, 0xFF800028, 0xA400 | 510);
	cpu.cycles += 160;
	CHECK("RFCR cleared past 512", sh4Rd16(&cpu, 0xFF800028), 0);
	CHECK("OVF", sh4Rd16(&cpu, 0xFF80001C) & SH4_RTCSR_OVF, SH4_RTCSR_OVF);

	// TMU0 (12): Pφ / 4 is 16 CPU clocks a count; TCNT counts down from 99 and takes TCOR past 0
	fresh();
	wr(0x8C000600, 0x0009, 2);  // a NOP at the interrupt vector
	sh4Wr32(&cpu, 0xFFD80008, 99);              // TCOR0
	sh4Wr32(&cpu, 0xFFD8000C, 99);              // TCNT0
	sh4Wr16(&cpu, 0xFFD80010, SH4_TCR_UNIE);    // TCR0
	sh4Wr16(&cpu, 0xFFD00004, 0x5000);          // IPRA: TMU0 at level 5
	sh4Wr8(&cpu, 0xFFD80004, 1);                // TSTR: start
	cpu.cycles += 16 * 50;
	CHECK("TCNT0 counts down", sh4Rd32(&cpu, 0xFFD8000C), 49);
	CHECK("no underflow yet", sh4Rd16(&cpu, 0xFFD80010) & SH4_TCR_UNF, 0);
	cpu.regs.sr = (cpu.regs.sr & ~SH4_SR_IMASK) | (5 << 4);
	cpu.cycles += 16 * 50;
	one(0x0009);
	CHECK("TCNT0 reloaded from TCOR0", sh4Rd32(&cpu, 0xFFD8000C), 99);
	CHECK("UNF", sh4Rd16(&cpu, 0xFFD80010) & SH4_TCR_UNF, SH4_TCR_UNF);
	CHECK("level 5 under IMASK 5: not taken", cpu.regs.pc, CODE + 2);
	cpu.regs.sr &= ~SH4_SR_IMASK;
	one(0x0009);
	CHECK("TUNI0 taken", cpu.intevt, 0x400);
	CHECK("TUNI0's SPC", cpu.regs.spc, CODE);
	sh4Wr16(&cpu, 0xFFD80010, SH4_TCR_UNIE);  // UNF written 0
	CHECK("UNF cleared", sh4Rd16(&cpu, 0xFFD80010) & SH4_TCR_UNF, 0);
	CHECK("no request left", cpu.interruptLevel, 0);
	// the same level: TMU0 before TMU1 (table 19.5), and IRL before both
	fresh();
	cpu.tmu[0].tcr = cpu.tmu[1].tcr = SH4_TCR_UNIE | SH4_TCR_UNF;
	sh4Wr16(&cpu, 0xFFD00004, 0x5500);
	CHECK("TMU0 first", cpu.interruptCode, 0x400);
	sh4SetIrl(&cpu, 5);
	CHECK("IRL level 5 first", cpu.interruptCode, 0x340);
	sh4SetIrl(&cpu, 9);
	CHECK("IRL level 9", cpu.interruptCode, 0x2C0);
	// a sleeping CPU skips to the underflow that wakes it
	fresh();
	wr(0x8C000600, 0x0009, 2);
	sh4Wr32(&cpu, 0xFFD8000C, 999);
	sh4Wr16(&cpu, 0xFFD80010, SH4_TCR_UNIE | 2);  // Pφ / 64: 256 CPU clocks a count
	sh4Wr16(&cpu, 0xFFD00004, 0x1000);
	sh4Wr8(&cpu, 0xFFD80004, 1);
	uint64_t start = cpu.cycles;
	one(0x001B);  // SLEEP
	for (int i = 0; i < 4 && cpu.sleeping; ++i) {
		sh4Step(&cpu);
	}
	CHECK("woken by TUNI0", cpu.intevt, 0x400);
	CHECK("at the underflow", cpu.cycles - start >= 1000 * 256 && cpu.cycles - start < 1000 * 256 + 8, 1);

	// a control register's bits are cleared as well as set, though its flags are only ever cleared:
	// TCR (12.2.6), RTCSR (13.2.11) and CHCR (14.2.4)
	fresh();
	sh4Wr16(&cpu, 0xFFD80010, SH4_TCR_UNIE | 2);
	sh4Wr16(&cpu, 0xFFD80010, 0);
	CHECK("TCR0's UNIE and TPSC cleared", sh4Rd16(&cpu, 0xFFD80010), 0);
	sh4Wr16(&cpu, 0xFF80001C, 0xA54A);  // CMIE and CKS
	sh4Wr16(&cpu, 0xFF80001C, 0xA500);
	CHECK("RTCSR's CMIE and CKS cleared", sh4Rd16(&cpu, 0xFF80001C), 0);
	sh4Wr32(&cpu, 0xFFA0000C, 0x5440);  // DM, SM and RS, without DE
	sh4Wr32(&cpu, 0xFFA0000C, 0);
	CHECK("CHCR0's modes cleared", sh4Rd32(&cpu, 0xFFA0000C), 0);

	// FRQCR H'0E13: the bus at a third of the CPU's clock, the peripherals at a sixth (table 10.4)
	fresh();
	sh4Wr16(&cpu, 0xFFC00000, 0x0E13);
	CHECK("bus clock from FRQCR", cpu.busClocks, 3);
	CHECK("peripheral clock from FRQCR", cpu.peripheralClocks, 6);
	sh4Wr16(&cpu, 0xFFC00000, 0x0E0A);
	CHECK("FRQCR H'0E0A: the bus at a half", cpu.busClocks, 2);
	CHECK("FRQCR H'0E0A: the peripherals at a quarter", cpu.peripheralClocks, 4);

	// port A (18.2.2): an output pin reads what was written, an input the pin (high here)
	fresh();
	sh4Wr32(&cpu, 0xFF80002C, 0x00000005);  // pins 0 and 1 outputs
	sh4Wr16(&cpu, 0xFF800030, 0x0002);
	CHECK("PDTRA", sh4Rd16(&cpu, 0xFF800030), 0xFFFE);
}

// ---- The FPU (6)

static void fpscr(uint32_t v) {
	sh4SetFPSCR(&cpu, v);
}

static uint32_t cause(void) {
	return (cpu.regs.fpscr >> SH4_FPSCR_CAUSE_SHIFT) & 0x3F;
}

static void testRounding(void) {
	// FADD: 1 + 3 * 2^-25 rounds up to nearest and down toward zero
	fresh();
	cpu.regs.fr[1] = f2u(1.0f);
	cpu.regs.fr[2] = f2u(3.0f * ldexpf(1, -25));
	one(0xF120);  // FADD FR2,FR1
	CHECK("FADD to nearest", cpu.regs.fr[1], 0x3F800001);
	CHECK("FADD's inexact", cause(), SH4_FPE_I);
	fresh();
	fpscr(1);
	cpu.regs.fr[1] = f2u(1.0f);
	cpu.regs.fr[2] = f2u(3.0f * ldexpf(1, -25));
	one(0xF120);
	CHECK("FADD toward zero", cpu.regs.fr[1], 0x3F800000);
	fresh();
	fpscr(1);
	cpu.regs.fr[1] = f2u(-1.0f);
	cpu.regs.fr[2] = f2u(-3.0f * ldexpf(1, -25));
	one(0xF120);
	CHECK("FADD toward zero, negative", cpu.regs.fr[1], 0xBF800000);
	// a tie goes to even
	fresh();
	cpu.regs.fr[1] = f2u(1.0f);
	cpu.regs.fr[2] = f2u(ldexpf(1, -24));
	one(0xF120);
	CHECK("FADD's tie", cpu.regs.fr[1], 0x3F800000);
	// FDIV 1/3
	fresh();
	cpu.regs.fr[1] = f2u(1.0f);
	cpu.regs.fr[2] = f2u(3.0f);
	one(0xF123);  // FDIV FR2,FR1
	CHECK("FDIV to nearest", cpu.regs.fr[1], 0x3EAAAAAB);
	fresh();
	fpscr(1);
	cpu.regs.fr[1] = f2u(1.0f);
	cpu.regs.fr[2] = f2u(3.0f);
	one(0xF123);
	CHECK("FDIV toward zero", cpu.regs.fr[1], 0x3EAAAAAA);
	// FMUL, exactly: no inexact
	fresh();
	cpu.regs.fr[1] = f2u(1.5f);
	cpu.regs.fr[2] = f2u(2.5f);
	one(0xF122);
	CHECK("FMUL exact", cpu.regs.fr[1], f2u(3.75f));
	CHECK("FMUL exact's cause", cause(), 0);
	// double precision: 1/10
	fresh();
	fpscr(SH4_FPSCR_PR);
	sh4SetDR(&cpu, 2, d2u(1.0));
	sh4SetDR(&cpu, 4, d2u(10.0));
	one(0xF243);  // FDIV DR4,DR2
	CHECK("double FDIV to nearest", sh4GetDR(&cpu, 2), 0x3FB999999999999Aull);
	fresh();
	fpscr(SH4_FPSCR_PR | 1);
	sh4SetDR(&cpu, 2, d2u(1.0));
	sh4SetDR(&cpu, 4, d2u(10.0));
	one(0xF243);
	CHECK("double FDIV toward zero", sh4GetDR(&cpu, 2), 0x3FB9999999999999ull);
	// overflow: infinity to nearest, the largest number toward zero
	fresh();
	cpu.regs.fr[1] = f2u(FLT_MAX);
	cpu.regs.fr[2] = f2u(2.0f);
	one(0xF122);
	CHECK("overflow to nearest", cpu.regs.fr[1], 0x7F800000);
	CHECK("overflow's cause", cause(), SH4_FPE_O | SH4_FPE_I);
	CHECK("overflow's flags", (cpu.regs.fpscr >> SH4_FPSCR_FLAG_SHIFT) & 0x1F, SH4_FPE_O | SH4_FPE_I);
	fresh();
	fpscr(1);
	cpu.regs.fr[1] = f2u(FLT_MAX);
	cpu.regs.fr[2] = f2u(2.0f);
	one(0xF122);
	CHECK("overflow toward zero", cpu.regs.fr[1], 0x7F7FFFFF);
	// FSQRT
	fresh();
	cpu.regs.fr[3] = f2u(2.0f);
	one(0xF36D);
	CHECK("FSQRT 2", cpu.regs.fr[3], 0x3FB504F3);
	CHECK("FSQRT 2's inexact", cause(), SH4_FPE_I);
	fresh();
	cpu.regs.fr[3] = f2u(-4.0f);
	one(0xF36D);
	CHECK("FSQRT -4", cpu.regs.fr[3], SH4_QNAN_S);
	CHECK("FSQRT -4's invalid", cause(), SH4_FPE_V);
}

static void testFpuExceptions(void) {
	// an enabled invalid operation traps, FRn left alone
	fresh();
	fpscr(SH4_FPE_V << SH4_FPSCR_ENABLE_SHIFT);
	cpu.regs.fr[1] = 0x7FC00000;  // a signaling NaN on the SH-4
	cpu.regs.fr[2] = f2u(1.0f);
	one(0xF120);
	CHECK("sNaN traps", cpu.expevt, SH4_EXC_FPU);
	CHECK("sNaN's SPC", cpu.regs.spc, CODE);
	CHECK("sNaN leaves FRn", cpu.regs.fr[1], 0x7FC00000);
	// not enabled: the SH-4's quiet NaN
	fresh();
	cpu.regs.fr[1] = 0x7FC00000;
	cpu.regs.fr[2] = f2u(1.0f);
	one(0xF120);
	CHECK("sNaN gives qNaN", cpu.regs.fr[1], SH4_QNAN_S);
	CHECK("no trap", exceptions, 0);
	// a denormalized operand with DN clear: the FPU error, which always traps
	fresh();
	cpu.regs.fr[1] = 0x00000001;
	cpu.regs.fr[2] = f2u(1.0f);
	one(0xF120);
	CHECK("denormal traps", cpu.expevt, SH4_EXC_FPU);
	CHECK("denormal's cause", cause(), SH4_FPE_E);
	// with DN set it is a zero
	fresh();
	fpscr(SH4_FPSCR_DN);
	cpu.regs.fr[1] = 0x00000001;
	cpu.regs.fr[2] = f2u(1.0f);
	one(0xF120);
	CHECK("denormal as zero", cpu.regs.fr[1], f2u(1.0f));
	// division by zero
	fresh();
	cpu.regs.fr[1] = f2u(-1.0f);
	cpu.regs.fr[2] = 0;
	one(0xF123);
	CHECK("1/0", cpu.regs.fr[1], 0xFF800000);
	CHECK("1/0's cause", cause(), SH4_FPE_Z);
	// any of O, U or I enabled traps an arithmetic instruction, even when it raised none (6.5)
	fresh();
	fpscr(SH4_FPE_I << SH4_FPSCR_ENABLE_SHIFT);
	cpu.regs.fr[1] = f2u(1.0f);
	cpu.regs.fr[2] = f2u(1.0f);
	one(0xF120);
	CHECK("I enabled traps an exact FADD", cpu.expevt, SH4_EXC_FPU);
}

static void testConversions(void) {
	static const struct {
		float in;
		uint32_t out;
		bool invalid;
	} ftrc[] = {
		{ 3.9f, 3, false },
		{ -3.9f, (uint32_t) -3, false },
		{ 2147483648.0f, 0x7FFFFFFF, true },
		{ -2147483648.0f, 0x80000000, false },
		{ -2147483904.0f, 0x80000000, true },
		{ INFINITY, 0x7FFFFFFF, true },
		{ -INFINITY, 0x80000000, true },
	};
	for (size_t i = 0; i < sizeof(ftrc) / sizeof(ftrc[0]); ++i) {
		fresh();
		cpu.regs.fr[5] = f2u(ftrc[i].in);
		one(0xF53D);  // FTRC FR5,FPUL
		CHECK("FTRC", cpu.regs.fpul, ftrc[i].out);
		CHECK("FTRC's invalid", cause(), ftrc[i].invalid ? SH4_FPE_V : 0);
	}
	fresh();
	cpu.regs.fr[5] = 0x7FBFFFFF;  // a quiet NaN
	one(0xF53D);
	CHECK("FTRC of a NaN", cpu.regs.fpul, 0x80000000);
	// FLOAT, inexact past 24 bits
	fresh();
	cpu.regs.fpul = 0x01000001;
	one(0xF62D);  // FLOAT FPUL,FR6
	CHECK("FLOAT", cpu.regs.fr[6], f2u(16777216.0f));
	CHECK("FLOAT's inexact", cause(), SH4_FPE_I);
	// FCNVDS toward zero
	fresh();
	fpscr(SH4_FPSCR_PR | 1);
	sh4SetDR(&cpu, 4, d2u(1.0 / 3.0));
	one(0xF4BD);  // FCNVDS DR4,FPUL
	CHECK("FCNVDS toward zero", cpu.regs.fpul, 0x3EAAAAAA);
}

static void testFpuMoves(void) {
	// FSCA: a quarter turn is 0x4000
	static const struct {
		uint32_t angle, sin, cos;
	} fsca[] = {
		{ 0x0000, 0x00000000, 0x3F800000 },
		{ 0x4000, 0x3F800000, 0x00000000 },
		{ 0x8000, 0x00000000, 0xBF800000 },
		{ 0xC000, 0xBF800000, 0x00000000 },
		{ 0x12000, 0x3F3504F3, 0x3F3504F3 },
	};
	for (size_t i = 0; i < sizeof(fsca) / sizeof(fsca[0]); ++i) {
		fresh();
		cpu.regs.fpul = fsca[i].angle;
		one(0xF4FD);  // FSCA FPUL,DR4
		CHECK("FSCA's sine", cpu.regs.fr[4], fsca[i].sin);
		CHECK("FSCA's cosine", cpu.regs.fr[5], fsca[i].cos);
		CHECK("FSCA's inexact", cause(), SH4_FPE_I);
	}
	// the chip's own values (a console's table): not symmetric about a quarter turn, and the sine of
	// the angle just past a half turn is the negated one
	fresh();
	cpu.regs.fpul = 0x0001;
	one(0xF4FD);
	CHECK("FSCA H'0001", cpu.regs.fr[4], 0x38C91000);
	fresh();
	cpu.regs.fpul = 0x7FFF;
	one(0xF4FD);
	CHECK("FSCA H'7FFF", cpu.regs.fr[4], 0x38C90800);
	fresh();
	cpu.regs.fpul = 0x8001;
	one(0xF4FD);
	CHECK("FSCA H'8001", cpu.regs.fr[4], 0xB8C91000);
	// rounding toward zero: the cosine of 0 is just below 1
	fresh();
	fpscr(1);
	cpu.regs.fpul = 0x0000;
	one(0xF4FD);
	CHECK("FSCA toward zero", cpu.regs.fr[5], 0x3F7FFFFF);
	// inexact enabled: a trap, FR4 and FR5 left alone, the cause set all the same
	fresh();
	fpscr(SH4_FPE_I << SH4_FPSCR_ENABLE_SHIFT);
	cpu.regs.fpul = 0x2000;
	cpu.regs.fr[4] = cpu.regs.fr[5] = 0x12345678;
	one(0xF4FD);
	CHECK("FSCA with I enabled traps", cpu.expevt, SH4_EXC_FPU);
	CHECK("FSCA's trap leaves FR4", cpu.regs.fr[4], 0x12345678);
	CHECK("FSCA's trap leaves FR5", cpu.regs.fr[5], 0x12345678);
	CHECK("FSCA's trap sets the cause", cause(), SH4_FPE_I);
	// PR set: nothing at all, not even the cause
	fresh();
	fpscr(SH4_FPSCR_PR);
	cpu.regs.fpul = 0x2000;
	cpu.regs.fr[4] = 0x12345678;
	one(0xF4FD);
	CHECK("FSCA with PR set", cpu.regs.fr[4], 0x12345678);
	CHECK("FSCA with PR set: no cause", cause(), 0);
	CHECK("FSCA with PR set: no trap", exceptions, 0);
	// FRCHG swaps the banks; FSCHG toggles SZ
	fresh();
	cpu.regs.fr[0] = 1;
	cpu.regs.xf[0] = 2;
	one(0xFBFD);
	CHECK("FRCHG", cpu.regs.fr[0], 2);
	CHECK("FRCHG's FR", (cpu.regs.fpscr & SH4_FPSCR_FR) != 0, 1);
	one(0xF3FD);
	CHECK("FSCHG", (cpu.regs.fpscr & SH4_FPSCR_SZ) != 0, 1);
	// with SZ set, FMOV moves pairs: the even register at the lower address
	fresh();
	fpscr(SH4_FPSCR_SZ);
	cpu.regs.fr[2] = 0xAAAAAAAA;
	cpu.regs.fr[3] = 0xBBBBBBBB;
	cpu.regs.r[1] = DATA;
	one(0xF12A);  // FMOV DR2,@R1
	CHECK("FMOV DR2's low address", rd(DATA, 4), 0xAAAAAAAA);
	CHECK("FMOV DR2's high address", rd(DATA + 4, 4), 0xBBBBBBBB);
	// XD2 (odd register number): the other bank's pair
	cpu.regs.r[1] = DATA;
	one(0xF318);  // FMOV @R1,XD2
	CHECK("FMOV to XD2", cpu.regs.xf[2], 0xAAAAAAAA);
	CHECK("FMOV to XD2's second", cpu.regs.xf[3], 0xBBBBBBBB);
	// FIPR: 1*5 + 2*6 + 3*7 + 4*8 into FR7
	fresh();
	for (int i = 0; i < 4; ++i) {
		cpu.regs.fr[i] = f2u((float) (i + 1));
		cpu.regs.fr[4 + i] = f2u((float) (i + 5));
	}
	one(0xF4ED);  // FIPR FV0,FV4
	CHECK("FIPR", cpu.regs.fr[7], f2u(70.0f));
	// The rest of FIPR's, FTRV's and FSRRA's checks are as measured on a console (src/sh4/sh4fipr.h's
	// source). A finite FIPR is always inexact, even when exact.
	CHECK("FIPR's inexact", cause(), SH4_FPE_I);
	// with underflow enabled, a trap whether or not it underflows, leaving FR7 alone
	fresh();
	fpscr(SH4_FPE_U << SH4_FPSCR_ENABLE_SHIFT);
	cpu.regs.fr[0] = cpu.regs.fr[4] = f2u(1.0f);
	cpu.regs.fr[7] = 0x12345678;
	one(0xF4ED);
	CHECK("FIPR with U enabled traps", cpu.expevt, SH4_EXC_FPU);
	CHECK("FIPR's trap leaves FR7", cpu.regs.fr[7], 0x12345678);
	CHECK("FIPR's trap sets the cause", cause(), SH4_FPE_I);
	// an exact zero sum: +0, inexact and underflow
	fresh();
	cpu.regs.fr[0] = f2u(-1.0f);
	cpu.regs.fr[1] = cpu.regs.fr[4] = cpu.regs.fr[5] = f2u(1.0f);
	cpu.regs.fr[7] = 0x12345678;
	one(0xF4ED);
	CHECK("FIPR's zero", cpu.regs.fr[7], 0);
	CHECK("FIPR's zero underflows", cause(), SH4_FPE_I | SH4_FPE_U);
	// two infinities of the same sign take product 0's sign: -1 + inf + inf is -inf
	fresh();
	cpu.regs.fr[0] = f2u(-1.0f);
	cpu.regs.fr[1] = cpu.regs.fr[2] = 0x7F800000;
	cpu.regs.fr[4] = cpu.regs.fr[5] = cpu.regs.fr[6] = f2u(1.0f);
	one(0xF4ED);
	CHECK("FIPR's infinities", cpu.regs.fr[7], 0xFF800000);
	CHECK("FIPR's infinities: no cause", cause(), 0);
	// infinity times zero
	fresh();
	cpu.regs.fr[0] = 0x7F800000;
	one(0xF4ED);
	CHECK("FIPR of infinity times zero", cpu.regs.fr[7], 0x7FBFFFFF);
	CHECK("FIPR of infinity times zero: invalid", cause(), SH4_FPE_V);
	// PR set: nothing at all, but a trap if inexact is enabled
	fresh();
	fpscr(SH4_FPSCR_PR);
	cpu.regs.fr[0] = cpu.regs.fr[4] = f2u(1.0f);
	one(0xF4ED);
	CHECK("FIPR with PR set", cpu.regs.fr[7], 0);
	CHECK("FIPR with PR set: no cause", cause(), 0);
	CHECK("FIPR with PR set: no trap", exceptions, 0);
	fresh();
	fpscr(SH4_FPSCR_PR | SH4_FPE_I << SH4_FPSCR_ENABLE_SHIFT);
	one(0xF4ED);
	CHECK("FIPR with PR set and I enabled traps", cpu.expevt, SH4_EXC_FPU);
	// FTRV with the identity
	fresh();
	for (int i = 0; i < 16; ++i) {
		cpu.regs.xf[i] = i % 5 ? 0 : f2u(1.0f);
	}
	for (int i = 0; i < 4; ++i) {
		cpu.regs.fr[8 + i] = f2u((float) (i * 3 - 4));
	}
	one(0xF9FD);  // FTRV XMTRX,FV8
	for (int i = 0; i < 4; ++i) {
		CHECK("FTRV by the identity", cpu.regs.fr[8 + i], f2u((float) (i * 3 - 4)));
	}
	CHECK("FTRV's inexact", cause(), SH4_FPE_I);
	// PR set: nothing at all, but a trap if invalid, overflow, underflow or inexact is enabled
	fresh();
	fpscr(SH4_FPSCR_PR | SH4_FPE_V << SH4_FPSCR_ENABLE_SHIFT);
	cpu.regs.xf[0] = cpu.regs.fr[8] = f2u(1.0f);
	one(0xF9FD);
	CHECK("FTRV with PR set and V enabled traps", cpu.expevt, SH4_EXC_FPU);
	CHECK("FTRV with PR set leaves FR8", cpu.regs.fr[8], f2u(1.0f));
	CHECK("FTRV with PR set: no cause", cause(), 0);
	// FSRRA
	static const struct {
		uint32_t in, out, cause;
	} fsrra[] = {
		{ 0x40800000, 0x3F000000, SH4_FPE_I },  // 4: 0.5, and inexact
		{ 0x3F800000, 0x3F800000, SH4_FPE_I },  // 1
		{ 0x40000000, 0x3F3504F3, SH4_FPE_I },  // 2
		{ 0x7F800000, 0x00000000, 0 },          // +infinity: +0
		{ 0x80000000, 0xFF800000, SH4_FPE_Z },  // -0: -infinity
		{ 0xBF800000, 0x7FBFFFFF, SH4_FPE_V },  // -1
		{ 0x7FC00000, 0x7FBFFFFF, SH4_FPE_V },  // a signaling NaN
	};
	for (size_t i = 0; i < sizeof(fsrra) / sizeof(fsrra[0]); ++i) {
		fresh();
		cpu.regs.fr[3] = fsrra[i].in;
		one(0xF37D);  // FSRRA FR3
		CHECK("FSRRA", cpu.regs.fr[3], fsrra[i].out);
		CHECK("FSRRA's cause", cause(), fsrra[i].cause);
	}
	// a positive denormalized number with DN clear: the FPU error, which traps
	fresh();
	cpu.regs.fr[3] = 0x00000001;
	one(0xF37D);
	CHECK("FSRRA of a denormalized number traps", cpu.expevt, SH4_EXC_FPU);
	CHECK("FSRRA's FPU error", cause(), SH4_FPE_E);
	CHECK("FSRRA's trap leaves FR3", cpu.regs.fr[3], 0x00000001);
	// with inexact enabled, a trap on every operand
	fresh();
	fpscr(SH4_FPE_I << SH4_FPSCR_ENABLE_SHIFT);
	cpu.regs.fr[3] = 0x7F800000;
	one(0xF37D);
	CHECK("FSRRA with I enabled traps", cpu.expevt, SH4_EXC_FPU);
	CHECK("FSRRA's trap leaves FR3 alone", cpu.regs.fr[3], 0x7F800000);
	// PR set: nothing at all
	fresh();
	fpscr(SH4_FPSCR_PR);
	cpu.regs.fr[3] = f2u(4.0f);
	one(0xF37D);
	CHECK("FSRRA with PR set", cpu.regs.fr[3], f2u(4.0f));
	CHECK("FSRRA with PR set: no cause", cause(), 0);
	CHECK("FSRRA with PR set: no trap", exceptions, 0);
}

int main(void) {
	testDecode();
	testDiv1();
	testMac();
	testBanks();
	testExceptions();
	testRteSleep();
	testP4();
	testMmu();
	testOcRam();
	testModules();
	testRounding();
	testFpuExceptions();
	testConversions();
	testFpuMoves();
	printf("sh4test: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
