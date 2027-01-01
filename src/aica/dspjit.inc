/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// The AICA's DSP program as AArch64 code (included by dc.c after aica.inc), run in place of
// aicaDspRun()'s steps when the recompiler is on. A program is compiled once, after aicaDspDecode()
// has decoded it, and run for every sample until MPRO is written again or a state is loaded. Each
// step does what the loop in aicaDspRun() does, in the same order, with what the loop works out at
// each step from the program worked out here instead: which input, whether TEMP, the shifter or the
// multiplier's B is needed, and when a sound memory read reaches MEMS (two steps on). COEF and MADRS
// are read as the steps run, as there, so a write to them between samples takes.
//
// Registers while the program runs:
//   x19 &A->dsp (TEMP is its first field), x20 &A->ram[0], x21 &A->regs[AICA_COEF], w22 the
//   accumulator (the step before's), w23 Y_REG, w24 FRC_REG, w25 ADRS_REG, w26 MDEC_CT, w27 the read
//   MEMS sees, w28 the read on its way; at [sp, 96] the ring's mask, its base and the RAM's mask
//   (even), at [sp, 112] A.
// ARQDC_NO_DSPJIT runs the steps instead.

struct AicaDspJit {
	bool valid, off;
	uint8_t* code;
	void (*run)(struct AicaDsp* D, uint8_t* ram, const uint8_t* coef, const uint32_t* ring, struct AICA* A,
		const uint32_t* armWords);
	uint8_t readAt;  // where the program leaves a read on its way (0xFF: none)
	uint64_t runs, compiles;  // (ARQDC_STATS)
};

#if defined(__aarch64__) && !defined(ARQDC_NO_A64_DSPJIT)
#include "a64/emit.h"
#include <sys/mman.h>
#include "codemem.h"

enum {
	AICA_DSPJIT_CODE = 128u << 10,  // more than a program's code may take
};

_Static_assert(offsetof(struct AicaDsp, temp) == 0, "TEMP first, for the host code");

// The bit per sound RAM word the ARM's recompiler has code from (NULL without it): a sound memory write
// (MWT) is compiled inline, with a call only when it lands on such a word.
#ifndef AICA_ARM_WORDS
#define AICA_ARM_WORDS(A) ((const uint32_t*) NULL)
#endif

// A sound memory write to a word the ARM's recompiler has code from, before the store.
static void aicaDspJitCode(struct AICA* A, uint32_t at) {
	AICA_RAM_WRITTEN(A, at, 2);
}

// CLS wd, wn: the bits after the sign bit that equal it
static void aicaDspCls(struct Emitter* e, int rd, int rn) {
	emit32(e, 0x5AC01400 | (rn << 5) | rd);
}

#define ADJ(field) ((unsigned) offsetof(struct AicaDsp, field))

// SBFX rd, rn, #lsb, #width
static void aicaDspSbfx(struct Emitter* e, int rd, int rn, unsigned lsb, unsigned width) {
	emit32(e, 0x13000000 | (lsb << 16) | ((lsb + width - 1) << 10) | (rn << 5) | rd);
}

// LDRSH rt, [rn, #offset]
static void aicaDspLdrsh(struct Emitter* e, int rt, int rn, unsigned offset) {
	emit32(e, 0x79C00000 | scaled(offset, 1) | (rn << 5) | rt);
}

// A word of TEMP (or any word array at x19) at (w26 + add) & 0x7F, into or from rt
static void aicaDspTemp(struct Emitter* e, bool store, int rt, unsigned add) {
	aDpImm(e, A_ADD_IMM, 7, 26, add);
	aAndBits(e, 7, 7, 0, 7);
	aLdst(e, store ? L_STR : L_LDR, rt, 19, 7, L_UXTW | 0x1000);
}

static void aicaDspCall(struct Emitter* e, const void* fn) {
	aMovImm64(e, 16, (uint64_t) (uintptr_t) fn);
	aBlr(e, 16);
}

// Emits the program; false if it didn't fit.
static bool aicaDspJitEmit(struct AicaDspJit* J, const struct AicaDsp* D) {
	struct Emitter em = { J->code, J->code, J->code + AICA_DSPJIT_CODE };
	struct Emitter* e = &em;
	codeMemWrite();
	aPush(e, 29, 30, 128);
	aStp(e, 19, 20, 16);
	aStp(e, 21, 22, 32);
	aStp(e, 23, 24, 48);
	aStp(e, 25, 26, 64);
	aStp(e, 27, 28, 80);
	aStrX(e, 3, SP, 96);
	aStrX(e, 5, SP, 104);
	aStrX(e, 4, SP, 112);
	aMovX(e, 19, 0);
	aMovX(e, 20, 1);
	aMovX(e, 21, 2);
	aLdr(e, 22, 19, ADJ(acc));
	aLdr(e, 23, 19, ADJ(yReg));
	aLdrh(e, 24, 19, ADJ(frcReg));
	aLdrh(e, 25, 19, ADJ(adrsReg));
	aLdr(e, 26, 19, ADJ(mdec));
	aLdr(e, 27, 19, ADJ(readData));
	aLdr(e, 28, 19, ADJ(readNext));
	unsigned pending = 0xFF;
	for (unsigned i = 0; i < D->steps; ++i) {
		const struct AicaDspStep* p = &D->step[i];
		if (i >= pending) {
			aMov(e, 27, 28);
			pending = 0xFF;
		}
		bool memory = (i & 1) && (p->mrd || p->mwt);
		// INPUTS in w1
		if (p->xsel || p->yrl || (p->adrl && p->shift != 3)) {
			if (p->ira < 0x20) {
				aLdr(e, 1, 19, ADJ(mems) + 4u * p->ira);
			} else if (p->ira < 0x30) {
				aLdr(e, 1, 19, ADJ(mixs) + 4u * (p->ira - 0x20u));
				aicaDspSbfx(e, 1, 1, 0, 20);
				aLslImm(e, 1, 1, 4);
			} else if (p->ira < 0x32) {
				aicaDspLdrsh(e, 1, 19, ADJ(exts) + 2u * (p->ira - 0x30u));
				aLslImm(e, 1, 1, 8);
			} else {
				aMov(e, 1, ZR);
			}
		}
		if (p->iwt) {
			aStr(e, 27, 19, ADJ(mems) + 4u * p->iwa);
		}
		// TEMP in w2
		if ((!p->zero && !p->bsel) || !p->xsel) {
			aicaDspTemp(e, false, 2, p->tra);
		}
		int b = p->zero ? -1 : p->bsel ? 22 : 2, x = p->xsel ? 1 : 2;
		// Y in w4
		switch (p->ysel) {
		case 0: aicaDspSbfx(e, 4, 24, 0, 13); break;
		case 1: aicaDspLdrsh(e, 4, 21, 4u * i); aAsrImm(e, 4, 4, 3); break;
		case 2: aAsrImm(e, 4, 23, 11); break;
		default: aUbfx(e, 4, 23, 4, 12); break;
		}
		if (p->yrl) {
			aMov(e, 23, 1);
		}
		// the shifter on the step before's accumulator, in w5
		if (p->twt || p->frcl || (memory && p->mwt) || (p->adrl && p->shift == 3) || p->ewt) {
			int from = 22;
			if (p->shift == 1 || p->shift == 2) {
				aLslImm(e, 5, 22, 1);
				from = 5;
			}
			if (p->shift < 2) {
				aMovImm(e, 6, 0x7FFFFF);
				aDp(e, A_SUBS, ZR, from, 6, S_LSL, 0);
				aCsel(e, 5, from, 6, C_LT);
				aMovImm(e, 6, (uint32_t) -0x800000);
				aDp(e, A_SUBS, ZR, 5, 6, S_LSL, 0);
				aCsel(e, 5, 5, 6, C_GT);
			} else {
				aicaDspSbfx(e, 5, from, 0, 24);
			}
		}
		// the next accumulator, in w6: X times Y's upper part, plus B, held to 26 bits
		aSmull(e, 6, x, 4);
		aAsrImmX(e, 6, 6, 12);
		if (b >= 0) {
			aDp(e, p->negb ? A_SUB : A_ADD, 6, 6, b, S_LSL, 0);
		}
		aicaDspSbfx(e, 6, 6, 0, 26);
		if (p->twt) {
			aicaDspTemp(e, true, 5, p->twa);
		}
		if (p->frcl) {
			if (p->shift == 3) {
				aAndBits(e, 24, 5, 0, 12);
			} else {
				aUbfx(e, 24, 5, 11, 13);
			}
		}
		// the sound memory's address, in w9 (ADRS_REG as it was)
		if (memory) {
			aLdrh(e, 9, 21, AICA_MADRS - AICA_COEF + 4u * p->masa);
			if (p->adreb) {
				aDp(e, A_ADD, 9, 9, 25, S_LSL, 0);
			}
			if (p->nxadr) {
				aDpImm(e, A_ADD_IMM, 9, 9, 1);
			}
			aLdrX(e, 10, SP, 96);
			if (p->table) {
				aUxth(e, 9, 9);
			} else {
				aDp(e, A_ADD, 9, 9, 26, S_LSL, 0);
				aLdr(e, 11, 10, 0);
				aDp(e, A_AND, 9, 9, 11, S_LSL, 0);
			}
			aLdr(e, 11, 10, 4);
			aDp(e, A_ADD, 9, 11, 9, S_LSL, 1);
			aLdr(e, 11, 10, 8);
			aDp(e, A_AND, 9, 9, 11, S_LSL, 0);
		}
		if (p->adrl) {
			aUbfx(e, 25, p->shift == 3 ? 5 : 1, p->shift == 3 ? 12 : 16, 12);
		}
		if (p->ewt) {
			aAsrImm(e, 7, 5, 8);
			aStrh(e, 7, 19, ADJ(efreg) + 2u * p->ewa);
		}
		aMov(e, 22, 6);
		// the read, then the write (the C keeps w9 and w5 only in the registers it saves)
		if (memory) {
			if (p->mwt) {
				aStr(e, 5, SP, 120);
			}
			if (p->mrd) {
				// the sample at w9 in sound RAM (x20), as the interpreter reads it
				if (p->nofl) {
					aLdst(e, L_LDRSH, 0, 20, 9, L_UXTW);
					aLslImm(e, 28, 0, 8);
				} else {
					// aicaDspUnpack(): sign, exponent and mantissa; an exponent of 12 or more is
					// the mantissa less 2048 when negative, else the 24-bit number with the
					// mantissa under the sign and its complement, shifted right by the exponent
					aLdst(e, L_LDRH, 0, 20, 9, L_UXTW);
					aLsrImm(e, 1, 0, 15);
					aUbfx(e, 2, 0, 11, 4);
					aUbfx(e, 3, 0, 0, 11);
					aLslImm(e, 16, 1, 23);
					aLogicImm(e, A_EOR_IMM, 17, 1, 1);
					aDp(e, A_ORR, 16, 16, 17, S_LSL, 22);
					aDp(e, A_ORR, 16, 16, 3, S_LSL, 11);
					aicaDspSbfx(e, 16, 16, 0, 24);
					aDp(e, A_ASRV, 16, 16, 2, S_LSL, 0);
					aDp(e, A_SUB, 17, 3, 1, S_LSL, 11);
					aDpImm(e, A_SUBS_IMM, ZR, 2, 12);
					aCsel(e, 28, 17, 16, C_HS);
				}
				pending = i + 2;
			}
			if (p->mwt) {
				// a word the ARM's code came from is the recompiler's to know of first
				aLdrX(e, 1, SP, 104);
				uint8_t* none = emitSite(e, 0xB4000000 | 1);  // CBZ x1
				aLsrImm(e, 2, 9, 2);
				aLsrImm(e, 3, 2, 5);
				aLdst(e, L_LDR, 3, 1, 3, L_UXTW | 0x1000);
				aDp(e, A_LSRV, 3, 3, 2, S_LSL, 0);
				uint8_t* clear = aTbz(e, 3, 0, NULL);
				aStr(e, 9, SP, 124);
				aLdrX(e, 0, SP, 112);
				aMov(e, 1, 9);
				aicaDspCall(e, (const void*) aicaDspJitCode);
				aLdr(e, 9, SP, 124);
				patchHere(e, none);
				patchHere(e, clear);
				// as aicaDspPack() (or the top 16 bits with NOFL), into the halfword at w9
				aLdr(e, 5, SP, 120);
				if (p->nofl) {
					aAsrImm(e, 0, 5, 8);
				} else {
					aUbfx(e, 1, 5, 0, 24);
					aLslImm(e, 2, 1, 8);
					aicaDspCls(e, 2, 2);
					aMovImm(e, 3, 12);
					aDpImm(e, A_SUBS_IMM, ZR, 2, 12);
					aCsel(e, 2, 2, 3, C_LO);
					aDp(e, A_LSLV, 3, 1, 2, S_LSL, 0);
					aUbfx(e, 3, 3, 11, 11);
					aUbfx(e, 4, 1, 0, 11);
					aDpImm(e, A_SUBS_IMM, ZR, 2, 12);
					aCsel(e, 3, 4, 3, C_EQ);
					aLsrImm(e, 4, 1, 23);
					aDp(e, A_ORR, 0, 3, 2, S_LSL, 11);
					aDp(e, A_ORR, 0, 0, 4, S_LSL, 15);
				}
				aLdst(e, L_STRH, 0, 20, 9, L_UXTW);
			}
		}
	}
	J->readAt = (uint8_t) pending;
	aStr(e, 22, 19, ADJ(acc));
	aStr(e, 23, 19, ADJ(yReg));
	aStrh(e, 24, 19, ADJ(frcReg));
	aStrh(e, 25, 19, ADJ(adrsReg));
	aStr(e, 27, 19, ADJ(readData));
	aStr(e, 28, 19, ADJ(readNext));
	aLdp(e, 19, 20, 16);
	aLdp(e, 21, 22, 32);
	aLdp(e, 23, 24, 48);
	aLdp(e, 25, 26, 64);
	aLdp(e, 27, 28, 80);
	aPop(e, 29, 30, 128);
	aRet(e);
	codeMemRun();
	if (e->p > e->end) {
		return false;
	}
	codeMemFlush((char*) J->code, (char*) e->p);
	J->run = (void (*)(struct AicaDsp*, uint8_t*, const uint8_t*, const uint32_t*, struct AICA*, const uint32_t*))
		(void*) J->code;
	return true;
}
#undef ADJ

static struct AicaDspJit* aicaDspJitCreate(void) {
	struct AicaDspJit* J = calloc(1, sizeof(*J));
	if (!J) {
		return NULL;
	}
	J->off = getenv("ARQDC_NO_DSPJIT") != NULL;
	void* m = mmap(NULL, AICA_DSPJIT_CODE, PROT_READ | PROT_WRITE | PROT_EXEC, CODEMEM_FLAGS, -1, 0);
	if (m == MAP_FAILED) {
		J->off = true;
	} else {
		J->code = m;
	}
	return J;
}

static void aicaDspJitDestroy(struct AicaDspJit* J) {
	if (J) {
		if (getenv("ARQDC_STATS")) {
			fprintf(stderr, "DSP programs: %llu samples, %llu compiled\n", (unsigned long long) J->runs, (unsigned long long) J->compiles);
		}
		if (J->code) {
			munmap(J->code, AICA_DSPJIT_CODE);
		}
		free(J);
	}
}

// Runs the program's steps for a sample (MPRO decoded, at least one step), as aicaDspRun()'s loop
// does; false to leave them to it. A read left on its way by a state from elsewhere goes to the loop.
static bool aicaDspJitRun(struct AicaDspJit* J, struct AICA* A, uint32_t ringMask, uint32_t base) {
	struct AicaDsp* D = &A->dsp;
	if (!J || J->off || D->readAt != 0xFF) {
		return false;
	}
	if (!J->valid) {
		if (!aicaDspJitEmit(J, D)) {
			J->off = true;
			return false;
		}
		J->valid = true;
		++J->compiles;
	}
	++J->runs;
	uint32_t ring[3] = { ringMask, base, A->ramMask & ~1u };
	J->run(D, A->ram, &A->regs[AICA_COEF], ring, A, AICA_ARM_WORDS(A));
	D->readAt = J->readAt;
	return true;
}
#else
static struct AicaDspJit* aicaDspJitCreate(void) {
	return NULL;
}

static void aicaDspJitDestroy(struct AicaDspJit* J) {
	(void) J;
}

static bool aicaDspJitRun(struct AicaDspJit* J, struct AICA* A, uint32_t ringMask, uint32_t base) {
	(void) J, (void) A, (void) ringMask, (void) base;
	return false;
}
#endif

// After MPRO is decoded again, or a state is loaded: the program is compiled again before it next runs.
static void aicaDspJitChanged(struct AicaDspJit* J) {
	if (J) {
		J->valid = false;
	}
}
