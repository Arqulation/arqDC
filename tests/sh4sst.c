/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The SH-4 interpreter against the SingleStepTests SH-4 set (tests/README.md says where it comes from):
// for each instruction encoding, 500 runs of four instructions from a random state, with the state after
// them and the memory accesses they made.
//
// The set was made with Reicast's interpreter, which is not the manual: it takes no exceptions but
// TRAPA, sets no FPU flags, banks R0-R7 by SR.RB alone and rounds with the host's FPU. So a run that
// differs is put in one of these, and only the last is a failure:
//   float     FPU registers within the set's own tolerance (its README's compare_floats)
//   flags     FPSCR's flag and cause bits differ, everything else matches
//   exception this interpreter took an exception the manual asks for (privilege, SR.FD, the FPU's), and
//             the set did not. One for SR.FD or privilege is run again with SR.FD clear and SR.MD set,
//             and counted here only if the instruction then matches (otherwise it is a FAIL)
//   banking   R0-R7 match once swapped with the other bank: SR.MD clear with SR.RB set
//   set       one of the set's own departures from the manual, listed below with its reason
//   FAIL      anything else
//
// sh4sst [-v] [-a] [-q] directory-or-files...
//   -v  print the first run of each kind that differs, field by field
//   -q  only the totals
//   -a  print every run that fails, not just the first
// The last line ends with a hash of every state this interpreter left, to compare across hosts.

#include <dirent.h>
#include <float.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sh4/sh4.h"

struct Cycle {
	uint32_t actions, fetchAddr, fetchVal, writeAddr;
	uint64_t writeVal;
	uint32_t writeSize, readAddr;
	uint64_t readVal;
	uint32_t readSize;
};

// One run's bus, as the set describes it
static struct {
	struct Cycle cycles[4];
	uint32_t opcodes[5];
	uint32_t base;
	int fetches, reads, writes;
	bool fetchWrong, readWrong, writeWrong;
	int exceptions;
	uint32_t exception;
} sst;

static uint32_t sstFetch(uint32_t a) {
	if (sst.fetches < 4 && (sst.cycles[sst.fetches].actions & 4) && sst.cycles[sst.fetches].fetchAddr != a) {
		sst.fetchWrong = true;
	}
	++sst.fetches;
	uint32_t offset = a - sst.base;
	return offset < 8 && !(offset & 1) ? sst.opcodes[offset / 2] : sst.opcodes[4];
}

static const struct Cycle* sstAccess(uint32_t kind) {
	for (int i = 0; i < 4; ++i) {
		if (sst.cycles[i].actions & kind) {
			return &sst.cycles[i];
		}
	}
	return NULL;
}

static uint64_t sstMask(unsigned size) {
	return size >= 8 ? ~0ull : (1ull << (8 * size)) - 1;
}

static uint64_t sstRead(uint32_t a, unsigned size) {
	const struct Cycle* c = sstAccess(1);
	if (sst.reads++ || !c || c->readAddr != a || c->readSize != size) {
		sst.readWrong = true;
	}
	return c ? c->readVal & sstMask(size) : 0;
}

static void sstWrite(uint32_t a, uint64_t v, unsigned size) {
	const struct Cycle* c = sstAccess(2);
	if (sst.writes++ || !c || c->writeAddr != a || c->writeSize != size || (c->writeVal & sstMask(size)) != (v & sstMask(size))) {
		sst.writeWrong = true;
	}
}

#define SH4_FLAT
#define SH4_FETCH(S, a) ((uint16_t) sstFetch(a))
#define SH4_READ8(S, a) ((uint32_t) sstRead(a, 1))
#define SH4_READ16(S, a) ((uint32_t) sstRead(a, 2))
#define SH4_READ32(S, a) ((uint32_t) sstRead(a, 4))
#define SH4_READ64(S, a) sstRead(a, 8)
#define SH4_WRITE8(S, a, v) sstWrite(a, v, 1)
#define SH4_WRITE16(S, a, v) sstWrite(a, v, 2)
#define SH4_WRITE32(S, a, v) sstWrite(a, v, 4)
#define SH4_WRITE64(S, a, v) sstWrite(a, v, 8)
#define SH4_ON_EXCEPTION(S, code) (++sst.exceptions, sst.exception = (code))
#include "sh4/sh4.inc"

// A state as the set stores it: 69 longwords in this order
enum { ST_R = 0, ST_RB = 16, ST_FP0 = 24, ST_FP1 = 40, ST_PC = 56, ST_GBR, ST_SR, ST_SSR, ST_SPC, ST_VBR, ST_SGR, ST_DBR, ST_MACL, ST_MACH, ST_PR, ST_FPSCR, ST_FPUL, ST_COUNT };

static const char* sstFieldName(int i, char* buf) {
	static const char* names[] = { "PC", "GBR", "SR", "SSR", "SPC", "VBR", "SGR", "DBR", "MACL", "MACH", "PR", "FPSCR", "FPUL" };
	if (i < ST_RB) {
		sprintf(buf, "R%d", i);
	} else if (i < ST_FP0) {
		sprintf(buf, "R%d_BANK", i - ST_RB);
	} else if (i < ST_FP1) {
		sprintf(buf, "XF%d", i - ST_FP0);
	} else if (i < ST_PC) {
		sprintf(buf, "FR%d", i - ST_FP1);
	} else {
		return names[i - ST_PC];
	}
	return buf;
}

static void sstLoad(struct SH4* S, const uint32_t* v) {
	memcpy(S->regs.r, v + ST_R, 16 * 4);
	memcpy(S->regs.rbank, v + ST_RB, 8 * 4);
	memcpy(S->regs.xf, v + ST_FP0, 16 * 4);
	memcpy(S->regs.fr, v + ST_FP1, 16 * 4);
	S->regs.pc = v[ST_PC];
	S->regs.gbr = v[ST_GBR];
	S->regs.sr = v[ST_SR];
	S->regs.ssr = v[ST_SSR];
	S->regs.spc = v[ST_SPC];
	S->regs.vbr = v[ST_VBR];
	S->regs.sgr = v[ST_SGR];
	S->regs.dbr = v[ST_DBR];
	S->regs.macl = v[ST_MACL];
	S->regs.mach = v[ST_MACH];
	S->regs.pr = v[ST_PR];
	S->regs.fpscr = v[ST_FPSCR];
	S->regs.fpul = v[ST_FPUL];
}

static void sstSave(const struct SH4* S, uint32_t* v) {
	memcpy(v + ST_R, S->regs.r, 16 * 4);
	memcpy(v + ST_RB, S->regs.rbank, 8 * 4);
	memcpy(v + ST_FP0, S->regs.xf, 16 * 4);
	memcpy(v + ST_FP1, S->regs.fr, 16 * 4);
	v[ST_PC] = S->regs.pc;
	v[ST_GBR] = S->regs.gbr;
	v[ST_SR] = S->regs.sr;
	v[ST_SSR] = S->regs.ssr;
	v[ST_SPC] = S->regs.spc;
	v[ST_VBR] = S->regs.vbr;
	v[ST_SGR] = S->regs.sgr;
	v[ST_DBR] = S->regs.dbr;
	v[ST_MACL] = S->regs.macl;
	v[ST_MACH] = S->regs.mach;
	v[ST_PR] = S->regs.pr;
	v[ST_FPSCR] = S->regs.fpscr;
	v[ST_FPUL] = S->regs.fpul;
}

// The set README's compare_floats, for singles, and the same idea for doubles.
static bool sstCloseS(uint32_t mine, uint32_t theirs) {
	float a = sh4F(mine), b = sh4F(theirs);
	if (a == b || mine == theirs || (a != a && b != b)) {
		return true;
	}
	uint32_t d = mine - theirs;
	return d < 5 || d > 0xFFFFFFFD || (b - a) < 0.0000001f;
}

static bool sstCloseD(uint64_t mine, uint64_t theirs) {
	double a = sh4D(mine), b = sh4D(theirs);
	if (a == b || mine == theirs || (a != a && b != b)) {
		return true;
	}
	uint64_t d = mine - theirs;
	return d < 5 || d > ~0ull - 4;
}

enum { K_PASS, K_FLOAT, K_FLAGS, K_EXCEPTION, K_BANKING, K_SET, K_FAIL, K_COUNT };
static const char* kindNames[K_COUNT] = { "pass", "float", "flags", "exception", "banking", "set", "FAIL" };

// Where the set departs from the manual (section numbers are the SH-4 Software Manual's)
enum { SET_SLEEP, SET_RB, SET_RTE_SLOT, SET_FPSCR_RESERVED, SET_DIV1_SAME, SET_UNDEFINED, SET_INNER, SET_COUNT };
static const char* setReasons[SET_COUNT] = {
	"SLEEP: the set stays on it; here the CPU sleeps with the PC past it, where an interrupt returns",
	"SR.RB cleared by the set when SR.MD is clear; the manual keeps it (2.2)",
	"RTE's slot on the old bank in the set; on the bank SSR selects here (7.1)",
	"FPSCR's reserved bits 22-31 kept by the set; LDS masks them (9, LDS)",
	"DIV1 Rn,Rn: the set divides by the shifted Rn; the manual reads Rm first (9.19)",
	"FCNVSD and FCNVDS with FPSCR.PR clear (undefined): nothing in the set, the double form here",
	"FIPR and FTRV: the set's sum is single precision along the way (overflowing early, losing bits); here\n"
	"         the result is the exact sum's, within 2 units in the last place, or its overflow (9.31)",
};
static int setCounts[SET_COUNT];

// Whether mine and theirs agree but for the FPU's registers within tolerance; pr says they hold doubles.
static bool sstFloatsClose(const uint32_t* mine, const uint32_t* theirs, bool pr) {
	for (int i = ST_FP0; i < ST_PC; i += 2) {
		if (mine[i] == theirs[i] && mine[i + 1] == theirs[i + 1]) {
			continue;
		}
		if (pr) {
			uint64_t a = (uint64_t) mine[i] << 32 | mine[i + 1], b = (uint64_t) theirs[i] << 32 | theirs[i + 1];
			if (!sstCloseD(a, b) && !(sstCloseS(mine[i], theirs[i]) && sstCloseS(mine[i + 1], theirs[i + 1]))) {
				return false;
			}
		} else if (!sstCloseS(mine[i], theirs[i]) || !sstCloseS(mine[i + 1], theirs[i + 1])) {
			return false;
		}
	}
	return mine[ST_FPUL] == theirs[ST_FPUL] || sstCloseS(mine[ST_FPUL], theirs[ST_FPUL]);
}

// For FIPR and FTRV: whether every result that differs from the set's is the exact inner product's
// (within 2 units in the last place, or an overflow where the exact sum is past the single range), and
// at least one of the set's is not.
static bool sstInnerCloser(unsigned id, unsigned op, const uint32_t* initial, const uint32_t* mine, const uint32_t* theirs) {
	unsigned n = (op >> 8) & 12, m = (op >> 6) & 12;
	const uint32_t* fr = initial + ST_FP1;
	const uint32_t* xf = initial + ST_FP0;
	bool any = false;
	for (unsigned k = 0; k < 4; ++k) {
		unsigned r = id == SH4_OP_FIPR ? n + 3 : n + k;
		if (id == SH4_OP_FIPR && k) {
			break;
		}
		if (mine[ST_FP1 + r] == theirs[ST_FP1 + r]) {
			continue;
		}
		double exact = 0;
		for (unsigned j = 0; j < 4; ++j) {
			float a = id == SH4_OP_FIPR ? sh4F(fr[m + j]) : sh4F(xf[k + 4 * j]);
			exact += (double) a * sh4F(fr[n + j]);
		}
		float x = sh4F(mine[ST_FP1 + r]), y = sh4F(theirs[ST_FP1 + r]);
		if (x != x && y != y) {
			continue;  // NaNs both, the set's the host's
		}
		if (exact != exact) {
			return false;
		}
		double ulp = fabs((double) nextafterf((float) exact, INFINITY) - (float) exact);
		bool mineClose = fabs(exact) > FLT_MAX ? fabsf(x) >= FLT_MAX && (x < 0) == (exact < 0) : fabs(x - exact) <= 2 * ulp;
		bool theirsClose = fabs(exact) > FLT_MAX ? fabsf(y) >= FLT_MAX && (y < 0) == (exact < 0) : fabs(y - exact) <= 2 * ulp;
		if (!mineClose) {
			return false;
		}
		any |= !theirsClose;
	}
	return any;
}

static int sstKind(const struct SH4* S, const uint32_t* initial, const uint32_t* mine, const uint32_t* theirs, bool pr) {
	bool bus = !sst.fetchWrong && !sst.readWrong && !sst.writeWrong && (sst.reads > 0) == (sstAccess(1) != NULL) && (sst.writes > 0) == (sstAccess(2) != NULL);
	if (bus && !memcmp(mine, theirs, ST_COUNT * 4)) {
		return K_PASS;
	}
	if (sst.exceptions) {
		return K_EXCEPTION;  // the set takes none, TRAPA included (it runs as a NOP there)
	}
	if (!bus) {
		return K_FAIL;
	}
	unsigned op = sst.opcodes[1], id = sh4OpOf[op];
	if (id == SH4_OP_DIV1 && ((op >> 8) & 15) == ((op >> 4) & 15)) {
		++setCounts[SET_DIV1_SAME];
		return K_SET;
	}
	if ((id == SH4_OP_FCNVSD || id == SH4_OP_FCNVDS) && !pr) {
		++setCounts[SET_UNDEFINED];
		return K_SET;
	}
	uint32_t m[ST_COUNT];
	memcpy(m, mine, sizeof(m));
	// the FPU's registers within tolerance
	bool floats = memcmp(m + ST_FP0, theirs + ST_FP0, 32 * 4) || m[ST_FPUL] != theirs[ST_FPUL];
	if (floats && sstFloatsClose(m, theirs, pr)) {
		memcpy(m + ST_FP0, theirs + ST_FP0, 32 * 4);
		m[ST_FPUL] = theirs[ST_FPUL];
	} else {
		floats = false;
	}
	bool flags = (m[ST_FPSCR] ^ theirs[ST_FPSCR]) & 0x3F07C;
	if (flags && !((m[ST_FPSCR] ^ theirs[ST_FPSCR]) & ~0x3F07Cu)) {
		m[ST_FPSCR] = theirs[ST_FPSCR];
	} else {
		flags = false;
	}
	int reason = -1;
	if (id == SH4_OP_SLEEP && S->sleeping && m[ST_PC] == theirs[ST_PC] + 2) {
		m[ST_PC] = theirs[ST_PC];
		reason = SET_SLEEP;
	}
	if ((id == SH4_OP_LDSFPSCR || id == SH4_OP_LDSMFPSCR) && !((m[ST_FPSCR] ^ theirs[ST_FPSCR]) & SH4_FPSCR_MASK)) {
		m[ST_FPSCR] = theirs[ST_FPSCR];
		reason = SET_FPSCR_RESERVED;
	}
	if ((m[ST_SR] ^ theirs[ST_SR]) == SH4_SR_RB && !(m[ST_SR] & SH4_SR_MD)) {
		m[ST_SR] = theirs[ST_SR];
		reason = SET_RB;
	}
	if (id == SH4_OP_RTE && m[ST_R + 1] != theirs[ST_R + 1]) {
		// the slot's ADD R1,R1 doubled the other bank's R1
		bool others = false;
		for (int i = 0; i < ST_COUNT; ++i) {
			others |= i != ST_R + 1 && i != ST_RB + 1 && m[i] != theirs[i];
		}
		if (!others) {
			m[ST_R + 1] = theirs[ST_R + 1];
			m[ST_RB + 1] = theirs[ST_RB + 1];
			reason = SET_RTE_SLOT;
		}
	}
	if (!memcmp(m, theirs, sizeof(m))) {
		if (reason >= 0) {
			++setCounts[reason];
			return K_SET;
		}
		return flags ? K_FLAGS : floats ? K_FLOAT : K_FAIL;
	}
	for (int i = 0; i < 8; ++i) {
		uint32_t t = m[ST_R + i];
		m[ST_R + i] = m[ST_RB + i];
		m[ST_RB + i] = t;
	}
	if (!memcmp(m, theirs, sizeof(m)) && (theirs[ST_SR] & SH4_SR_RB) && !(theirs[ST_SR] & SH4_SR_MD)) {
		return K_BANKING;
	}
	if ((id == SH4_OP_FIPR || id == SH4_OP_FTRV) && sstInnerCloser(id, op, initial, mine, theirs)) {
		++setCounts[SET_INNER];
		return K_SET;
	}
	return K_FAIL;
}

static void sstPrint(const char* file, int index, int kind, const uint32_t* initial, const uint32_t* mine, const uint32_t* theirs) {
	char buf[16];
	printf("  %s run %d (%s): opcode %04X, SR %08X, FPSCR %08X", file, index, kindNames[kind], (unsigned) sst.opcodes[1],
		(unsigned) initial[ST_SR], (unsigned) initial[ST_FPSCR]);
	if (sst.exceptions) {
		printf(", exception %03X", (unsigned) sst.exception);
	}
	printf("\n");
	if (sst.fetchWrong) {
		printf("    fetches went elsewhere\n");
	}
	if (sst.readWrong || (sst.reads > 0) != (sstAccess(1) != NULL)) {
		const struct Cycle* c = sstAccess(1);
		printf("    read: %d made, the set has %s %08X size %u\n", sst.reads, c ? "one at" : "none", c ? (unsigned) c->readAddr : 0, c ? (unsigned) c->readSize : 0);
	}
	if (sst.writeWrong || (sst.writes > 0) != (sstAccess(2) != NULL)) {
		const struct Cycle* c = sstAccess(2);
		printf("    write: %d made, the set has %s %08X = %llX size %u\n", sst.writes, c ? "one at" : "none", c ? (unsigned) c->writeAddr : 0,
			c ? (unsigned long long) c->writeVal : 0ull, c ? (unsigned) c->writeSize : 0);
	}
	for (int i = 0; i < ST_COUNT; ++i) {
		if (mine[i] != theirs[i]) {
			printf("    %-8s mine %08X set %08X (was %08X)\n", sstFieldName(i, buf), (unsigned) mine[i], (unsigned) theirs[i], (unsigned) initial[i]);
		}
	}
}

static int totals[K_COUNT];
// FNV-1a over every run's state after it: the same on every host when the FPU is bit for bit
static uint64_t stateHash = 0xCBF29CE484222325ull;

static void hashState(const uint32_t* v) {
	for (int i = 0; i < ST_COUNT; ++i) {
		for (int b = 0; b < 32; b += 8) {
			stateHash = (stateHash ^ ((v[i] >> b) & 0xFF)) * 0x100000001B3ull;
		}
	}
}
static bool verbose, quiet, all;

static uint32_t rd32(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static uint64_t rd64(const uint8_t* p) {
	return rd32(p) | (uint64_t) rd32(p + 4) << 32;
}

// One run: the CPU from the run's state, to the end of its fourth fetch.
static void sstRun(struct SH4* S, const uint32_t* initial, uint32_t* mine) {
	sh4Reset(S);
	sstLoad(S, initial);
	sst.base = initial[ST_PC];
	sst.fetches = sst.reads = sst.writes = sst.exceptions = 0;
	sst.fetchWrong = sst.readWrong = sst.writeWrong = false;
	for (int steps = 0; sst.fetches < 4 && steps < 8; ++steps) {
		sh4Step(S);
	}
	sstSave(S, mine);
}

static bool sstFile(const char* path) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "sh4sst: can't open %s\n", path);
		return false;
	}
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* data = malloc((size_t) size);
	if (!data || fread(data, 1, (size_t) size, f) != (size_t) size) {
		fprintf(stderr, "sh4sst: can't read %s\n", path);
		fclose(f);
		free(data);
		return false;
	}
	fclose(f);
	const char* name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	bool pr = strstr(name, "_pr1") != NULL;
	int counts[K_COUNT] = { 0 };
	bool shown[K_COUNT] = { false };
	struct SH4 cpu;
	long at = 0;
	int index = 0;
	while (at + 4 <= size) {
		long start = at;
		long testSize = (int32_t) rd32(data + at);
		if (testSize <= 0 || start + testSize > size) {
			fprintf(stderr, "sh4sst: %s: run %d is cut short\n", name, index);
			break;
		}
		at += 4;
		uint32_t initial[ST_COUNT], final[ST_COUNT], mine[ST_COUNT];
		for (int s = 0; s < 2; ++s) {
			uint32_t* v = s ? final : initial;
			for (int i = 0; i < ST_COUNT; ++i) {
				v[i] = rd32(data + at + 8 + 4 * i);
			}
			at += (int32_t) rd32(data + at);
		}
		const uint8_t* c = data + at + 12;
		for (int i = 0; i < 4; ++i, c += 44) {
			struct Cycle* y = &sst.cycles[i];
			y->actions = rd32(c);
			y->fetchAddr = rd32(c + 4);
			y->fetchVal = rd32(c + 8);
			y->writeAddr = rd32(c + 12);
			y->writeVal = rd64(c + 16);
			y->writeSize = rd32(c + 24);
			y->readAddr = rd32(c + 28);
			y->readVal = rd64(c + 32);
			y->readSize = rd32(c + 40);
		}
		at += (int32_t) rd32(data + at);
		for (int i = 0; i < 5; ++i) {
			sst.opcodes[i] = rd32(data + at + 8 + 4 * i);
		}
		at = start + testSize;

		sstRun(&cpu, initial, mine);
		hashState(mine);
		int kind = sstKind(&cpu, initial, mine, final, pr);
		unsigned id = sh4OpOf[sst.opcodes[1]];
		if (kind == K_EXCEPTION && id != SH4_OP_STCSR && id != SH4_OP_STCMSR &&
			(sst.exception == SH4_EXC_FPU_DISABLE || sst.exception == SH4_EXC_ILLEGAL)) {
			// Again with SR.FD clear and SR.MD set, so the instruction itself is checked: the set's
			// banks follow SR.RB alone, which is what SR.MD set gives here too.
			uint32_t again[ST_COUNT], expected[ST_COUNT];
			memcpy(again, initial, sizeof(again));
			memcpy(expected, final, sizeof(expected));
			again[ST_SR] = (again[ST_SR] & ~SH4_SR_FD) | SH4_SR_MD;
			if (id != SH4_OP_LDCSR && id != SH4_OP_LDCMSR && id != SH4_OP_RTE) {
				expected[ST_SR] = (expected[ST_SR] & ~SH4_SR_FD) | SH4_SR_MD;
			}
			sstRun(&cpu, again, mine);
			hashState(mine);
			kind = sstKind(&cpu, again, mine, expected, pr);
			if (kind == K_PASS || kind == K_EXCEPTION) {
				kind = K_EXCEPTION;
			} else if (kind == K_FAIL) {
				memcpy(initial, again, sizeof(again));
				memcpy(final, expected, sizeof(expected));
			}
		}
		++counts[kind];
		if ((verbose && kind != K_PASS && !shown[kind]) || (all && kind == K_FAIL)) {
			shown[kind] = true;
			sstPrint(name, index, kind, initial, mine, final);
		}
		++index;
	}
	free(data);
	if (!quiet && counts[K_PASS] != index) {
		printf("%s:", name);
		for (int k = 0; k < K_COUNT; ++k) {
			if (counts[k]) {
				printf(" %s %d", kindNames[k], counts[k]);
			}
		}
		printf("\n");
	}
	for (int k = 0; k < K_COUNT; ++k) {
		totals[k] += counts[k];
	}
	return true;
}

static int byName(const void* a, const void* b) {
	return strcmp(*(char* const*) a, *(char* const*) b);
}

int main(int argc, char** argv) {
	if (!sh4DecodeInit()) {
		fprintf(stderr, "sh4sst: two encodings overlap in sh4-ops.h\n");
		return 1;
	}
	int files = 0;
	for (int a = 1; a < argc; ++a) {
		if (!strcmp(argv[a], "-v")) {
			verbose = true;
			continue;
		}
		if (!strcmp(argv[a], "-a")) {
			all = true;
			continue;
		}
		if (!strcmp(argv[a], "-q")) {
			quiet = true;
			continue;
		}
		DIR* dir = opendir(argv[a]);
		if (!dir) {
			files += sstFile(argv[a]);
			continue;
		}
		char** names = NULL;
		size_t count = 0;
		struct dirent* e;
		while ((e = readdir(dir))) {
			size_t n = strlen(e->d_name);
			if (n > 9 && !strcmp(e->d_name + n - 9, ".json.bin")) {
				names = realloc(names, (count + 1) * sizeof(*names));
				names[count] = malloc(strlen(argv[a]) + n + 2);
				sprintf(names[count++], "%s/%s", argv[a], e->d_name);
			}
		}
		closedir(dir);
		qsort(names, count, sizeof(*names), byName);
		for (size_t i = 0; i < count; ++i) {
			files += sstFile(names[i]);
			free(names[i]);
		}
		free(names);
	}
	if (!files) {
		fprintf(stderr, "usage: sh4sst [-v] [-a] [-q] directory-or-files...\n");
		return 2;
	}
	printf("%d files:", files);
	for (int k = 0; k < K_COUNT; ++k) {
		printf(" %s %d", kindNames[k], totals[k]);
	}
	printf("; states' hash %016llX\n", (unsigned long long) stateHash);
	if (totals[K_SET] && !quiet) {
		printf("the set's own departures from the manual:\n");
		for (int r = 0; r < SET_COUNT; ++r) {
			if (setCounts[r]) {
				printf("  %5d  %s\n", setCounts[r], setReasons[r]);
			}
		}
	}
	return totals[K_FAIL] ? 1 : 0;
}
