/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARQDC_JIT_COMPILE_H
#define ARQDC_JIT_COMPILE_H

// The parts of compiling a block that don't depend on the host CPU: what instructions cost, whether T
// is live, and which loops wait on memory. Each backend includes this after its struct Compiler,
// which has the fields these use (dc, jit, block, insts, count, careful, idleLoads, idleLoadCount,
// liveAfter, checkpoint, pending).
//
// An SH-4 instruction takes its clocks as it starts (the interpreter adds them before it runs it), and
// events come only between instructions: the machine's after one, the CPU's modules' before the
// next. So a check before an instruction has to cover the instructions up to the next one whose
// effects the compiler can't see (isDynamic), not that one: it starts before the event or the check
// would have left.

// T, the one flag compiled code keeps (arqGBA keeps NZCV).
enum {
	F_T = 1,
	F_ALL = 1,
};

// A term not known when compiling.
enum {
	NONE = INT32_MIN / 4,
};

// Whether this is the last instruction a block can hold before its slot, if it has one.
static bool isTerminator(const struct Inst* in) {
	return in->kind == I_BRANCH || in->kind == I_STEP || in->kind == I_SYSTEM;
}

#ifndef JIT_MEM_STATIC
#define JIT_MEM_STATIC(c, in) false
#endif

#ifndef JIT_FPU_STATIC
#define JIT_FPU_STATIC(c, in) false
#endif

// An instruction jitDecode() gives a backend that has no code for it, which would do nothing: the tests' builds
// stop there.
static void noCode(const struct Inst* in) {
#ifdef ARQ_DC_JIT_CHECK
	fprintf(stderr, "recompiler: no code for %04X\n", in->opcode);
	abort();
#else
	(void) in;
#endif
}

// Instructions whose effects the compiler can't see: compiled code checks for events after them.
static bool isDynamic(struct Compiler* c, const struct Inst* in) {
	switch (in->kind) {
	case I_ALU:
		return false;
	case I_MEM:
		// (unless the backend's access checks for events itself when it goes out of line, as only an
		// access that isn't to RAM can change them)
		if (in->id == SH4_OP_MOVWPC || in->id == SH4_OP_MOVLPC) {
			return !jitPlainRead(c->dc, in->target, in->size, NULL);
		}
		return !JIT_MEM_STATIC(c, in);
	case I_FPU:
		// an access, a store queue sent, or the arithmetic (which can take extra clocks or trap), unless
		// the backend's own ways out of line check after them
		if (JIT_FPU_STATIC(c, in)) {
			return false;
		}
		return (in->size && !JIT_MEM_STATIC(c, in)) || in->id == SH4_OP_PREF || dcJitFpuHelper(in->id);
	default:
		return true;
	}
}

// Cycles are counted up while compiling and added to the counter in one go; pending is what has
// been counted since the last add. (arqGBA's other terms are its prefetch buffer's, which the SH-4
// has no part like.)
static void resetPending(struct Compiler* c) {
	c->pending = 0;
}

static bool pendingScalar(const struct Compiler* c) {
	(void) c;
	return true;
}

static void pendAdd(struct Compiler* c, int cycles) {
	c->pending += cycles;
}

// Returns what a check before instruction index covers: the instructions before the next one
// isDynamic says compiled code checks after.
static int ahead(struct Compiler* c, int index) {
	int cycles = 0;
	for (int j = index; j < c->count; ++j) {
		const struct Inst* in = &c->insts[j];
		if (isDynamic(c, in)) {
			break;
		}
		cycles += in->clocks;
	}
	return cycles;
}

// What a careful copy's check before an instruction covers: the instruction starts before the next
// event, and events are due at a boundary or not at all.
static int ownCost(struct Compiler* c, int index) {
	(void) c, (void) index;
	return 0;
}

// The flags an instruction reads. Those the exact CPU runs, and those that leave, read them all.
static uint8_t flagReads(const struct Inst* in) {
	switch (in->kind) {
	case I_ALU:
		switch (in->id) {
		case SH4_OP_ADDC:
		case SH4_OP_SUBC:
		case SH4_OP_NEGC:
		case SH4_OP_MOVT:
		case SH4_OP_ROTCL:
		case SH4_OP_ROTCR:
		case SH4_OP_STCSR:
		case SH4_OP_DIV1:
			return F_T;
		default:
			return 0;
		}
	case I_MEM:
		return 0;
	default:
		return F_ALL;
	}
}

// The flags it is sure to write.
static uint8_t flagWrites(const struct Inst* in) {
	if (in->kind != I_ALU) {
		return 0;
	}
	switch (in->id) {
	case SH4_OP_CLRT:
	case SH4_OP_SETT:
	case SH4_OP_ADDC:
	case SH4_OP_ADDV:
	case SH4_OP_SUBC:
	case SH4_OP_SUBV:
	case SH4_OP_NEGC:
	case SH4_OP_CMPIM:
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
	case SH4_OP_DT:
	case SH4_OP_TST:
	case SH4_OP_TSTI:
	case SH4_OP_ROTL:
	case SH4_OP_ROTR:
	case SH4_OP_ROTCL:
	case SH4_OP_ROTCR:
	case SH4_OP_SHAL:
	case SH4_OP_SHAR:
	case SH4_OP_SHLL:
	case SH4_OP_SHLR:
		return F_T;
	default:
		return 0;
	}
}

// A pass over the block before emitting: works out whether T is live after each instruction, so it is
// only computed when it is, and where the state has to be complete. A delay slot is never a
// checkpoint: its branch and it are one step for the exact CPU.
static void analyze(struct Compiler* c) {
	for (int i = 0; i < c->count; ++i) {
		c->checkpoint[i] = !c->insts[i].slot && (c->careful || i == 0 || isDynamic(c, &c->insts[i - 1]));
	}
	uint8_t live = F_ALL;
	for (int i = c->count - 1; i >= 0; --i) {
		c->liveAfter[i] = live;
		const struct Inst* in = &c->insts[i];
		live = flagReads(in) | (live & ~flagWrites(in));
		if (c->checkpoint[i]) {
			live = F_ALL;
		}
	}
}

// A division's steps from instruction index: ROTCL Rlo then DIV1 Rd,Rhi, again and again (three
// registers), as compilers unroll 32-bit division after DIV0U. Returns how many pairs, 0 for fewer
// than DIV_RUN_LEAST; a run that goes on into the next block is taken in parts.
enum { DIV_RUN_LEAST = 4 };

static int divRun(const struct Compiler* c, int index) {
	if (c->careful) {
		return 0;
	}
	const struct Inst* first = &c->insts[index];
	int lo = first->n, pairs = 0;
	if (index + 1 >= c->count) {
		return 0;
	}
	int hi = c->insts[index + 1].n, d = c->insts[index + 1].m;
	if (lo == hi || d == lo || d == hi) {
		return 0;
	}
	for (int i = index; i + 1 < c->count; i += 2) {
		const struct Inst* r = &c->insts[i];
		const struct Inst* v = &c->insts[i + 1];
		if (r->id != SH4_OP_ROTCL || r->kind != I_ALU || r->slot || r->n != lo || v->id != SH4_OP_DIV1 || v->kind != I_ALU
			|| v->slot || v->n != hi || v->m != d || (i > index && c->checkpoint[i]) || c->checkpoint[i + 1]) {
			break;
		}
		++pairs;
	}
	return pairs >= DIV_RUN_LEAST ? pairs : 0;
}

// Returns the kind of memory routine an instruction needs.
static int memKind(const struct Inst* in) {
	if (!in->load) {
		return in->size == 4 ? MEM_STORE32 : in->size == 2 ? MEM_STORE16 : MEM_STORE8;
	}
	return in->size == 4 ? MEM_LOAD32 : in->size == 2 ? MEM_LOADS16 : MEM_LOADS8;
}

// Returns the shared routine for a kind of access. Code compiled for user mode has its own set, which
// leave every access to the exact CPU's checks (but those through the MMU's pages, with MMUCR.AT set),
// and code compiled with MMUCR.AT set its own.
static uint8_t* memRoutine(const struct Compiler* c, int kind) {
	if (c->block->user) {
		return c->mmu && c->jit->mmuUserMemRoutines[kind] ? c->jit->mmuUserMemRoutines[kind] : c->jit->userMemRoutines[kind];
	}
	return c->mmu ? c->jit->mmuMemRoutines[kind] : c->jit->memRoutines[kind];
}

// Whether memory is reached through the fast map: privileged code's, and with MMUCR.AT set only that of
// code which isn't itself in a page the MMU translates (its data mostly is too, and every access to it
// would fault once to find that out).
static bool usesFast(const struct Compiler* c) {
	if (c->block->user) {
		return false;
	}
	return c->mmu ? c->jit->fastMmu && !c->block->mapped : c->jit->fast != NULL;
}

// The registers an instruction compiled inline reads and writes, as a mask of R0-R15 (bit 16: GBR).
// Returns false for one a waiting loop can't hold.
static bool idleRegs(const struct Inst* in, uint32_t* reads, uint32_t* writes) {
	uint32_t n = 1u << in->n;
	uint32_t m = 1u << in->m;
	*reads = 0;
	*writes = 0;
	switch (in->id) {
	case SH4_OP_MOVI:
		*writes = n;
		return true;
	case SH4_OP_MOV:
	case SH4_OP_EXTSB:
	case SH4_OP_EXTSW:
	case SH4_OP_EXTUB:
	case SH4_OP_EXTUW:
	case SH4_OP_NOT:
	case SH4_OP_NEG:
	case SH4_OP_SWAPB:
	case SH4_OP_SWAPW:
		*reads = m;
		*writes = n;
		return true;
	case SH4_OP_ADDI:
	case SH4_OP_SHLL2:
	case SH4_OP_SHLR2:
	case SH4_OP_SHLL8:
	case SH4_OP_SHLR8:
	case SH4_OP_SHLL16:
	case SH4_OP_SHLR16:
	case SH4_OP_SHAL:
	case SH4_OP_SHAR:
	case SH4_OP_SHLL:
	case SH4_OP_SHLR:
	case SH4_OP_DT:
		*reads = n;
		*writes = n;
		return true;
	case SH4_OP_ADD:
	case SH4_OP_SUB:
	case SH4_OP_AND:
	case SH4_OP_OR:
	case SH4_OP_XOR:
		*reads = n | m;
		*writes = n;
		return true;
	case SH4_OP_ANDI:
	case SH4_OP_ORI:
	case SH4_OP_XORI:
		*reads = 1;
		*writes = 1;
		return true;
	case SH4_OP_CMPEQ:
	case SH4_OP_CMPHS:
	case SH4_OP_CMPGE:
	case SH4_OP_CMPHI:
	case SH4_OP_CMPGT:
	case SH4_OP_TST:
		*reads = n | m;
		return true;
	case SH4_OP_CMPPZ:
	case SH4_OP_CMPPL:
		*reads = n;
		return true;
	case SH4_OP_CMPIM:
	case SH4_OP_TSTI:
		*reads = 1;
		return true;
	case SH4_OP_NOP:
	case SH4_OP_CLRT:
	case SH4_OP_SETT:
		return true;
	// Loads that leave their base alone
	case SH4_OP_MOVBL:
	case SH4_OP_MOVWL:
	case SH4_OP_MOVLL:
		*reads = m;
		*writes = n;
		return true;
	case SH4_OP_MOVBL4:
	case SH4_OP_MOVWL4:
		*reads = m;
		*writes = 1;
		return true;
	case SH4_OP_MOVLL4:
		*reads = m;
		*writes = n;
		return true;
	case SH4_OP_MOVBL0:
	case SH4_OP_MOVWL0:
	case SH4_OP_MOVLL0:
		*reads = m | 1;
		*writes = n;
		return true;
	case SH4_OP_MOVBLG:
	case SH4_OP_MOVWLG:
	case SH4_OP_MOVLLG:
		*reads = 1u << 16;
		*writes = 1;
		return true;
	case SH4_OP_MOVWPC:
	case SH4_OP_MOVLPC:
		*writes = n;
		return true;
	default:
		return false;
	}
}

// A load's base register (16 for GBR) and displacement, for one a waiting loop holds.
static void loadBase(const struct Inst* in, int* base, int32_t* offset) {
	switch (in->id) {
	case SH4_OP_MOVBLG:
	case SH4_OP_MOVWLG:
	case SH4_OP_MOVLLG:
		*base = 16;
		*offset = in->imm;
		return;
	case SH4_OP_MOVBL4:
	case SH4_OP_MOVWL4:
	case SH4_OP_MOVLL4:
		*base = in->m;
		*offset = in->imm;
		return;
	default:
		*base = in->m;
		*offset = 0;
		return;
	}
}

// Whether there is a lone branch at address back to start, with nothing in its slot, in memory that
// only code changes.
static bool branchesBack(struct Compiler* c, uint32_t address, uint32_t start) {
	if (codeKindOf(c->dc, address) == CODE_NONE) {
		return false;
	}
	struct Inst in;
	struct Inst slot;
	jitDecode(c->dc, &in, address, dcJitFetch(c->dc, address), c->block->user, false);
	jitDecode(c->dc, &slot, address + 2, dcJitFetch(c->dc, address + 2), c->block->user, true);
	return in.id == SH4_OP_BRA && in.target == start && slot.id == SH4_OP_NOP;
}

// Finds a loop waiting on memory: it goes from the block's start round to it again, through its
// branch to the start or to a lone branch back there. It stores nothing, loads only from fixed
// addresses (RAM, the boot ROM, or through a register it never changes), and each register and T it
// reads is either set first that time round or never set. Each time round then goes like the one
// before, as long as no event comes. Returns where the way back leaves the block, or 0.
static uint32_t idleExit(struct Compiler* c) {
	int b = c->count - 1;
	if (b > 0 && c->insts[b].slot) {
		--b;
	}
	const struct Inst* last = &c->insts[b];
	uint32_t start = c->insts[0].address;
	if (c->careful || last->kind != I_BRANCH) {
		return 0;
	}
	bool conditional;
	switch (last->id) {
	case SH4_OP_BT:
	case SH4_OP_BF:
	case SH4_OP_BTS:
	case SH4_OP_BFS:
		conditional = true;
		break;
	case SH4_OP_BRA:
		conditional = false;
		break;
	default:
		return 0;
	}
	uint32_t after = last->address + (last->delayed ? 4 : 2);
	uint32_t exit;
	if (last->target == start || branchesBack(c, last->target, start)) {
		exit = last->target;
	} else if (conditional && branchesBack(c, after, start)) {
		exit = after;
	} else {
		return 0;
	}
	uint32_t written = 0;
	bool tWritten = false;
	for (int i = 0; i < c->count; ++i) {
		uint32_t reads, writes;
		if (i == b) {
			continue;
		}
		if (!idleRegs(&c->insts[i], &reads, &writes)) {
			return 0;
		}
		written |= writes;
		tWritten |= flagWrites(&c->insts[i]) != 0;
	}
	uint32_t set = 0;
	uint32_t known = 0;
	uint32_t value[17];
	bool tSet = false;
	for (int i = 0; i < c->count; ++i) {
		const struct Inst* in = &c->insts[i];
		if (i == b) {
			// The branch reads T.
			if (conditional && tWritten && !tSet) {
				return 0;
			}
			continue;
		}
		uint32_t reads, writes;
		idleRegs(in, &reads, &writes);
		if ((flagReads(in) & F_T) && tWritten && !tSet) {
			return 0;
		}
		if (reads & written & ~set) {
			return 0;
		}
		bool isKnown = false;
		uint32_t result = 0;
		if (in->kind == I_MEM) {
			if (in->id == SH4_OP_MOVWPC || in->id == SH4_OP_MOVLPC) {
				if (!jitPlainRead(c->dc, in->target, in->size, NULL)) {
					return 0;
				}
			} else {
				int base;
				int32_t offset;
				loadBase(in, &base, &offset);
				bool indexed = in->id == SH4_OP_MOVBL0 || in->id == SH4_OP_MOVWL0 || in->id == SH4_OP_MOVLL0;
				if (indexed) {
					if (!(known & 1)) {
						return 0;
					}
					offset += (int32_t) value[0];
				}
				if ((known >> base) & 1) {
					uint32_t address = value[base] + (uint32_t) offset;
					if (!jitPlainRead(c->dc, address, in->size, NULL)) {
						return 0;
					}
				} else if (!((written >> base) & 1) && c->idleLoadCount < 4) {
					c->idleLoads[c->idleLoadCount].base = (uint8_t) base;
					c->idleLoads[c->idleLoadCount++].offset = offset;
				} else {
					return 0;
				}
			}
		} else {
			switch (in->id) {
			case SH4_OP_MOVI:
				isKnown = true;
				result = (uint32_t) in->imm;
				break;
			case SH4_OP_MOV:
				isKnown = (known >> in->m) & 1;
				result = value[in->m];
				break;
			case SH4_OP_ADDI:
				isKnown = (known >> in->n) & 1;
				result = value[in->n] + (uint32_t) in->imm;
				break;
			default:
				break;
			}
		}
		known &= ~writes;
		set |= writes;
		if (isKnown) {
			for (int r = 0; r < 16; ++r) {
				if ((writes >> r) & 1) {
					known |= 1u << r;
					value[r] = result;
				}
			}
		}
		tSet |= flagWrites(in) != 0;
	}
	return exit;
}

#endif
