/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// AArch64 code for the AICA's ARM blocks (included by armjit.inc). Each instruction does in host
// code what a step does: the clock check against the sample's end, the fetch's clock, the condition,
// and then the instruction. Data processing by a constant or a register shifted by a constant, word
// and byte loads and stores, and branches within the RAM, are done here; the sound RAM is read and
// written directly, and anything else on the bus (the registers, words compiled from, and the two
// words after a store, which the pipeline already holds) goes through the same C the steps use.
// Every other instruction is run by aicaArm_stepExecute.
//
// The machine is kept where the steps keep it (the registers and CPSR in A->arm), apart from the
// clock, which is in a register while a block runs and stored around each call into C.
//
// Registers while a block runs:
//   x19 A, x20 &A->arm, x21 J, x22 the clock, x23 stop, x24 &A->ram[0], w25 the RAM mask,
//   x26 J->words, x27 &A->armClock, x28 scratch kept over calls, x29 J->table.
// A block returns, in w0, the address of the next instruction (with flags in its low bits), and goes
// straight on to the next block where it can: after a branch, or at its end.

#include "a64/emit.h"
#include <sys/mman.h>
#include "codemem.h"

enum {
	AICA_ARMJIT_CODE = 4u << 20,
	AICA_ARMJIT_ROOM = 16384,  // more than a block's code may take
};

static uint32_t aicaJitWord(const struct AICA* A, uint32_t a);

// Runs an instruction as a step would (its fetch clock is already counted): nonzero when the run
// ends after it, as it does after a jump, a store to the registers or to code, or a store to the two
// words the pipeline already holds.
static uint32_t aicaJitSlow(struct AICA* A, struct AicaJit* J, const struct Inst* in, uint32_t stores) {
	struct AicaArm* cpu = &A->arm;
	uint32_t a = in->address;
	cpu->irqMasked = cpu->cpsr & PSR_I;
	cpu->r[15] = a + 8;
	cpu->fetchSeq = true;
	++J->slows;
	if (stores) {
		J->keep[0] = aicaJitWord(A, a + 4);
		J->keep[1] = aicaJitWord(A, a + 8);
		J->keptAt = a;
	} else {
		J->keptAt = ~0u;  // (one from an earlier run isn't this run's)
	}
	if (in->cond == COND_AL || aicaArm_passes(cpu->cpsr, in->cond)) {
		aicaArm_stepExecute(A, in);
	}
	if (stores && (aicaJitWord(A, a + 4) != J->keep[0] || aicaJitWord(A, a + 8) != J->keep[1])) {
		return 1;
	}
	return J->jumped || J->leave;
}

// A store that isn't a plain one to the sound RAM (to the registers, a word compiled from, or one of
// the two the pipeline holds): as a step makes it, the pipeline kept first, and the run ends.
static void aicaJitStoreSlow(struct AICA* A, struct AicaJit* J, uint32_t at, uint32_t v, uint32_t size, uint32_t a) {
	J->keep[0] = aicaJitWord(A, a + 4);
	J->keep[1] = aicaJitWord(A, a + 8);
	J->keptAt = a;
	++J->slowStores;
	aicaArmWrite(A, at, v, size, false);
}

static uint32_t aicaJitLoadSlow(struct AICA* A, uint32_t at, uint32_t size) {
	return aicaArmRead(A, at, size, false);
}

#define AJ_CPU(field) ((unsigned) offsetof(struct AicaArm, field))
#define AJ_REG(n) (AJ_CPU(r) + 4u * (n))

static void aicaJitCallC(struct Emitter* e, const void* fn) {
	aStrX(e, 22, 27, 0);
	aMovImm64(e, 16, (uint64_t) (uintptr_t) fn);
	aBlr(e, 16);
	aLdrX(e, 22, 27, 0);
}

// Leaves the block with w0 = next, and in its low bits: 1 after an instruction run in C, 2 after a
// store run in C (the pipeline is the one it kept).
static void aicaJitLeave(struct Emitter* e, struct AicaJit* J, uint32_t next) {
	aMovImm(e, 0, next);
	aB(e, J->exit);
}

// Goes on at next: to its block's code if it has some, else back to C.
static void aicaJitGoOn(struct Emitter* e, struct AicaJit* J, uint32_t next) {
	aAddImmX(e, 2, 29, ((next >> 2) & (AICA_ARMJIT_TABLE - 1)) * (uint32_t) sizeof(struct AicaJitEntry));
	aMovImm(e, 0, next);
	aLdr(e, 1, 2, (unsigned) offsetof(struct AicaJitEntry, pc));
	aLdrX(e, 3, 2, (unsigned) offsetof(struct AicaJitEntry, code));
	aDp(e, A_SUBS, ZR, 1, 0, S_LSL, 0);
	uint8_t* hit = aBcond(e, C_EQ, NULL);
	aB(e, J->exit);  // (b.ne may not reach)
	patchHere(e, hit);
	aBr(e, 3);
}

// A register's value as an operand: r15 reads 8 ahead.
static void aicaJitGet(struct Emitter* e, int rd, unsigned r, uint32_t a) {
	if (r == 15) {
		aMovImm(e, rd, a + 8);
	} else {
		aLdr(e, rd, 20, AJ_REG(r));
	}
}

// Goes on at w1's address (4-aligned, in the RAM): to its block's code, else back to C.
static void aicaJitGoOnReg(struct Emitter* e, struct AicaJit* J) {
	aMov(e, 0, 1);
	aUbfx(e, 2, 1, 2, 13);
	aDp(e, A_ADD | W64, 2, 29, 2, S_LSL, 4);
	aLdr(e, 1, 2, (unsigned) offsetof(struct AicaJitEntry, pc));
	aLdrX(e, 3, 2, (unsigned) offsetof(struct AicaJitEntry, code));
	aDp(e, A_SUBS, ZR, 1, 0, S_LSL, 0);
	uint8_t* hit = aBcond(e, C_EQ, NULL);
	aB(e, J->exit);
	patchHere(e, hit);
	aBr(e, 3);
}

// The instruction in C, as a step runs it; the run ends after it if it says so.
static void aicaJitCallSlow(struct Emitter* e, struct AicaJit* J, const struct Inst* in, uint32_t stores, bool last) {
	aMovX(e, 0, 19);
	aMovX(e, 1, 21);
	aMovImm64(e, 2, (uint64_t) (uintptr_t) in);
	aMovImm(e, 3, stores);
	aicaJitCallC(e, (const void*) aicaJitSlow);
	if (last) {
		aicaJitLeave(e, J, (in->address + 4) | 1);
	} else {
		uint8_t* stay = aCbz(e, 0, NULL);
		aicaJitLeave(e, J, (in->address + 4) | 1);
		patchHere(e, stay);
	}
}

// LDM and STM of the sound RAM, with the base written back after the first register: in C (all of
// it) when the registers would be reached, or the RAM's end, or for a store, a word compiled from or
// the two the pipeline holds.
static void aicaJitBlock(struct Emitter* e, struct AicaJit* J, const struct Inst* in, uint32_t a) {
	int n = __builtin_popcount(in->list);
	aStrb(e, ZR, 20, AJ_CPU(fetchSeq));
	aicaJitGet(e, 6, in->rn, a);
	aDpImm(e, in->up ? A_ADD_IMM : A_SUB_IMM, 8, 6, 4u * (unsigned) n);
	bool pre = in->up ? in->pre : !in->pre;
	aDpImm(e, A_ADD_IMM, 1, in->up ? 6 : 8, pre ? 4 : 0);
	uint8_t* slow[5] = { NULL };
	emit32(e, 0x7140001F | (0x800u << 10) | (1u << 5));  // cmp w1, #0x800000
	slow[0] = aBcond(e, C_HS, NULL);
	aDpImm(e, A_ADD_IMM, 2, 1, 4u * (unsigned) (n - 1));
	emit32(e, 0x7140001F | (0x800u << 10) | (2u << 5));  // cmp w2, #0x800000
	slow[1] = aBcond(e, C_HS, NULL);
	aDp(e, A_AND, 2, 1, 25, S_LSL, 0);
	aLogicImm(e, A_AND_IMM, 2, 2, ~3u);
	aDpImm(e, A_ADD_IMM, 3, 2, 4u * (unsigned) (n - 1));
	aDp(e, A_SUBS, ZR, 3, 25, S_LSL, 0);
	slow[2] = aBcond(e, C_HI, NULL);
	if (!in->load) {
		// no word compiled from: the bitmap's bits for the n words
		aLsrImm(e, 4, 2, 2);
		aLsrImm(e, 5, 4, 5);
		aDp(e, A_ADD | W64, 5, 26, 5, S_LSL, 2);
		aLdrX(e, 5, 5, 0);
		aLogicImm(e, A_AND_IMM, 4, 4, 31);
		aDp(e, A_LSRV | W64, 5, 5, 4, S_LSL, 0);
		aLogicImm(e, A_ANDS_IMM, ZR, 5, (n < 32 ? (1u << n) : 0) - 1);
		slow[3] = aBcond(e, C_NE, NULL);
		// nor the two words after it
		if (((a + 8) & 0x1FFFFC) < 8) {
			slow[4] = aB(e, NULL);
		} else {
			aMovImm(e, 5, a + 4);
			aDp(e, A_AND, 5, 5, 25, S_LSL, 0);
			aDp(e, A_SUB, 5, 5, 2, S_LSL, 0);
			aDpImm(e, A_ADD_IMM, 5, 5, 7);
			aMovImm(e, 4, 4u * (unsigned) n + 7);
			aDp(e, A_SUBS, ZR, 5, 4, S_LSL, 0);
			slow[4] = aBcond(e, C_LO, NULL);
		}
	}
	aLdst(e, 0x8B204000 | 0, 9, 24, 2, 0);  // add x9, x24, w2, uxtw
	int k = 0;
	for (int i = 0; i < 16; ++i) {
		if (!(in->list & (1 << i))) {
			continue;
		}
		if (in->load) {
			aLdr(e, 3, 9, 4u * (unsigned) k);
			if (!k && in->writeback) {
				aStr(e, 8, 20, AJ_REG(in->rn));
			}
			aStr(e, 3, 20, AJ_REG(i));
		} else {
			if (i == 15) {
				aMovImm(e, 3, a + 12);
			} else {
				aLdr(e, 3, 20, AJ_REG(i));
			}
			aStr(e, 3, 9, 4u * (unsigned) k);
			if (!k && in->writeback) {
				aStr(e, 8, 20, AJ_REG(in->rn));
			}
		}
		++k;
	}
	aDpImm(e, A_ADD_IMM | W64, 22, 22, (unsigned) n + (in->load ? 1 : 0));
	uint8_t* done = aB(e, NULL);
	for (int i = 0; i < 5; ++i) {
		if (slow[i]) {
			patchHere(e, slow[i]);
		}
	}
	aicaJitCallSlow(e, J, in, !in->load, false);
	patchHere(e, done);
}

// MUL and MLA without S: an internal cycle for each byte of the multiplier the early-out doesn't
// skip, and one more to accumulate.
static void aicaJitMul(struct Emitter* e, const struct Inst* in, uint32_t a) {
	aStrb(e, ZR, 20, AJ_CPU(fetchSeq));
	aicaJitGet(e, 4, in->rs, a);
	aicaJitGet(e, 1, in->rm, a);
	if (in->accumulate) {
		aicaJitGet(e, 2, in->rn, a);
		aMadd(e, 0, 1, 4, 2);
	} else {
		aMadd(e, 0, 1, 4, ZR);
	}
	aDp(e, A_EOR, 5, 4, 4, S_ASR, 31);
	aLogicImm(e, A_ORR_IMM, 5, 5, 1);
	aClz(e, 5, 5);
	aMovImm(e, 6, 31);
	aDp(e, A_SUB, 6, 6, 5, S_LSL, 0);
	aLsrImm(e, 6, 6, 3);
	aDp(e, A_ADD | W64, 22, 22, 6, S_LSL, 0);  // (w6 written as 32 bits: x6's top is 0)
	aDpImm(e, A_ADD_IMM | W64, 22, 22, 1u + (in->accumulate ? 1u : 0u));
	aStr(e, 0, 20, AJ_REG(in->rd));
}

// Whether an instruction is done in host code.
static bool aicaJitNative(const struct AICA* A, const struct Inst* in) {
	if (in->kind == I_B) {
		// (to code in the RAM, whose fetches read it)
		return !(in->target & 3) && in->target <= A->ramMask;
	}
	if (in->kind == I_ALU) {
		// (into r15: a jump, done here without S, and in C where it can't be)
		bool test = in->op >= ALU_TST && in->op <= ALU_CMN;
		return (in->op2.isImm || !in->op2.byReg) && (in->rd != 15 || (!in->setFlags && !test));
	}
	if (in->kind == I_BLOCK) {
		return in->list && !in->userBank && !(in->load && (in->list & 0x8000));
	}
	if (in->kind == I_MRS) {
		return in->rd != 15;
	}
	if (in->kind == I_MUL) {
		return !in->setFlags && in->rd != 15 && !(in->accumulate && in->rn == 15);
	}
	if (in->kind == I_MEM) {
		if (in->size != 4 && in->size != 1) {
			return false;
		}
		if (in->signExtend || (in->load && in->rd == 15)) {
			return false;
		}
		// (RRX offsets read the carry: rare, left to the step)
		if (!in->op2.isImm && in->op2.type == SHIFT_ROR && !in->op2.amount) {
			return false;
		}
		return true;
	}
	return false;
}

// Data processing into w0, by a constant or a register shifted by a constant.
static void aicaJitAlu(struct Emitter* e, const struct Inst* in, uint32_t a) {
	bool logical = in->op == ALU_AND || in->op == ALU_TST || in->op == ALU_EOR || in->op == ALU_TEQ
		|| in->op == ALU_ORR || in->op == ALU_MOV || in->op == ALU_BIC || in->op == ALU_MVN;
	bool flags = in->setFlags;
	bool usesC = in->op == ALU_ADC || in->op == ALU_SBC || in->op == ALU_RSC;
	const struct Operand* op = &in->op2;
	bool rrx = !op->isImm && op->type == SHIFT_ROR && !op->amount;
	// w4: the CPSR, when it's read or the flags are set
	if (flags || usesC || rrx) {
		aLdr(e, 4, 20, AJ_CPU(cpsr));
	}
	// The second operand in w1, and the shifter's carry: w5, or constant (carryK 0/1), or none (-1)
	int carryK = -1;
	bool carryReg = false;
	if (op->isImm) {
		aMovImm(e, 1, op->imm);
		if (op->immRotated) {
			carryK = (int) (op->imm >> 31);
		}
	} else {
		aicaJitGet(e, 1, op->rm, a);
		unsigned s = op->amount;
		bool want = flags && logical;
		switch (op->type) {
		case SHIFT_LSL:
			if (s) {
				if (want) {
					aUbfx(e, 5, 1, 32 - s, 1);
					carryReg = true;
				}
				aLslImm(e, 1, 1, s);
			}
			break;
		case SHIFT_LSR:
			if (want) {
				aUbfx(e, 5, 1, s ? s - 1 : 31, 1);
				carryReg = true;
			}
			if (s) {
				aLsrImm(e, 1, 1, s);
			} else {
				aMovImm(e, 1, 0);
			}
			break;
		case SHIFT_ASR:
			if (want) {
				aUbfx(e, 5, 1, s ? s - 1 : 31, 1);
				carryReg = true;
			}
			aAsrImm(e, 1, 1, s ? s : 31);
			break;
		default:
			if (s) {
				if (want) {
					aUbfx(e, 5, 1, s - 1, 1);
					carryReg = true;
				}
				aRorImm(e, 1, 1, s);
			} else {
				// RRX: the carry in at the top
				if (want) {
					aUbfx(e, 5, 1, 0, 1);
					carryReg = true;
				}
				aUbfx(e, 6, 4, 29, 1);
				aLsrImm(e, 1, 1, 1);
				aDp(e, A_ORR, 1, 1, 6, S_LSL, 31);
			}
			break;
		}
	}
	bool needsN = in->op != ALU_MOV && in->op != ALU_MVN;
	if (needsN) {
		aicaJitGet(e, 0, in->rn, a);
	}
	if (usesC) {
		aMsrNzcv(e, 4);
	}
	uint32_t S = flags ? 0x20000000u : 0;  // the S bit of the host's ADD/SUB/ADC/SBC
	switch (in->op) {
	case ALU_AND:
	case ALU_TST:
		aDp(e, A_AND, 0, 0, 1, S_LSL, 0);
		break;
	case ALU_EOR:
	case ALU_TEQ:
		aDp(e, A_EOR, 0, 0, 1, S_LSL, 0);
		break;
	case ALU_ORR:
		aDp(e, A_ORR, 0, 0, 1, S_LSL, 0);
		break;
	case ALU_BIC:
		aDp(e, A_BIC, 0, 0, 1, S_LSL, 0);
		break;
	case ALU_MOV:
		aMov(e, 0, 1);
		break;
	case ALU_MVN:
		aMvn(e, 0, 1);
		break;
	case ALU_SUB:
	case ALU_CMP:
		aDp(e, A_SUB | S, 0, 0, 1, S_LSL, 0);
		break;
	case ALU_RSB:
		aDp(e, A_SUB | S, 0, 1, 0, S_LSL, 0);
		break;
	case ALU_ADD:
	case ALU_CMN:
		aDp(e, A_ADD | S, 0, 0, 1, S_LSL, 0);
		break;
	case ALU_ADC:
		aDp(e, A_ADC | S, 0, 0, 1, S_LSL, 0);
		break;
	case ALU_SBC:
		aDp(e, A_SBC | S, 0, 0, 1, S_LSL, 0);
		break;
	default:  // RSC
		aDp(e, A_SBC | S, 0, 1, 0, S_LSL, 0);
		break;
	}
	if (flags) {
		if (logical) {
			// N and Z from the result, C from the shifter, V kept
			aDp(e, A_ANDS, ZR, 0, 0, S_LSL, 0);
			aMrsNzcv(e, 2);
			aLsrImm(e, 2, 2, 30);
			aBfi(e, 4, 2, 30, 2);
			if (carryReg) {
				aBfi(e, 4, 5, 29, 1);
			} else if (carryK == 1) {
				aLogicImm(e, A_ORR_IMM, 4, 4, PSR_C);
			} else if (carryK == 0) {
				aLogicImm(e, A_AND_IMM, 4, 4, ~(uint32_t) PSR_C);
			}
		} else {
			aMrsNzcv(e, 2);
			aLsrImm(e, 2, 2, 28);
			aBfi(e, 4, 2, 28, 4);
		}
		aStr(e, 4, 20, AJ_CPU(cpsr));
	}
	bool test = in->op >= ALU_TST && in->op <= ALU_CMN;
	if (!test && in->rd != 15) {
		aStr(e, 0, 20, AJ_REG(in->rd));
	}
}

// LDR, LDRB, STR and STRB: the address in w1, the moved base in w8.
static void aicaJitMem(struct Emitter* e, struct AicaJit* J, const struct Inst* in, uint32_t a) {
	const struct Operand* op = &in->op2;
	aStrb(e, ZR, 20, AJ_CPU(fetchSeq));
	aicaJitGet(e, 6, in->rn, a);
	bool zero = op->isImm && !op->imm;
	if (op->isImm) {
		if (!zero) {
			aMovImm(e, 7, op->imm);
		}
	} else {
		aicaJitGet(e, 7, op->rm, a);
		unsigned s = op->amount;
		switch (op->type) {
		case SHIFT_LSL:
			if (s) {
				aLslImm(e, 7, 7, s);
			}
			break;
		case SHIFT_LSR:
			if (s) {
				aLsrImm(e, 7, 7, s);
			} else {
				aMovImm(e, 7, 0);
			}
			break;
		case SHIFT_ASR:
			aAsrImm(e, 7, 7, s ? s : 31);
			break;
		default:
			aRorImm(e, 7, 7, s);
			break;
		}
	}
	if (zero) {
		aMov(e, 8, 6);
	} else {
		aDp(e, in->up ? A_ADD : A_SUB, 8, 6, 7, S_LSL, 0);
	}
	aMov(e, 1, in->pre ? 8 : 6);
	bool word = in->size == 4;
	uint8_t* slow;
	uint8_t* done;
	// (cmp w1, #0x800000: the RAM and its repeats are below)
	emit32(e, 0x7140001F | (0x800u << 10) | (1u << 5));  // cmp w1, #0x800, lsl #12
	if (in->load) {
		slow = aBcond(e, C_HS, NULL);
		aDp(e, A_AND, 2, 1, 25, S_LSL, 0);
		if (word) {
			aLogicImm(e, A_AND_IMM, 2, 2, ~3u);
			aLdst(e, L_LDR, 3, 24, 2, L_UXTW);
			// a word from an address not a multiple of 4 comes rotated
			aUbfx(e, 4, 1, 0, 2);
			aLslImm(e, 4, 4, 3);
			aDp(e, A_RORV, 3, 3, 4, S_LSL, 0);
		} else {
			aLdst(e, L_LDRB, 3, 24, 2, L_UXTW);
		}
		aDpImm(e, A_ADD_IMM | W64, 22, 22, 1);
		done = aB(e, NULL);
		patchHere(e, slow);
		aMov(e, 28, 8);  // (the moved base survives the call in w28)
		aMovX(e, 0, 19);
		aMovImm(e, 2, in->size);
		aicaJitCallC(e, (const void*) aicaJitLoadSlow);
		aMov(e, 3, 0);
		aMov(e, 8, 28);
		patchHere(e, done);
		if (in->writeback || !in->pre) {
			aStr(e, 8, 20, AJ_REG(in->rn));
		}
		aDpImm(e, A_ADD_IMM | W64, 22, 22, 1);
		aStr(e, 3, 20, AJ_REG(in->rd));
		return;
	}
	// The value stored: a stored PC is 12 ahead
	if (in->rd == 15) {
		aMovImm(e, 3, a + 12);
	} else {
		aLdr(e, 3, 20, AJ_REG(in->rd));
	}
	slow = aBcond(e, C_HS, NULL);
	uint8_t* slow2 = NULL;
	uint8_t* slow3 = NULL;
	{
		aDp(e, A_AND, 2, 1, 25, S_LSL, 0);
		if (word) {
			aLogicImm(e, A_AND_IMM, 2, 2, ~3u);
		}
		// not the two words after it, which the pipeline already holds (always in C where those
		// may wrap round the end of the RAM, of either size)
		if (((a + 8) & 0x1FFFFC) < 8) {
			slow3 = aB(e, NULL);
		} else {
			aMovImm(e, 5, a + 4);
			aDp(e, A_AND, 5, 5, 25, S_LSL, 0);
			aDp(e, A_SUB, 5, 2, 5, S_LSL, 0);
			emit32(e, 0x7100001F | (8u << 10) | (5u << 5));  // cmp w5, #8
			slow3 = aBcond(e, C_LO, NULL);
		}
		// the word's bit: compiled from
		aLsrImm(e, 4, 2, 7);
		aLdst(e, L_LDR, 4, 26, 4, L_UXTW | 0x1000);  // [x26, w4, uxtw #2]
		aUbfx(e, 5, 2, 2, 5);
		aDp(e, A_LSRV, 4, 4, 5, S_LSL, 0);
		slow2 = aTbnz(e, 4, 0, NULL);
		aLdst(e, word ? L_STR : L_STRB, 3, 24, 2, L_UXTW);
		aDpImm(e, A_ADD_IMM | W64, 22, 22, 1);
		if (in->writeback || !in->pre) {
			aStr(e, 8, 20, AJ_REG(in->rn));
		}
		done = aB(e, NULL);
	}
	patchHere(e, slow);
	patchHere(e, slow2);
	if (slow3) {
		patchHere(e, slow3);
	}
	aMov(e, 28, 8);
	aMov(e, 2, 1);
	aMovX(e, 0, 19);
	aMovX(e, 1, 21);
	aMovImm(e, 4, in->size);
	aMovImm(e, 5, a);
	aicaJitCallC(e, (const void*) aicaJitStoreSlow);
	if (in->writeback || !in->pre) {
		aStr(e, 28, 20, AJ_REG(in->rn));
	}
	aicaJitLeave(e, J, (a + 4) | 2);
	patchHere(e, done);
}

// The code shared by the blocks: in from C (A, J, stop, the block's code) and out again.
static void aicaJitTrampoline(struct AicaJit* J, struct AICA* A) {
	struct Emitter em = { J->code, J->code, J->code + AICA_ARMJIT_ROOM };
	struct Emitter* e = &em;
	codeMemWrite();
	J->enter = (uint32_t (*)(struct AICA*, struct AicaJit*, uint64_t, const void*)) (void*) e->p;
	aPush(e, 29, 30, 96);
	aStp(e, 19, 20, 16);
	aStp(e, 21, 22, 32);
	aStp(e, 23, 24, 48);
	aStp(e, 25, 26, 64);
	aStp(e, 27, 28, 80);
	aMovX(e, 19, 0);
	aMovX(e, 21, 1);
	aMovX(e, 23, 2);
	aAddImmX(e, 20, 0, (uint32_t) offsetof(struct AICA, arm));
	aAddImmX(e, 24, 0, (uint32_t) offsetof(struct AICA, ram));
	aAddImmX(e, 27, 0, (uint32_t) offsetof(struct AICA, armClock));
	aAddImmX(e, 25, 0, (uint32_t) offsetof(struct AICA, ramMask));
	aLdr(e, 25, 25, 0);
	aLdrX(e, 26, 21, (unsigned) offsetof(struct AicaJit, words));
	aLdrX(e, 29, 21, (unsigned) offsetof(struct AicaJit, table));
	aLdrX(e, 22, 27, 0);
	aBr(e, 3);
	J->exit = e->p;
	aStrX(e, 22, 27, 0);
	aLdp(e, 19, 20, 16);
	aLdp(e, 21, 22, 32);
	aLdp(e, 23, 24, 48);
	aLdp(e, 25, 26, 64);
	aLdp(e, 27, 28, 80);
	aPop(e, 29, 30, 96);
	aRet(e);
	J->codeBase = e->p;
	J->codeAt = e->p;
	codeMemRun();
	codeMemFlush((char*) J->code, (char*) e->p);
	(void) A;
}

static bool aicaJitCodeCreate(struct AicaJit* J, struct AICA* A) {
	void* m = mmap(NULL, AICA_ARMJIT_CODE, PROT_READ | PROT_WRITE | PROT_EXEC, CODEMEM_FLAGS, -1, 0);
	if (m == MAP_FAILED) {
		return false;
	}
	J->code = m;
	aicaJitTrampoline(J, A);
	return true;
}

static void aicaJitCodeDestroy(struct AicaJit* J) {
	if (J->code) {
		munmap(J->code, AICA_ARMJIT_CODE);
	}
}

// Emits a block's code; false if there was no room (the caller throws every block away).
static bool aicaJitEmit(struct AicaJit* J, const struct AICA* A, struct AicaJitBlock* b) {
	if (J->codeAt + AICA_ARMJIT_ROOM > J->code + AICA_ARMJIT_CODE) {
		return false;
	}
	struct Emitter em = { J->codeAt, J->codeAt, J->codeAt + AICA_ARMJIT_ROOM };
	struct Emitter* e = &em;
	b->code = e->p;
	codeMemWrite();
	for (int i = 0; i < b->count; ++i) {
		const struct Inst* in = &b->inst[i];
		uint32_t a = b->start + 4u * (uint32_t) i;
		// (the steps stop at the first instruction that starts at or after the sample's end)
		aDp(e, A_SUBS | W64, ZR, 22, 23, S_LSL, 0);
		uint8_t* go = aBcond(e, C_LO, NULL);
		aicaJitLeave(e, J, a);
		patchHere(e, go);
		aDpImm(e, A_ADD_IMM | W64, 22, 22, 1);
		if (!aicaJitNative(A, in)) {
			if (i + 1 < b->count) {
				aicaJitCallSlow(e, J, in, b->stores[i], false);
			} else {
				// (on to the end, which leaves)
				aMovX(e, 0, 19);
				aMovX(e, 1, 21);
				aMovImm64(e, 2, (uint64_t) (uintptr_t) in);
				aMovImm(e, 3, b->stores[i]);
				aicaJitCallC(e, (const void*) aicaJitSlow);
			}
			continue;
		}
		// (a step sets fetchSeq; a load or store clears it)
		aMovImm(e, 0, 1);
		aStrb(e, 0, 20, AJ_CPU(fetchSeq));
		uint8_t* skip = NULL;
		if (in->cond != COND_AL) {
			aLdr(e, 0, 20, AJ_CPU(cpsr));
			aMsrNzcv(e, 0);
			skip = aBcond(e, in->cond ^ 1, NULL);
		}
		if (in->kind == I_B) {
			// The pipeline refilled at the target: its two fetches; then on there
			if (in->link) {
				aMovImm(e, 0, a + 4);
				aStr(e, 0, 20, AJ_REG(14));
			}
			aDpImm(e, A_ADD_IMM | W64, 22, 22, 2);
			aicaJitGoOn(e, J, in->target);
		} else if (in->kind == I_ALU && in->rd == 15) {
			// A jump: the result less bit 0 (in C if it's bit 1, or past the RAM); its fetches
			aicaJitAlu(e, in, a);
			aLogicImm(e, A_AND_IMM, 1, 0, ~1u);
			aLogicImm(e, A_ANDS_IMM, ZR, 1, 3);
			uint8_t* odd = aBcond(e, C_NE, NULL);
			aDp(e, A_SUBS, ZR, 1, 25, S_LSL, 0);
			uint8_t* far = aBcond(e, C_HI, NULL);
			aDpImm(e, A_ADD_IMM | W64, 22, 22, 2);
			aicaJitGoOnReg(e, J);
			patchHere(e, odd);
			patchHere(e, far);
			aicaJitCallSlow(e, J, in, 0, true);
		} else if (in->kind == I_ALU) {
			aicaJitAlu(e, in, a);
		} else if (in->kind == I_BLOCK) {
			aicaJitBlock(e, J, in, a);
		} else if (in->kind == I_MRS) {
			aLdr(e, 0, 20, in->spsr ? AJ_CPU(spsr) : AJ_CPU(cpsr));
			aStr(e, 0, 20, AJ_REG(in->rd));
		} else if (in->kind == I_MUL) {
			aicaJitMul(e, in, a);
		} else {
			aicaJitMem(e, J, in, a);
		}
		if (skip) {
			patchHere(e, skip);
		}
	}
	// At the end: on to the next block, unless the last instruction ran in C
	uint32_t end = b->start + 4u * b->count;
	if (aicaJitNative(A, &b->inst[b->count - 1])) {
		aicaJitGoOn(e, J, end);
	} else {
		aicaJitLeave(e, J, end | 1);
	}
	codeMemRun();
	if (e->p > e->end) {
		return false;
	}
	codeMemFlush((char*) b->code, (char*) e->p);
	J->codeAt = e->p;
	struct AicaJitEntry* t = &J->table[(b->start >> 2) & (AICA_ARMJIT_TABLE - 1)];
	t->pc = b->start;
	t->code = b->code;
	return true;
}
