/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The interpreter's blocks (src/sh4/blocks.inc) against the interpreter an instruction at a time: random SH-4
// programs, each run on two machines from the same state. After each, every register, the clock, the on-chip
// modules, the store queues and the memory the program was in must be the same; all of RAM, video RAM and sound
// RAM are compared as it goes. Then random searches of the TLBs (searches()). Usage: blockstest [first count [-v]]
// (-v tells how often each instruction ran).

#include "dc.c"

enum { WINDOW = 0x10000, CODE = 0x200 };  // the RAM a program works in, and the halfwords of its code
static uint64_t seed;
static uint32_t rnd(void) {
	seed += 0x9E3779B97F4A7C15ull;
	uint64_t z = seed;
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	return (uint32_t) ((z ^ (z >> 31)) >> 16);
}
static bool chance(unsigned percent) { return rnd() % 100 < percent; }

static const char* const encodings[] = {
	"",
#define SH4_OP(name, encoding, clocks, flags) encoding,
#include "sh4/sh4-ops.h"
#undef SH4_OP
};
static const char* const names[] = {
	"ILLEGAL",
#define SH4_OP(name, encoding, clocks, flags) #name,
#include "sh4/sh4-ops.h"
#undef SH4_OP
};
enum { OPS = sizeof(encodings) / sizeof(encodings[0]) };
static uint64_t ran[OPS];

static uint16_t made(unsigned id) {
	uint16_t op = (uint16_t) rnd();
	for (unsigned i = 0; i < 16; ++i) {
		char c = encodings[id][i];
		if (c == '0' || c == '1') {
			op = (op & ~(0x8000u >> i)) | (c == '1' ? 0x8000u >> i : 0);
		}
	}
	return op;
}

static uint32_t aBase, codeAt;
// An address the programs should meet: mostly in the window, mostly aligned
static uint32_t address(void) {
	static const uint32_t areas[] = { 0x0C000000, 0x8C000000, 0xAC000000, 0x8D000000, 0x0F000000, 0x8E000000 };
	uint32_t a;
	unsigned k = rnd() % 100;
	if (k < 74) {
		a = areas[rnd() % 6] + aBase + rnd() % WINDOW;
	} else if (k < 80) {
		a = areas[rnd() % 3] + codeAt - 8 + rnd() % (chance(30) ? 16 : 2 * CODE);  // over the code, its start above all
	} else if (k < 85) {
		a = (rnd() & 1 ? 0xA4000000 : 0xA5000000) + rnd() % 0x800000;  // video RAM
	} else if (k < 90) {
		a = 0xE0000000 + (chance(40) ? codeAt + rnd() % (2 * CODE) : rnd() & 0x3FFFFFF);  // store queues, bursts over the code among them
	} else if (k < 92) {
		a = 0x7C000000 + rnd() % 0x4000;  // the operand cache's RAM
	} else if (k < 94) {
		a = 0xFFD80000 + rnd() % 0x30;  // the timers
	} else if (k < 95) {
		a = 0xA0000000 + rnd() % 0x200000;  // the boot ROM
	} else if (k < 96) {
		a = 0xA05F6900 + rnd() % 0x40;  // the interrupts
	} else if (k < 97) {
		a = 0xA0800000 + rnd() % 0x200000;  // sound RAM
	} else if (chance(60)) {
		// the machine's other registers: the MMU's and the cache's, the DMA controller's, the serial ports', the
		// interrupt controller's, the drive's, Holly's, and the sound side's
		static const uint32_t some[] = { 0xFF000000, 0xFF000010, 0xFF000010, 0xFF00001C, 0xFF000038, 0xFFA00000, 0xFFA00020, 0xFFE80000, 0xFFE00000, 0xFFD00000, 0xFFC00000, 0xA05F7080, 0xA05F7000, 0xA05F6800, 0xA05F8000, 0xA05F8100, 0xA0700000, 0xA0702800, 0xF6000000, 0xF7000000 };
		a = some[rnd() % 20] + (chance(60) ? 0 : rnd() % 0x40 & ~3u);
	} else {
		a = rnd();
	}
	return chance(94) ? a & ~7u : a;
}
static uint32_t number(void) {
	static const uint32_t some[] = { 0, 1, 0xFFFFFFFF, 0x80000000, 0x7FFFFFFF, 0x3F800000, 0xBF800000, 0x7F800000, 0x7FC00000, 0x7FBFFFFF, 0x00000001, 0x807FFFFF, 31, 32, 0xFFFFFFE0, 0x4F000000 };
	unsigned k = rnd() % 10;
	return k < 3 ? some[rnd() % 16] : k < 5 ? rnd() % 256 : k < 7 ? 0x3F000000 + (rnd() & 0x81FFFFFF) : rnd();
}

static uint16_t instruction(void) {
	unsigned k = rnd() % 100;
	if (k < 8) {
		return made(chance(50) ? SH4_OP_BF : SH4_OP_BT) & 0xFF1F;  // short and mostly on
	}
	if (k < 12) {
		return (made(chance(50) ? SH4_OP_BFS : SH4_OP_BTS) & 0xFF00) | (rnd() & 1 ? rnd() % 24 : 0xE0 + rnd() % 32);
	}
	if (k < 14) {
		return (made(chance(50) ? SH4_OP_BRA : SH4_OP_BSR) & 0xF000) | (rnd() & 1 ? rnd() % 48 : 0xFD0 + rnd() % 48);
	}
	if (k < 15) {
		return (uint16_t) rnd();
	}
	unsigned id = 1 + rnd() % (OPS - 1);
	if ((id == SH4_OP_SLEEP || id == SH4_OP_LDCSR || id == SH4_OP_LDCMSR || id == SH4_OP_TRAPA || id == SH4_OP_RTE || id == SH4_OP_LDTLB) && chance(80)) {
		id = SH4_OP_MOVLL;
	}
	return made(id);
}

// A loop as programs wait in, going round until something it reads changes; mostly harmless instructions
// (R8-R14 point into the window and stay), now and then any other. Calls and stack included.
static uint16_t waiting(void) {
	static const uint16_t some[] = {
		0x6082, 0x6081, 0x6080, 0x5080, 0x8480, 0x8580, 0x2008, 0x3000, 0x3002, 0x600C, 0x6003, 0xE000, 0xD000, 0x9000, 0x0009, 0x6007, 0x4011, 0x0029,  // reads and tests
		0x2802, 0x1801, 0x0083,  // stores, and PREF
	};
	if (chance(3)) {
		return instruction();
	}
	unsigned k = rnd() % (chance(12) ? 21 : 18);
	uint16_t op = some[k], low = rnd() & 7, high = rnd() % 7;
	switch (k) {
	case 0: case 1: case 2: case 3: return op | low << 8 | high << 4 | (k == 3 ? rnd() & 15 : 0);
	case 4: case 5: return op | high << 4 | (rnd() & 15);
	case 11: case 12: case 13: return op | low << 8 | (rnd() & 0x3F);
	case 14: case 17: return op | (k == 17 ? low << 8 : 0);
	case 16: return op | low << 8;
	case 18: case 19: return op | high << 8 | (rnd() & 7) << 4;
	case 20: return op | high << 8 | 0x800;
	default: return op | low << 8 | (rnd() & 7) << 4;
	}
}

static struct DC* A;
static struct DC* B;
static void put16(uint32_t at, uint16_t v) {
	memcpy(A->ram + at, &v, 2);
	if (B->ramCode[at >> 2]) {
		blocksWritten(B, at, 2);
	}
	memcpy(B->ram + at, &v, 2);
}
// The same outside state for both. (What a machine points to stays its own.)
static void both(uint32_t offset, const void* v, size_t size) {
	memmove((char*) A + offset, v, size);  // (v may be there already)
	memcpy((char*) B + offset, v, size);
}
#define SET(field, value) do { __typeof__(A->field) v_ = (value); both(offsetof(struct DC, field), &v_, sizeof(v_)); } while (0)

// Balanced float is the host's arithmetic, and which of two NaNs an x86 addition or multiplication gives goes by
// the order the compiler put them in: any two are the same there, and B gets A's
static void sameNaNs(void) {
	uint32_t* a = &A->cpu.regs.fpul;  // (FPUL, then FR0-15 and XF0-15)
	uint32_t* b = &B->cpu.regs.fpul;
	for (unsigned i = 0; A->leanFloat && i < 33; ++i) {
		if ((a[i] & 0x7FFFFFFF) > 0x7F800000 && (b[i] & 0x7FFFFFFF) > 0x7F800000) {
			b[i] = a[i];
		}
	}
}

static bool same(uint64_t n, bool whole) {
	const char* what = NULL;
	sameNaNs();
	if (memcmp(&A->cpu.regs, &B->cpu.regs, sizeof(A->cpu.regs))) what = "registers";
	else if (A->cpu.cycles != B->cpu.cycles) what = "clock";
	else if (memcmp(&A->cpu, &B->cpu, sizeof(A->cpu))) what = "the CPU's modules";
	else if (memcmp(A->ram + aBase, B->ram + aBase, WINDOW)) what = "RAM";
	else if (memcmp(A->holly.pvr, B->holly.pvr, sizeof(A->holly.pvr))) what = "Holly";
	else if (A->nextEvent != B->nextEvent || A->holly.fields != B->holly.fields) what = "the machine's events";
	else if (whole && memcmp(A->ram, B->ram, A->ramMask + 1)) what = "RAM (all)";
	else if (whole && memcmp(A->holly.vram, B->holly.vram, A->holly.vramMask + 1)) what = "video RAM";
	else if (whole && memcmp(A->aica.ram, B->aica.ram, 0x200000)) what = "sound RAM";
	if (what) {
		printf("program %llu: %s differ (PC %08X and %08X, clock %llu and %llu)\n", (unsigned long long) n, what, A->cpu.regs.pc, B->cpu.regs.pc,
			(unsigned long long) A->cpu.cycles, (unsigned long long) B->cpu.cycles);
		for (unsigned i = 0; i < sizeof(A->cpu.regs) / 4; ++i) {
			uint32_t a = ((uint32_t*) A)[i], b = ((uint32_t*) B)[i];
			if (a != b) printf("  word %u: %08X and %08X\n", i, a, b);
		}
		for (unsigned i = sizeof(A->cpu.regs) / 4, shown = 0; i < sizeof(A->cpu) / 4 && shown < 8; ++i) {
			uint32_t a = ((uint32_t*) A)[i], b = ((uint32_t*) B)[i];
			if (a != b) printf("  the CPU's word %u (at %u): %08X and %08X\n", i, 4 * i, a, b), ++shown;
		}
	}
	return !what;
}

// A loop as games poll in: something is read, a bit of it tested, and a time round is another when it's set; the rest is
// as it was at the end of every one. What is read: a word the interrupt counts on, the sound side's timer A, or the loop's own code
// (an immediate the interrupt counts on, in a branch's slot for some).
static uint32_t pollAt;  // where the interrupt counts, or 0
static int pollReg = -1;  // the register with the address
static uint32_t pollFrom;
static void pollingProgram(void) {
	unsigned at = 0, kind = rnd() % 4, h = rnd() % 7;
	pollReg = -1, pollAt = 0;
	for (unsigned n = rnd() % 3; n; --n) {
		put16(codeAt + 2 * at++, chance(50) ? 0x0009 : (uint16_t) (0x6103 | (rnd() % 4) << 8 | (rnd() % 7) << 4 | 0x80));  // NOP; MOV R8-R14,R1-R4
	}
	if (kind < 2) {
		pollReg = (int) (8 + h);
		pollFrom = kind ? 0xA0702890 : 0x8C000000 + aBase + 0x8000 + (rnd() % 0x1000 & ~3u);
		pollAt = kind ? 0 : pollFrom;
		put16(codeAt + 2 * at++, (uint16_t) (0x6082 | h << 4));  // MOV.L @Rh,R0
	} else {
		while ((codeAt + 2 * at + (kind == 3 ? 2 : 0)) & 3) {
			put16(codeAt + 2 * at++, 0x0009);
		}
		if (kind == 3) {
			put16(codeAt + 2 * at++, 0xA000);  // BRA to just past its slot
		}
		pollAt = 0x8C000000 + codeAt + 2 * at;
		put16(codeAt + 2 * at++, (uint16_t) (0xE000 | (rnd() & 0x7F)));  // MOV #n,R0
		put16(codeAt + 2 * at++, 0x0009);
	}
	put16(codeAt + 2 * at++, (uint16_t) (0xC800 | 1u << (kind == 1 ? rnd() % 8 : rnd() % 2)));  // TST #n,R0
	// What a set bit does: R7 counts, or that time round only takes longer
	unsigned const longer = chance(30) ? 0 : 1 + rnd() % 5;
	put16(codeAt + 2 * at++, (uint16_t) (0x8900 | (longer ? longer - 1 : 0)));  // BT past it
	put16(codeAt + 2 * at++, longer ? 0x0009 : 0x7701);  // NOP; ADD #1,R7
	for (unsigned n = 1; n < longer; ++n) {
		put16(codeAt + 2 * at++, 0x0009);
	}
	put16(codeAt + 2 * at++, 0xE000);  // MOV #0,R0
	put16(codeAt + 2 * at++, 0x0018);  // SETT
	put16(codeAt + 2 * at, 0xA000 | (0xFFE - at)), ++at;
	put16(codeAt + 2 * at, 0x0009);
}

static void waitingInterrupt(void);
static void waitingProgram(void) {
	pollReg = -1, pollAt = 0;
	if (chance(40)) {
		pollingProgram();
		waitingInterrupt();
		return;
	}
	unsigned at = 0, body = 1 + rnd() % 14;
	bool call = chance(50), masked = chance(40);
	if (masked) {  // the interrupt mask up for a part of the loop: STC SR,R0; OR #H'F0,R0; LDC R0,SR
		static const uint16_t up[] = { 0x0002, 0xCBF0, 0x400E };
		for (unsigned i = 0; i < 3; ++i) put16(codeAt + 2 * at++, up[i]);
	}
	for (unsigned i = 0; i < body; ++i) {
		put16(codeAt + 2 * at++, waiting());
		if (chance(15)) {
			put16(codeAt + 2 * at++, (chance(50) ? 0x8900 : 0x8B00) | rnd() % 3);  // BT, BF
		}
	}
	if (call) {  // STS.L PR,@-R15; BSR; a slot; LDS.L @R15+,PR
		put16(codeAt + 2 * at++, 0x4F22);
		put16(codeAt + 2 * at, 0xB000 | (0x80 - at - 2)), ++at;
		put16(codeAt + 2 * at++, waiting());
		put16(codeAt + 2 * at++, 0x4F26);
		unsigned len = rnd() % 8;
		for (unsigned i = 0; i < len; ++i) {
			put16(codeAt + 2 * (0x80 + i), waiting());
		}
		put16(codeAt + 2 * (0x80 + len), 0x000B);
		put16(codeAt + 2 * (0x81 + len), waiting());
	}
	if (masked) {  // and down: STC SR,R0; MOV #H'0F,R1; SHLL2 R1 twice; NOT R1,R1; AND R1,R0; LDC R0,SR
		static const uint16_t down[] = { 0x0002, 0xE10F, 0x4108, 0x4108, 0x6117, 0x2019, 0x400E };
		for (unsigned i = 0; i < 7; ++i) put16(codeAt + 2 * at++, down[i]);
	}
	put16(codeAt + 2 * at, 0xA000 | (0xFFE - at)), ++at;
	put16(codeAt + 2 * at, waiting());
	waitingInterrupt();
}

// the interrupt: the timer's flag cleared, a word in the window counted on for some
static void waitingInterrupt(void) {
	uint32_t handler = aBase + 0xC000 + 0x600;
	put16(handler, 0x2101), handler += 2;  // MOV.W R0,@R1
	if (pollAt || chance(70)) {
		static const uint16_t count[] = { 0x6322, 0x7301, 0x2232, 0xE300 };  // R3 as it was, or no loop is ever the same again
		for (unsigned i = 0; i < 4; ++i) put16(handler, count[i]), handler += 2;
	}
	put16(handler, 0x002B);
	put16(handler + 2, 0x0009);
}

// A loop that maps a page to one place in RAM and then the other, and calls what is there, which goes on through a
// second page: the blocks have to notice, and mark both fetches
static void remapping(struct SH4* S) {
	uint32_t const at[3] = { aBase + 0x9000, aBase + 0xA000, aBase + 0xB000 }, va = chance(50) ? 0x30000000 : 0xC0000000;
	static const uint16_t loop[] = { 0x2212, 0x213A, 0x0038, 0x0009, 0x6942, 0x6A62, 0x470B, 0x0009, 0x440B, 0x0009, 0x4510, 0x8BF3, 0xAFFE, 0x0009 };
	// MOV.L R1,@R2 (PTEL); XOR R3,R1; LDTLB; MOV.L @R4,R9; MOV.L @R6,R10; JSR @R7; JSR @R4; DT R5; BF
	for (unsigned i = 0; i < 14; ++i) put16(codeAt + 2 * i, loop[i]);
	bool const stays = chance(40);  // the page stays where it is, and what the fetches found with it
	if (stays) put16(codeAt + 4, 0x0009);
	for (unsigned k = 0; k < 3; ++k) {
		unsigned len = rnd() % 6;
		for (unsigned i = 0; i < len; ++i) put16(at[k] + 2 * i, (uint16_t) (0x7000 | (8 + rnd() % 7) << 8 | (rnd() & 0xFF)));  // ADD
		put16(at[k] + 2 * len, k == 2 ? 0x000B : 0x462B);  // RTS, or JMP @R6
		put16(at[k] + 2 * len + 2, 0x0009);
		put16(at[k] + 0x40, 0x000B);  // (another place in the page, called first: after it the ITLB has the page)
		put16(at[k] + 0x42, (uint16_t) (0x7800 | (rnd() & 0xFF)));
	}
	memset(S->utlb, 0, sizeof(S->utlb));
	S->mmucr = SH4_MMUCR_AT | (rnd() % 60) << 10;
	S->utlb[60 + rnd() % 4] = (struct SH4Tlb) { va + 0x1000, (0x0C000000 + at[2]) | 0x174, 0 };
	if (stays) S->utlb[0] = (struct SH4Tlb) { va, (0x0C000000 + at[0]) | 0x174, 0 };
	S->pteh = va;
	S->regs.sr = SH4_SR_MD | (rnd() & 0x3F3);
	S->regs.r[1] = (0x0C000000 + at[0]) | 0x174;
	S->regs.r[2] = 0xFF000004;
	S->regs.r[3] = at[0] ^ at[1];
	S->regs.r[4] = va;
	S->regs.r[5] = 2 + rnd() % 30;
	S->regs.r[6] = va + 0x1000;
	S->regs.r[7] = va + 0x40;
	S->regs.pc = 0x8C000000 + codeAt;
}

// Programs first to first + count - 1; waits: loops that wait; thread: the tile accelerator on its thread; remaps:
// loops that map their code elsewhere
static uint64_t programs(uint64_t first, uint64_t count, bool waits, bool thread, bool remaps, bool show) {
	uint64_t clocks = 0, wrong = 0;
	A = dcCreate();
	B = dcCreate();
	uint8_t* bios = malloc(DC_BIOS_SIZE);
	seed = 12345;
	for (unsigned i = 0; i < DC_BIOS_SIZE; i += 2) {
		uint16_t op = instruction();
		memcpy(bios + i, &op, 2);
	}
	dcLoadBios(A, bios, DC_BIOS_SIZE);
	dcLoadBios(B, bios, DC_BIOS_SIZE);
	dcReset(A);
	dcReset(B);
	if (!dcSetBlocks(B, true)) return 1;
	if (thread) {
		dcSetTaThread(A, true);
		dcSetTaThread(B, true);
	}
	for (uint64_t n = first; n < first + count; ++n) {
		seed = n * 0xD1342543DE82EF95ull + 1;
		if (n % 256 == 0) {  // the machine new, whatever the programs did to it
			dcReset(A);
			dcReset(B);
		}
		aBase = (rnd() % 64) * 0x40000;
		codeAt = aBase + (rnd() % 8) * 0x1000 + (chance(20) ? 0xF80 : 0) + (chance(40) ? 4 : 0);
		if (chance(3)) {  // against the end of RAM
			aBase = DC_RAM_SIZE - WINDOW;
			codeAt = DC_RAM_SIZE - 2 * CODE;
		}
		for (unsigned i = 0; i < CODE; ++i) {
			put16(codeAt + 2 * i, instruction());
		}
		// the exceptions' and interrupts' handlers: a few instructions and RTE
		uint32_t vbr = aBase + 0xC000;
		static const uint32_t handlers[] = { 0x100, 0x400, 0x600 };
		for (unsigned h = 0; h < 3; ++h) {
			unsigned len = rnd() % 12;
			for (unsigned i = 0; i < len; ++i) {
				put16(vbr + handlers[h] + 2 * i, instruction());
			}
			// on past the instruction, mostly: STC SPC,R0; ADD #2,R0; LDC R0,SPC; RTE; NOP
			static const uint16_t on[] = { 0x0042, 0x7002, 0x404E, 0x002B, 0x0009 };
			for (unsigned i = 0; i < 5; ++i) {
				put16(vbr + handlers[h] + 2 * (len + i), on[i]);
			}
		}
		for (unsigned i = 0; i < 64; ++i) {  // some data
			put16(aBase + (rnd() % WINDOW & ~1u), (uint16_t) number());
		}
		if (waits) {
			waitingProgram();
		}
		struct SH4 S = A->cpu;
		for (unsigned i = 0; i < 24; ++i) {
			*(i < 16 ? &S.regs.r[i] : &S.regs.rbank[i - 16]) = chance(65) ? address() : number();
		}
		for (unsigned i = 0; i < 16; ++i) {
			S.regs.fr[i] = number();
			S.regs.xf[i] = number();
		}
		S.regs.sr = (chance(n % 4 ? 97 : 40) ? SH4_SR_MD : 0) | (chance(30) ? SH4_SR_RB : 0) | (chance(20) ? SH4_SR_BL : 0) | (chance(20) ? SH4_SR_FD : 0) | (rnd() & 0x3F3);
		S.regs.gbr = address();
		S.regs.vbr = 0x8C000000 + vbr;
		S.regs.ssr = SH4_SR_MD | (chance(20) ? SH4_SR_FD : 0) | (rnd() & 0x3F3);  // (RTE turns the FPU on and off)
		S.regs.spc = 0x8C000000 + codeAt;
		S.regs.sgr = address();
		S.regs.dbr = address();
		S.regs.mach = number();
		S.regs.macl = number();
		S.regs.pr = 0x8C000000 + codeAt + 2 * (rnd() % CODE);
		S.regs.pc = chance(96) ? (chance(50) ? 0x8C000000 : 0xAC000000) + codeAt : 0xA0000000 + (rnd() % DC_BIOS_SIZE & ~1u);
		S.regs.fpscr = (chance(20) ? SH4_FPSCR_PR : 0) | (chance(25) ? SH4_FPSCR_SZ : 0) | (chance(80) ? SH4_FPSCR_DN : 0) | (chance(8) ? rnd() & 0xF80 : 0) | (chance(15) ? 1 : 0) | (chance(20) ? SH4_FPSCR_FR : 0);
		S.regs.fpul = number();
		S.qacr[0] = (4 >> (rnd() % 3 * 2 % 3)) << 2;
		S.qacr[1] = chance(5) ? rnd() & 0x1C : chance(70) ? 0x10 : chance(50) ? 0x0C : 0x04;
		if (chance(50)) {  // a list's polygon and its end in the store queues, for the tile accelerator
			memset(S.sq, 0, sizeof(S.sq));
			S.sq[0][0] = 0x80000000 | (rnd() % 5) << 24;
		}
		// the MMU on for some, with pages over the RAM's window, the store queues and the video RAM
		S.mmucr = chance(25) ? SH4_MMUCR_AT | (rnd() & 0xFCFC) | (chance(10) ? 0x200 : 0) : 0;
		for (unsigned i = 0; i < 64; ++i) {
			static const uint32_t sizes[4] = { 0x00, 0x10, 0x80, 0x90 };
			uint32_t at = chance(60) ? 0x0C000000 + aBase + rnd() % WINDOW : chance(50) ? 0xE0000000 + (chance(50) ? codeAt : rnd() & 0x3FFFFFF) : address() & 0x7FFFFFFF;
			uint32_t to = chance(60) ? 0x0C000000 + aBase + rnd() % WINDOW : chance(50) ? 0x10000000 : chance(60) ? 0x05000000 + rnd() % 0x800000 : rnd();
			S.utlb[i] = (struct SH4Tlb) { (at & 0xFFFFFC00) | (chance(90) ? 0 : 1), (to & 0x1FFFFC00) | (chance(85) ? 0x100 : 0) | (chance(n % 4 ? 85 : 50) ? 0x64 : rnd() & 0x66) | sizes[rnd() % 4], 0 };
		}
		S.pteh = 0;
		// Some run from pages the MMU translates: where the RAM is, or at an address of their own
		if ((S.mmucr & SH4_MMUCR_AT) && S.regs.pc >> 26 != 0x28 && chance(60)) {
			uint32_t const to = 0x0C000000 + codeAt, at = chance(50) ? to : (chance(50) ? 0x30000000 : 0xC0000000) + (to & 0xFFFFF);
			bool const small = chance(50);  // 1 KB, or 4
			uint32_t const page = small ? 0x400 : 0x1000;
			for (unsigned i = 0; i < 3; ++i) {
				if (i == 0 || chance(80)) {
					S.utlb[rnd() % 64] = (struct SH4Tlb) { (at & -page) + i * page, ((to & -page) + i * page) | 0x164 | (small ? 0 : 0x10), 0 };
				}
			}
			S.regs.pc = at;
			S.regs.pr = chance(50) ? at + 2 * (rnd() % CODE) : S.regs.pr;
		}
		if (!(S.regs.sr & SH4_SR_MD) && (S.mmucr & SH4_MMUCR_AT) && chance(50)) {  // a page user mode may only read
			S.utlb[rnd() % 64] = (struct SH4Tlb) { 0x20000000, (0x0C008000 + aBase) | 0x154, 0 };
			for (unsigned i = 0; i < 16; ++i) {
				S.regs.r[i] = chance(40) ? 0x20000000 + (rnd() & 0xFFC) : S.regs.r[i];
			}
		}
		if (!(S.regs.sr & SH4_SR_MD) && S.regs.pc >> 26 == 0x23 && chance(85)) {  // (user mode has no P1)
			S.regs.pc &= 0x1FFFFFFF;
			S.regs.pr &= 0x1FFFFFFF;
		}
		if (waits) {
			S.regs.sr = SH4_SR_MD | (chance(10) ? 0xF0 : 0) | (rnd() & 0x303);
			// Some look at the RAM through the MMU: one page of 1 MB, as it is, which moves URC on every time
			bool const mapped = (S.mmucr & SH4_MMUCR_AT) && chance(50);
			if (mapped) {
				memset(S.utlb, 0, sizeof(S.utlb));
				S.utlb[rnd() % 64] = (struct SH4Tlb) { (0x0C000000 + aBase) & 0xFFF00000, ((0x0C000000 + aBase) & 0xFFF00000) | 0x1F4, 0 };
			}
			for (unsigned i = 8; i < 16; ++i) {
				S.regs.r[i] = (chance(50) ? 0x8C000000 : 0x0C000000) + aBase + 0x8000 + (rnd() % 0x1000 & ~3u);
				if ((S.mmucr & SH4_MMUCR_AT) && !mapped) S.regs.r[i] |= 0x80000000;
			}
			if (chance(30)) S.regs.r[8 + rnd() % 7] = address();
			if (chance(20)) S.regs.r[8 + rnd() % 7] = 0xE0000000 + (chance(80) ? aBase + 0x8000 + (rnd() % 0x1000 & ~31u) : 0x01000000);
			if (chance(15)) S.regs.r[8 + rnd() % 7] = 0xA0700000 + (rnd() % 0x100 & ~3u);  // the sound side's clock and such
			if (pollReg >= 0) S.regs.r[pollReg] = mapped && pollAt ? pollFrom & 0x1FFFFFFF : pollFrom;
			S.regs.r[15] = 0x8C000000 + aBase + 0xB000;
			S.regs.rbank[0] = 0x20;
			S.regs.rbank[1] = 0xFFD80010;
			S.regs.rbank[2] = chance(80) ? S.regs.r[8 + rnd() % 7] : 0x8C000000 + codeAt + (rnd() % 24 & ~3u);
			if (pollAt) S.regs.rbank[2] = pollAt;
			S.regs.pc = 0x8C000000 + codeAt;
		}
		if (remaps) {
			remapping(&S);
		}
		S.sleeping = false;
		both(0, &S, sizeof(S));
		SH4_TLB_CHANGED(&A->cpu);
		SH4_TLB_CHANGED(&B->cpu);
		bool lean = chance(50);
		dcSetLeanFloat(A, lean);
		dcSetLeanFloat(B, lean);
		// a timer or two that will raise interrupts
		uint32_t period = 20 + rnd() % 400;
		struct DC* D[2] = { A, B };
		for (unsigned k = 0; k < 2; ++k) {
			sh4Wr16(&D[k]->cpu, 0xFFD00004, 0xF000 >> (period & 7));  // IPRA
			sh4Wr8(&D[k]->cpu, 0xFFD80004, 0);
			sh4Wr32(&D[k]->cpu, 0xFFD80008, period);
			sh4Wr32(&D[k]->cpu, 0xFFD8000C, period);
			sh4Wr16(&D[k]->cpu, 0xFFD80010, 0x20);
			sh4Wr8(&D[k]->cpu, 0xFFD80004, 1);
			// the ends of its lists as interrupts, at any of the levels
			sh4Wr32(&D[k]->cpu, 0xA05F6910 + 0x10 * (period % 3), 0x3FFFFF);
			sh4Wr32(&D[k]->cpu, 0xA05F6900, 0xFFFFFFFF);
			if (waits) sh4Wr32(&D[k]->cpu, 0xA05F6910 + 0x10 * (period % 3), 0);
			if (waits) {  // another timer whose interrupt has no priority: events that change nothing a loop sees
				sh4Wr16(&D[k]->cpu, 0xFFD00004, (0xF000 >> (period & 7)) & 0xF000);
				sh4Wr32(&D[k]->cpu, 0xFFD80014, 7 + period % 61);
				sh4Wr32(&D[k]->cpu, 0xFFD80018, 7 + period % 61);
				sh4Wr16(&D[k]->cpu, 0xFFD8001C, 0x20);
				sh4Wr8(&D[k]->cpu, 0xFFD80004, 3);
			}
			sh4Wr32(&D[k]->cpu, 0xA05F8144, 0x80000000);
		}
		uint64_t before = A->cpu.cycles, length = 200 + rnd() % (waits ? 120000 : 6000), fields = A->holly.fields;
		A->limit = B->limit = A->cpu.cycles + length;
		dcSchedule(A);
		dcSchedule(B);
		while (A->holly.fields == fields && A->cpu.cycles < A->limit) {
			if (show) {
				++ran[sh4OpOf[dcPeek(A, A->cpu.regs.pc)]];
			}
			dcRun(A);
		}
		blocksRun(B, fields);
		A->limit = B->limit = SH4_NEVER;
		dcSchedule(A);
		dcSchedule(B);
		clocks += A->cpu.cycles - before;
		if (!same(n, n % 512 == 511 || n == first + count - 1)) {
			if (++wrong >= 5) break;
			// go on from the same place
			dcReset(A);
			dcReset(B);
			memcpy(B->ram, A->ram, A->ramMask + 1);
			memcpy(B->holly.vram, A->holly.vram, A->holly.vramMask + 1);
			memcpy(B->aica.ram, A->aica.ram, 0x200000);
			both(0, &A->cpu, sizeof(A->cpu));
		}
	}
	printf("%s %llu to %llu: %llu clocks, %llu differ\n", waits ? "loops that wait," : remaps ? "loops that map their code elsewhere," : thread ? "programs, the tile accelerator on a thread," : "programs", (unsigned long long) first, (unsigned long long) (first + count - 1), (unsigned long long) clocks, (unsigned long long) wrong);
	if (show) {
		unsigned never = 0;
		for (unsigned i = 1; i < OPS; ++i) {
			if (!ran[i]) printf("%s never ran\n", names[i]), ++never;
		}
		printf("%u of %u instructions ran\n", OPS - 1 - never, OPS - 1);
	}
	free(bios);
	dcDestroy(A);
	dcDestroy(B);
	return wrong;
}

// The UTLB's entry for an address, looked for one by one: the one that matched last, else the first that does
static int slowSearch(const struct SH4* S, uint32_t va) {
	static const uint32_t offsets[4] = { 0x3FF, 0xFFF, 0xFFFF, 0xFFFFF };
	bool const single = (S->mmucr & 0x100) && (S->regs.sr & SH4_SR_MD);
	for (int i = -1; i < 64; ++i) {
		int const at = i < 0 ? (int) (S->utlbLast & 63) : i;
		uint32_t const page = S->utlb[at].address, data = S->utlb[at].data;
		uint32_t const offset = offsets[(data >> 6 & 2) | (data >> 4 & 1)];
		if ((data & 0x100) && (page & 0xFFFFFC00 & ~offset) == (va & 0xFFFFFC00 & ~offset) && ((data & 2) || single || (page & 0xFF) == (S->pteh & 0xFF))) {
			return at;
		}
	}
	return -1;
}

// The searches of the UTLB with what they keep, against that one, and instruction fetches against ones with nothing
// kept: entries written in every way a program has, pages of all sizes over each other, ASIDs, both modes, states
// loaded and resets
static uint64_t searches(uint64_t first, uint64_t count) {
	static const uint32_t sizes[4] = { 0x00, 0x10, 0x80, 0x90 };
	struct DC* dc = dcCreate();
	size_t size = dc ? dcStateSize(dc) : 0;
	void* state = malloc(size);
	if (!dc || !state) {
		puts("no memory");
		return 1;
	}
	seed = first;
	dcReset(dc);
	dcStateSave(dc, state);
	struct SH4 *S = &dc->cpu, before;
	uint32_t lately[16] = { 0 };
	unsigned quiet = 0;
	uint64_t wrong = 0, hits = 0, several = 0, fetches = 0;
	for (uint64_t n = 0; n < count && wrong < 5; ++n) {
		// mostly an address like one of the last ones: the same page, or one close to it
		uint32_t* const like = &lately[rnd() % 16];
		*like = rnd() % 200 ? *like ^ (rnd() & (chance(70) ? 0x3FF : 0x1FFF)) : (chance(90) ? 0x00400000 : 0xC0400000) + rnd() % 0x2000000;
		uint32_t const va = *like, entry = (va & 0xFFFFFC00) | (chance(80) ? 1 : rnd() & 3);
		uint32_t const data = (rnd() & 0x1FFFFC00) | (chance(85) ? 0x100 : 0) | sizes[chance(90) ? rnd() % 2 : rnd() % 4] | (chance(20) ? 2 : 0) | (rnd() & 0x6C);
		// (the writes are the operating system's: in privileged mode, whatever mode the searches are in)
		uint32_t const mode = S->regs.sr & SH4_SR_MD;
		sh4SetSR(S, S->regs.sr | SH4_SR_MD);
		quiet -= quiet > 0;
		switch (quiet ? 99 : rnd() % 100) {
		case 0: case 1: case 2:
			S->pteh = entry;
			S->ptel = data;
			sh4Execute(S, 0x8C000000, 0x0038, false);  // LDTLB
			break;
		case 3: sh4Wr32(S, 0xF6000000 | (rnd() & 0x3F00), entry | (data & 0x100)); break;
		case 4: sh4Wr32(S, 0xF7000000 | (rnd() & 0x3F00), data); break;
		case 5: sh4Wr32(S, 0xF6000080, entry | (chance(30) ? 0x100 : 0)); break;  // associative
		case 6: sh4Wr32(S, 0xFF000000, entry); break;
		case 7: sh4Wr32(S, 0xFF000010, (rnd() & 0xFCFCFE01) | (chance(50) ? 0x100 : 0) | (chance(5) ? 4 : 0)); break;
		case 9: dc->utlbSearches += rnd() % 5; break;  // (compiled code's)
		case 10:
			if (rnd() % 200 == 0) {
				chance(50) ? dcStateSave(dc, state) : chance(90) ? (void) dcStateLoad(dc, state, size) : dcReset(dc);
				quiet = 40;  // (searches alone, for what a state left to be seen)
			}
			break;
		case 11: sh4Wr32(S, 0xF2000000 | (rnd() & 0x300), entry | (data & 0x100)); break;
		case 12: sh4Wr32(S, 0xF3000000 | (rnd() & 0x300), data); break;
		case 13: sh4Wr32(S, 0xF2000080, entry | (chance(30) ? 0x100 : 0)); break;
		}
		// (without BL, which makes an exception a reset)
		sh4SetSR(S, (S->regs.sr & ~(SH4_SR_MD | SH4_SR_BL)) | (chance(2) ? mode ^ SH4_SR_MD : mode));
		memcpy(&before, S, sizeof(before));
		if (chance(40)) {  // an instruction fetch, against one with nothing kept
			static struct SH4 after;
			static struct SH4TlbKept kept;
			uint32_t pa = 0, slowPa = 0, ahead = dc->utlbSearches;
			bool const ok = sh4ItlbAccess(S, va, 0x8C000000, &pa);
			memcpy(&after, S, sizeof(after));
			memcpy(S, &before, sizeof(before));
			dc->utlbSearches = ahead;
			kept = dc->tlbKept;
			memset(&dc->tlbKept, 0, sizeof(dc->tlbKept));
			bool const slowOk = sh4ItlbAccess(S, va, 0x8C000000, &slowPa);
			if (ok != slowOk || pa != slowPa || memcmp(&after, S, sizeof(after))) {
				printf("search %llu: fetch %08X gave %d %08X, not %d %08X\n", (unsigned long long) n, va, ok, pa, slowOk, slowPa);
				++wrong;
			}
			dc->tlbKept = kept;
			S->regs = before.regs;  // (no exception stays taken)
			fetches += ok;
			continue;
		}
		int const right = slowSearch(S, va);
		bool const access = chance(60);
		if (access) {
			before.mmucr = dcUrcAfter(before.mmucr, dc->utlbSearches + 1);
			before.utlbLast = right >= 0 ? (uint32_t) right : before.utlbLast;
		}
		int const got = access ? sh4UtlbFind(S, va) : sh4UtlbPeek(S, va);
		if (got != right || memcmp(&before, S, sizeof(before))) {
			printf("search %llu: %s %08X gave %d, not %d%s\n", (unsigned long long) n, access ? "access" : "look", va, got, right, got == right ? ", but the CPU differs" : "");
			++wrong;
		}
		hits += right >= 0;
		for (int i = right + 1; right >= 0 && i < 64; ++i) {
			if (sh4TlbMatches(S, &S->utlb[i], va)) {
				++several;
				break;
			}
		}
	}
	printf("searches of the TLBs: %llu, %llu found, %llu with more than one entry, %llu fetches, %llu wrong\n", (unsigned long long) count, (unsigned long long) hits, (unsigned long long) several, (unsigned long long) fetches, (unsigned long long) wrong);
	free(state);
	dcDestroy(dc);
	return wrong;
}

int main(int argc, char** argv) {
	uint64_t first = argc > 1 ? strtoull(argv[1], NULL, 0) : 0, count = argc > 2 ? strtoull(argv[2], NULL, 0) : 20000;
	uint64_t wrong = programs(first, count, false, false, false, argc > 3);
	wrong += programs(first, count / 10, true, false, false, false);
	wrong += programs(first + count, count / 4, false, true, false, false);
	wrong += programs(first, count / 10, false, false, true, false);
	wrong += searches(first, 100 * count);
	return wrong != 0;
}
