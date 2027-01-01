/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The recompilers against the interpreters: random programs, each run on two machines from the same state, one
// with the recompiler. First the SH-4's instructions that work on registers alone, each in programs of its own and
// then all mixed, in loops; then programs for the sound ARM, which write over their own code too. Usage:
// jittest [SH-4 programs, sound ARM programs]. Without a recompiler for the host there is nothing to test.

#include "dc.c"

static uint64_t seed;
static uint32_t rnd(void) {
	seed += 0x9E3779B97F4A7C15ull;
	uint64_t z = seed;
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	return (uint32_t) ((z ^ (z >> 31)) >> 16);
}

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

// Those jitDecode() has as I_ALU, but for the cache's (OCBI, OCBP, OCBWB), which take an address
static const uint8_t ops[] = {
#define OP(name) SH4_OP_##name
	OP(MOVI), OP(MOV), OP(MOVA), OP(MOVT), OP(SWAPB), OP(SWAPW), OP(XTRCT), OP(ADD), OP(ADDI), OP(ADDC), OP(ADDV),
	OP(CMPIM), OP(CMPEQ), OP(CMPHS), OP(CMPGE), OP(CMPHI), OP(CMPGT), OP(CMPPZ), OP(CMPPL), OP(CMPSTR), OP(DIV1),
	OP(DIV0S), OP(DIV0U), OP(DMULS), OP(DMULU), OP(DT), OP(EXTSB), OP(EXTSW), OP(EXTUB), OP(EXTUW), OP(MULL),
	OP(MULSW), OP(MULUW), OP(NEG), OP(NEGC), OP(SUB), OP(SUBC), OP(SUBV), OP(AND), OP(ANDI), OP(NOT), OP(OR),
	OP(ORI), OP(TST), OP(TSTI), OP(XOR), OP(XORI), OP(ROTL), OP(ROTR), OP(ROTCL), OP(ROTCR), OP(SHAD), OP(SHAL),
	OP(SHAR), OP(SHLD), OP(SHLL), OP(SHLR), OP(SHLL2), OP(SHLR2), OP(SHLL8), OP(SHLR8), OP(SHLL16), OP(SHLR16),
	OP(CLRMAC), OP(CLRS), OP(CLRT), OP(SETS), OP(SETT), OP(LDCGBR), OP(LDSMACH), OP(LDSMACL), OP(LDSPR), OP(NOP),
	OP(STCGBR), OP(STSMACH), OP(STSMACL), OP(STSPR), OP(STCSR),
#undef OP
};
enum { OPS = sizeof(ops) / sizeof(ops[0]) };

static struct DC* machines[2];  // the interpreter's, the recompiler's

// An instruction with random operands, R15 never written: it counts the times round.
static uint16_t instruction(unsigned id) {
	for (;;) {
		uint16_t op = (uint16_t) rnd();
		unsigned n = 0;
		for (unsigned i = 0; i < 16; ++i) {
			uint16_t bit = (uint16_t) (0x8000u >> i);
			char c = encodings[id][i];
			if (c == '0' || c == '1') {
				op = (uint16_t) (c == '1' ? op | bit : op & ~bit);
			} else if (c == 'n' && (op & bit)) {
				++n;
			}
		}
		if (n != 4) {
			return op;
		}
	}
}

// Runs a program of these instructions (id, or 0: all kinds) on both; whether they end the same.
static bool sh4Same(unsigned id) {
	enum { AT = 0x10000 };
	uint16_t code[128];
	unsigned count = id ? 12 : 8 + rnd() % 90, k = 0;
	for (; k < count; ++k) {
		code[k] = instruction(id && k % 3 == 0 ? id : ops[rnd() % OPS]);
	}
	code[k++] = 0x4F10;  // DT R15
	code[k] = (uint16_t) (0x8B00 | (uint8_t) (0 - (int) k - 2));  // BF to the first
	++k;
	code[k++] = 0xAFFE;  // BRA to itself
	code[k++] = 0x0009;
	uint32_t r[15], t = rnd() & (SH4_SR_M | SH4_SR_Q | SH4_SR_T);
	for (unsigned i = 0; i < 15; ++i) {
		r[i] = rnd() % 3 ? rnd() : rnd() % 64;
	}
	for (unsigned i = 0; i < 2; ++i) {
		struct DC* dc = machines[i];
		dcReset(dc);
		memcpy(dc->ram + AT, code, k * sizeof(code[0]));
		memcpy(dc->cpu.regs.r, r, sizeof(r));
		dc->cpu.regs.r[15] = 200;
		dc->cpu.regs.sr = SH4_SR_MD | 0xF0 | t;
		dc->cpu.regs.pc = 0x8C000000 + AT;
		dcRunFrame(dc);
	}
	const struct SH4* a = &machines[0]->cpu;
	const struct SH4* b = &machines[1]->cpu;
	return !a->regs.r[15] && !memcmp(a->regs.r, b->regs.r, sizeof(a->regs.r)) && a->regs.sr == b->regs.sr
	       && a->regs.mach == b->regs.mach && a->regs.macl == b->regs.macl
	       && a->regs.pr == b->regs.pr && a->regs.gbr == b->regs.gbr;
}

// A word of a program for the sound ARM: mostly run whatever the flags are, and it works on R0-R11, of which
// R8-R10 are where it reads and writes.
static uint32_t armWord(void) {
	uint32_t condition = rnd() % 7 ? 14 : rnd() % 15, x = rnd(), rd = (rnd() % 12) << 12, rn = (8 + rnd() % 3) << 16;
	uint32_t w = condition << 28;
	// (the comparisons without S are other instructions)
	uint32_t compares = (x & 0x01800000) == 0x01000000 ? 0x00100000 : 0;
	switch (rnd() % 16) {
	case 0: case 1: case 2: return w | 0x02000000 | (x & 0x01FF0FFF) | rd | compares;
	case 3: case 4: return w | (x & 0x01FF0F6F) | rd | compares;  // shifted by a constant
	case 5: return w | 0x010F0000 | rd;  // MRS
	case 6: return w | 0x0128F000 | (x & 7);  // MSR, the flags
	case 7: return w | 0x00000090 | (x & 0x003F0F0F) | (rnd() % 7) << 16;  // MUL, MLA
	case 8: case 9: case 10: case 11:  // LDR, STR
		return w | 0x05800000 | rn | rd | (x & 0x0050003C) | ((x >> 24) % 5 ? 0 : 0x00200000);
	case 12: return w | 0x08800000 | rn | (x & 0x001008FF);  // LDM, STM
	case 13: return w | 0x0A000000 | (rnd() % 5);  // B
	case 14: return w | 0x01000090 | rn | rd | (rnd() % 7);  // SWP
	default: return w | (x & 0x01FF0F7F) | rd | compares;
	}
}

// Runs a program on both for a while; whether they end the same. It may write over its own code: with its own words,
// which it has read, or with anything, which no game runs and the chip's manual often leaves undefined. So the
// interpreter goes first, a clock at a time, and where it's about to run a word that isn't its own, both stop.
static bool armSame(void) {
	enum { CODE = 0x20, WORDS = 64, CLOCKS = WORDS * 20 };
	uint32_t code[WORDS], r[13];
	for (unsigned i = 0; i < WORDS - 1; ++i) {
		code[i] = armWord();
	}
	code[WORDS - 1] = 0xEA000000 | ((0u - WORDS - 1) & 0xFFFFFF);  // B to the first
	for (unsigned i = 0; i < 13; ++i) {
		r[i] = rnd();
	}
	r[8] = 0x4000 + (rnd() & 0xFC);
	r[9] = 0x00802800 + (rnd() & 0xFC);  // the AICA's registers
	r[10] = CODE + (rnd() & 0x7C);
	for (unsigned i = 0; i < 2; ++i) {
		struct AICA* A = &machines[i]->aica;
		aicaReset(A);
		aicaJitFlush(machines[i]->armJit);
		for (unsigned v = 0; v < 8; ++v) {  // the vectors: to the program's first word
			uint32_t branch = 0xEA000000 | ((CODE / 4 - v - 2) & 0xFFFFFF);
			memcpy(A->ram + 4 * v, &branch, 4);
		}
		memcpy(A->ram + CODE, code, sizeof(code));
		aicaDecodedClear(A);
		aicaSetReg(A, AICA_ARMRST, 0);
		aicaArmReset(A);
		memcpy(A->arm.r, r, sizeof(r));
	}
	struct AICA* a = &machines[0]->aica;
	struct AICA* b = &machines[1]->aica;
	uint64_t start = a->armClock, clocks = 0;
	for (; clocks < CLOCKS; ++clocks) {
		unsigned at = 0;
		while (at < WORDS && code[at] != a->arm.prefetch[0]) {
			++at;
		}
		if (at == WORDS && a->arm.r[15] >= CODE) {  // (below are the vectors)
			break;
		}
		aicaRunTo(a, start + clocks + 1);
	}
	aicaRunTo(b, start + clocks);
	return !memcmp(a->arm.r, b->arm.r, sizeof(a->arm.r)) && a->arm.cpsr == b->arm.cpsr && a->armClock == b->armClock
	       && !memcmp(a->ram, b->ram, 0x10000);
}

int main(int argc, char** argv) {
	unsigned sh4Count = argc > 1 ? (unsigned) strtoul(argv[1], NULL, 0) : 300;
	unsigned armCount = argc > 2 ? (unsigned) strtoul(argv[2], NULL, 0) : 3000;
	unsigned failures = 0;
	machines[0] = dcCreate();
	machines[1] = dcCreate();
	if (!machines[0] || !machines[1]) {
		return 1;
	}
	dcReset(machines[0]);
	dcReset(machines[1]);
	if (!dcSetRecompiler(machines[1], true)) {
		puts("jittest: no recompiler for this host");
		return 0;
	}
	for (unsigned i = 0; i < OPS; ++i) {
		unsigned wrong = 0;
		for (unsigned n = 0; n < 4; ++n) {
			seed = i * 1000 + n;
			wrong += !sh4Same(ops[i]);
		}
		if (wrong) {
			printf("%s: %u of 4 programs differ\n", names[ops[i]], wrong);
		}
		failures += wrong;
	}
	for (unsigned n = 0; n < sh4Count; ++n) {
		seed = 0x5000000 + n;
		if (!sh4Same(0) && ++failures < 20) {
			printf("SH-4 program %u differs\n", n);
		}
	}
	for (unsigned n = 0; n < armCount; ++n) {
		seed = 0x900000000ull + n;
		if (!armSame() && ++failures < 20) {
			printf("sound ARM program %u differs\n", n);
		}
	}
	printf("jittest: %u SH-4 and %u sound ARM programs, %u differ\n", OPS * 4 + sh4Count, armCount, failures);
	dcDestroy(machines[0]);
	dcDestroy(machines[1]);
	return failures != 0;
}
