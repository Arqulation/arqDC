/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The AICA (aica.h): its registers, its timers and interrupts, its ARM7DI and its real-time clock, and
// its sound (sound.inc). The machine includes this file with
//   AICA_NOW(A)            the machine's clock now
//   AICA_HZ                its clocks in a second
//   AICA_SCHEDULE(A)       A->nextEvent changed: the machine calls aicaEvents() at that clock
//   AICA_MAIN_INT(A, on)   the AICA's interrupt to the main CPU, on or off (Holly's SB_ISTEXT bit 1)
//   AICA_CDDA(A, clock, lr) the drive's CD-DA at that clock of the machine's: left and right, 16 bits
//   AICA_MIDI_OUT(A, byte) a byte written to the MIDI output (MOBUF), for what's on its other end
//                          (optional: without it, nothing is)
// and optionally, for running the ARM from blocks (armjit.inc, while the recompiler is on):
//   AICA_ARM_RUN(A, stop)  runs the ARM from its next instruction while it is before stop, as many
//                          as the steps would; false to step it instead
//   AICA_ARM_JUMPED(A)     the ARM's PC written and its pipeline refilled
//   AICA_RAM_WRITTEN(A, at, size) the sound RAM about to be written at offset at
//   AICA_ARM_REG_STORED(A) the ARM wrote a register (its interrupt may come next)
// and for running it on a thread of its own (aica-thread.inc):
//   AICA_SYNC(A)           waits for what the thread was given, before the machine's side goes on
//   AICA_POST(A, until)    gives the thread the ARM's clock to reach: the samples until the next event,
//                          or 0 when it can't have it
// defined, and calls aicaReset() at power-on, aicaEvents() when its clock reaches A->nextEvent, and the
// main CPU's functions at the end for H'00700000-H'00707FFF, the sound RAM and H'00710000-H'0071000B
// (the CPU reaches them over the G2 bus).
//
// The sound side runs behind the machine and catches up whenever the main CPU reaches the AICA, and
// every AICA_SLICE samples at least: the ARM's instructions one at a time, and at each sample's end the
// timers and the sound's sample, taken by the frontend with aicaTakeSamples(). The ARM is Arqulators' ARM core (arqulators/cpu/arm), which is the ARM7TDMI: the ARM7DI has
// neither Thumb nor the ARMv4 instructions, which its code doesn't use (docs/OPEN.md 17).

// The ARM's clock, in a second and in a sample (44.1 kHz): docs/OPEN.md 17
#define AICA_ARM_HZ 2822400u
#define AICA_SAMPLE_CLOCKS 64u
// The samples the sound side goes at most without catching up with the machine
#define AICA_SLICE 16u

#ifndef AICA_ARM_JUMPED
#define AICA_ARM_JUMPED(A) ((void) 0)
#endif
#ifndef AICA_RAM_WRITTEN
#define AICA_RAM_WRITTEN(A, at, size) ((void) 0)
#endif
#ifndef AICA_ARM_REG_STORED
#define AICA_ARM_REG_STORED(A) ((void) 0)
#endif
#ifndef AICA_ARM_RUN
#define AICA_ARM_RUN(A, stop) false
#endif
// The DSP left out (dcSetSoundEffects())
#ifndef AICA_NO_EFFECTS
#define AICA_NO_EFFECTS(A) false
#endif
// The DSP's steps for a sample run elsewhere (true), and MPRO decoded again
#ifndef AICA_DSP_RUN
#define AICA_DSP_RUN(A, ringMask, base) false
#endif
#ifndef AICA_DSP_DECODED
#define AICA_DSP_DECODED(A) ((void) 0)
#endif
#ifndef AICA_SYNC
#define AICA_SYNC(A) ((void) 0)
#endif
#ifndef AICA_POST
#define AICA_POST(A, until) 0u
#endif
#ifndef AICA_MIDI_OUT
#define AICA_MIDI_OUT(A, byte) ((void) (A), (void) (byte))
#endif

// The registers this code knows of, by offset (the manual's names)
enum {
	AICA_MIDI = 0x2808,   // the MIDI ports: the input's byte (MIBUF), bit 8 MIEMP (its FIFO empty), 10 MIFUL,
	                      // 11 MOEMP (the output's FIFO empty); the output's byte at H'280C (MOBUF)
	AICA_MOBUF = 0x280C,
	AICA_TIMER = 0x2890,  // timers A, B and C, a word each: TxCTL in bits 8-10, the count in bits 0-7
	AICA_SCIEB = 0x289C,  // the ARM's (the SCPU's) interrupts: enabled, pending, reset by a 1
	AICA_SCIPD = 0x28A0,
	AICA_SCIRE = 0x28A4,
	AICA_SCILV0 = 0x28A8,  // each source's level, a bit of it in each (sources 7-10 share bit 7)
	AICA_SCILV1 = 0x28AC,
	AICA_SCILV2 = 0x28B0,
	AICA_MCIEB = 0x28B4,  // the main CPU's (the MCPU's): enabled, pending, reset by a 1
	AICA_MCIPD = 0x28B8,
	AICA_MCIRE = 0x28BC,
	AICA_ARMRST = 0x2C00,  // bit 0: the ARM held in reset (docs/OPEN.md 17); bits 8-9: KallistiOS's cable
	AICA_L = 0x2D00,       // the ARM's: the level of the interrupt it is given
	AICA_M = 0x2D04,       // the ARM's: bit 0 ends the interrupt, bit 8 (RP) the main CPU's RAM read only
};

// The interrupt sources, by their bit in SCIPD and MCIPD: 0 the INTON pin, 3 MIDI in, 4 the DMA's end,
// 5 the other CPU's (set by writing a 1), 6-8 the timers, 9 MIDI out, 10 every sample.
enum { AICA_INT_CPU = 1 << 5, AICA_INT_TIMER_A = 1 << 6, AICA_INT_SAMPLE = 1 << 10, AICA_INT_ALL = 0x7FF };

static inline uint32_t aicaReg(const struct AICA* A, uint32_t r) {
	uint32_t v;
	memcpy(&v, &A->regs[r], 4);
	return v;
}

static inline void aicaSetReg(struct AICA* A, uint32_t r, uint32_t v) {
	memcpy(&A->regs[r], &v, 4);
}

#include "sound.inc"

// ---- Interrupts

// The level a source interrupts the ARM at: its bit in SCILV0, SCILV1 and SCILV2
static unsigned aicaLevelOf(const struct AICA* A, unsigned source) {
	unsigned b = source < 7 ? source : 7;
	return ((aicaReg(A, AICA_SCILV0) >> b) & 1) | ((aicaReg(A, AICA_SCILV1) >> b) & 1) << 1 | ((aicaReg(A, AICA_SCILV2) >> b) & 1) << 2;
}

// After a change: with no interrupt under way, the ARM is given the highest level of those pending and
// enabled, on its FIQ (a level of 0 interrupts nothing), until it writes M; the main CPU's line is on
// while any of its own are pending and enabled. docs/OPEN.md 17.
static void aicaInterrupts(struct AICA* A) {
	if (!A->level) {
		uint32_t pending = aicaReg(A, AICA_SCIPD) & aicaReg(A, AICA_SCIEB) & AICA_INT_ALL;
		for (unsigned source = 0; pending; ++source, pending >>= 1) {
			if (pending & 1) {
				unsigned level = aicaLevelOf(A, source);
				A->level = level > A->level ? (uint8_t) level : A->level;
			}
		}
	}
	AICA_MAIN_INT(A, (aicaReg(A, AICA_MCIPD) & aicaReg(A, AICA_MCIEB) & AICA_INT_ALL) != 0);
}

// Sources pending for both CPUs
static void aicaRaise(struct AICA* A, uint32_t sources) {
	aicaSetReg(A, AICA_SCIPD, aicaReg(A, AICA_SCIPD) | sources);
	aicaSetReg(A, AICA_MCIPD, aicaReg(A, AICA_MCIPD) | sources);
	aicaInterrupts(A);
}

static inline uint64_t aicaClockOf(const struct AICA* A, uint64_t a);

// A sample's end: the sound's sample made; each timer counts it toward its step (one every 2 ^ TxCTL
// samples), and one going from H'FF to 0 raises its interrupt; so does the sample itself.
static void aicaSample(struct AICA* A) {
	++A->samples;
	aicaSound(A, aicaClockOf(A, A->samples * AICA_SAMPLE_CLOCKS));
	uint32_t sources = AICA_INT_SAMPLE;
	for (unsigned t = 0; t < 3; ++t) {
		uint32_t r = AICA_TIMER + 4 * t, v = aicaReg(A, r);
		if (++A->timerSteps[t] >> ((v >> 8) & 7)) {
			A->timerSteps[t] = 0;
			v = (v & ~0xFFu) | ((v + 1) & 0xFF);
			aicaSetReg(A, r, v);
			if (!(v & 0xFF)) {
				sources |= AICA_INT_TIMER_A << t;
			}
		}
	}
	aicaRaise(A, sources);
}

// ---- The registers, from either side

static void aicaArmReset(struct AICA* A);

// A register's word as it reads: what was written, but for those that read otherwise
static uint32_t aicaRegWord(struct AICA* A, uint32_t r, bool arm) {
	switch (r) {
	case AICA_MIDI:
		// (the output's sent at once: its FIFO stays empty)
		if (!A->midi) {
			return aicaReg(A, r) | 0x800;  // nothing on it: what was written, the output's FIFO empty
		}
		return A->midiInCount ? A->midiIn[A->midiInAt] | 0x400 | 0x800 : 0x100 | 0x800;
	case AICA_STATUS:
	case AICA_POSITION: return aicaMonitor(A, r);
	case AICA_L: return arm ? A->level : 0;
	case AICA_M: return 0;
	}
	if (r >= AICA_TEMP && r < AICA_DSP_END) {
		return aicaDspRead(A, r);
	}
	return aicaReg(A, r);
}

// A byte for MIDI in: kept until it's read (the FIFO full, it's lost), MIDI in's interrupt raised
static void aicaMidiIn(struct AICA* A, uint8_t byte) {
	if (A->midiInCount < AICA_MIDI_IN) {
		A->midiIn[(A->midiInAt + A->midiInCount++) % AICA_MIDI_IN] = byte;
	}
	aicaRaise(A, 1u << 3);
}

// After a read at offset a: reading MIBUF takes its byte
static inline void aicaMidiRead(struct AICA* A, uint32_t a) {
	if ((a & (AICA_REGS_SIZE - 1)) == AICA_MIDI && A->midiInCount) {
		A->midiInAt = (uint8_t) ((A->midiInAt + 1) % AICA_MIDI_IN);
		--A->midiInCount;
	}
}

// A write of size bytes at offset a, from the ARM or the main CPU: the bytes land in their place in the
// register's word.
static void aicaRegStore(struct AICA* A, uint32_t a, unsigned size, uint32_t v, bool arm) {
	uint32_t r = a & (AICA_REGS_SIZE - 4), shift = (a & 3) * 8;
	uint32_t mask = (size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu) << shift;
	uint32_t bits = (v << shift) & mask, old = aicaReg(A, r), word = (old & ~mask) | bits;
	if (A->regTrace) {
		A->regTrace(A->regTraceUser, a, size, v, arm);
	}
	if (r < AICA_EFFECT) {
		// a slot's: KYONEX keys the slots and isn't kept
		if ((r & 0x7F) == AICA_SLOT_PLAY) {
			aicaSetReg(A, r, word & ~0x8000u);
			if (bits & 0x8000) {
				aicaKeys(A);
			}
			return;
		}
	} else if (r >= AICA_MPRO && r < AICA_TEMP) {
		A->dsp.changed = true;
	} else if (r >= AICA_TEMP && r < AICA_DSP_END) {
		aicaDspWrite(A, r, word >> shift & 0xFFFF);
		return;
	}
	switch (r) {
	case AICA_SCIPD:
	case AICA_MCIPD:
		// only the other CPU's interrupt is raised by writing it, and only raised
		aicaSetReg(A, r, old | (bits & AICA_INT_CPU));
		aicaInterrupts(A);
		return;
	case AICA_SCIRE:
		aicaSetReg(A, AICA_SCIPD, aicaReg(A, AICA_SCIPD) & ~bits);
		aicaInterrupts(A);
		return;
	case AICA_MCIRE:
		aicaSetReg(A, AICA_MCIPD, aicaReg(A, AICA_MCIPD) & ~bits);
		aicaInterrupts(A);
		return;
	case AICA_SCIEB:
	case AICA_SCILV0:
	case AICA_SCILV1:
	case AICA_SCILV2:
	case AICA_MCIEB:
		aicaSetReg(A, r, word);
		aicaInterrupts(A);
		return;
	case AICA_TIMER:
	case AICA_TIMER + 4:
	case AICA_TIMER + 8:
		// a new count starts its period afresh (docs/OPEN.md 17)
		aicaSetReg(A, r, word);
		A->timerSteps[(r - AICA_TIMER) / 4] = 0;
		return;
	case AICA_ARMRST:
		if (arm) {
			return;  // the main CPU's only
		}
		aicaSetReg(A, r, word);
		if ((old & 1) && !(word & 1)) {
			aicaArmReset(A);
		}
		return;
	case AICA_MOBUF:
		aicaSetReg(A, r, word);
		if (A->midi && (mask & 0xFF)) {
			AICA_MIDI_OUT(A, (uint8_t) bits);
		}
		return;
	case AICA_L: return;
	case AICA_M:
		if (!arm) {
			return;  // the ARM's only
		}
		if (mask & 0x100) {
			A->readOnly = bits & 0x100;
		}
		if (bits & 1) {
			A->level = 0;
			aicaInterrupts(A);
		}
		return;
	}
	aicaSetReg(A, r, word);
}

// ---- The ARM7DI

// Its bus: the sound RAM at 0 (2 MB, or the arcade boards' 8, repeated to H'7FFFFF) and the registers at H'800000, as the main
// CPU sees them at H'00800000 and H'00700000.
static uint32_t aicaArmLoad(struct AICA* A, uint32_t a, unsigned size) {
	a &= ~(size - 1);
	if (a < 0x00800000) {
		// (each size its own copy, which the compiler makes one load)
		const uint8_t* p = &A->ram[a & A->ramMask];
		if (size == 4) {
			uint32_t v;
			memcpy(&v, p, 4);
			return v;
		}
		if (size == 2) {
			uint16_t v;
			memcpy(&v, p, 2);
			return v;
		}
		return *p;
	}
	if (a < 0x00800000 + AICA_REGS_SIZE) {
		uint32_t v = aicaRegWord(A, a & (AICA_REGS_SIZE - 4), true) >> ((a & 3) * 8);
		aicaMidiRead(A, a);
		return size == 4 ? v : v & (size == 2 ? 0xFFFFu : 0xFFu);
	}
	++A->armStrays;
	A->armStrayAddress = a;
	// (the arcade boards' read high: their sound programs scan past the registers for the end of a
	// table, as MAME has it)
	return A->ramMask > (2u << 20) - 1 ? (size == 4 ? ~0u : size == 2 ? 0xFFFFu : 0xFFu) : 0;
}

static void aicaArmStore(struct AICA* A, uint32_t a, uint32_t v, unsigned size) {
	a &= ~(size - 1);
	if (a < 0x00800000) {
		uint8_t* p = &A->ram[a & A->ramMask];
		AICA_RAM_WRITTEN(A, a & A->ramMask, size);
		if (size == 4) {
			memcpy(p, &v, 4);
		} else if (size == 2) {
			uint16_t h = (uint16_t) v;
			memcpy(p, &h, 2);
		} else {
			*p = (uint8_t) v;
		}
	} else if (a < 0x00800000 + AICA_REGS_SIZE) {
		aicaRegStore(A, a & (AICA_REGS_SIZE - 1), size, v, true);
		AICA_ARM_REG_STORED(A);
	} else {
		++A->armStrays;
		A->armStrayAddress = a;
	}
}

// Each access and internal cycle takes one of the ARM's clocks. A word read from an address not a
// multiple of 4 comes rotated, as on the ARM7TDMI.
static uint32_t aicaArmRead(struct AICA* A, uint32_t a, unsigned size, bool seq) {
	++A->armClock;
	uint32_t v = aicaArmLoad(A, a, size);
	if (size == 4 && (a & 3)) {
		unsigned rotate = (a & 3) * 8;
		v = v >> rotate | v << (32 - rotate);
	} else if (size == 2 && (a & 1)) {
		v = v >> 8 | v << 24;
	}
	return v;
}

static void aicaArmWrite(struct AICA* A, uint32_t a, uint32_t v, unsigned size, bool seq) {
	++A->armClock;
	aicaArmStore(A, a, v, size);
}

static uint32_t aicaArmFetch(struct AICA* A, uint32_t a, bool thumb) {
	++A->armClock;
	A->arm.fetchSeq = true;
	return aicaArmLoad(A, a, thumb ? 2 : 4);
}

#define ARM(name) aicaArm_##name
#define ARM_CTX struct AICA*
#define ARM_CPU_TYPE struct AicaArm
#define ARM_CPU(A) (&(A)->arm)
#define ARM_READ aicaArmRead
#define ARM_WRITE aicaArmWrite
#define ARM_FETCH aicaArmFetch
#define ARM_IDLE(A) ((void) ++(A)->armClock)
#define ARM_CODE16(A, a) aicaArmLoad(A, a, 2)
#define ARM_CODE32(A, a) aicaArmLoad(A, a, 4)
#define ARM_JUMPED(A, pc) AICA_ARM_JUMPED(A)
#define ARM_FETCH_NEEDED(A, pc, thumb) true
#define ARM_BLOCK_ADDRESS(A, a) ((a) & ~3u)
#define ARM_IRQ_LINE(A) false
#define ARM_IRQ_TAKEN(A, pc) ((void) 0)
#define ARM_STEP_HOOK(A) ((void) 0)
#define ARM_STEP_TRAP(A, pc) ((void) 0)
#define ARM_DECODED(A, a) (&(A)->armDecoded[((a) >> 2) & (AICA_DECODE_SLOTS - 1)])
#include "arm-psr.inc"
#include "arm-flags.inc"
#include "arm-decode.inc"
#include "arm-step.inc"
#include "arm-run.inc"

// ARMRST let go: the ARM starts from its reset, at 0 in supervisor mode with both interrupts off.
static void aicaArmReset(struct AICA* A) {
	struct AicaArm* cpu = &A->arm;
	memset(cpu, 0, sizeof(*cpu));
	cpu->mode = MODE_SUPERVISOR;
	cpu->cpsr = MODE_SUPERVISOR | PSR_I | PSR_F;
	aicaArm_stepReload(A);
}

// The AICA's interrupt, taken between instructions as arm-step.inc takes an IRQ (the fetch under way
// thrown away), but in FIQ mode, at H'1C, with both interrupts off.
static void aicaArmFiq(struct AICA* A) {
	struct AicaArm* cpu = &A->arm;
	unsigned width = cpu->cpsr & PSR_T ? 2 : 4;
	aicaArmFetch(A, cpu->r[15] + width, width == 2);
	aicaArm_exception(A, MODE_FIQ, 0x1C, cpu->r[15] - width + 4);
	cpu->cpsr |= PSR_F;
}

// ---- Time

// The ARM's clock at the machine's clock c, and the first of the machine's clocks at which the ARM's
// has reached a, worked so that neither overflows.
static inline uint64_t aicaArmClockAt(const struct AICA* A, uint64_t c) {
	return c / A->ratio[1] * A->ratio[0] + c % A->ratio[1] * A->ratio[0] / A->ratio[1];
}

static inline uint64_t aicaClockOf(const struct AICA* A, uint64_t a) {
	return a / A->ratio[0] * A->ratio[1] + (a % A->ratio[0] * A->ratio[1] + A->ratio[0] - 1) / A->ratio[0];
}

// The sound side runs to the ARM's clock until: the ARM (when ARMRST lets it) an instruction at a
// time, its FIQ taken first when the AICA gives it one, and each sample's end as it comes.
static void aicaRunTo(struct AICA* A, uint64_t until) {
	while (A->armClock < until) {
		uint64_t end = (A->samples + 1) * AICA_SAMPLE_CLOCKS, stop = end < until ? end : until;
		if (aicaReg(A, AICA_ARMRST) & 1) {
			A->armClock = stop;
		} else {
			while (A->armClock < stop) {
				if (A->level && !(A->arm.cpsr & PSR_F)) {
					aicaArmFiq(A);
				}
				if (!AICA_ARM_RUN(A, stop)) {
					aicaArm_stepInstruction(A);
				}
			}
		}
		while (A->armClock >= (A->samples + 1) * AICA_SAMPLE_CLOCKS) {
			aicaSample(A);
		}
	}
}

static void aicaCatchUp(struct AICA* A) {
	AICA_SYNC(A);
	aicaRunTo(A, aicaArmClockAt(A, AICA_NOW(A)));
}

static void aicaEvents(struct AICA* A) {
	uint64_t until = aicaArmClockAt(A, AICA_NOW(A));
	unsigned slice = AICA_POST(A, until);
	if (slice) {
		A->nextEvent = aicaClockOf(A, (until / AICA_SAMPLE_CLOCKS + slice) * AICA_SAMPLE_CLOCKS);
	} else {
		aicaCatchUp(A);
		A->nextEvent = aicaClockOf(A, (A->samples + AICA_SLICE) * AICA_SAMPLE_CLOCKS);
	}
	AICA_SCHEDULE(A);
}

// The clock starts at 00:00:00 on 1 January 2000 (50 years and 12 leap days after 1950) unless the
// machine sets it. The ARM is held in reset.
// The sound RAM's size (a power of 2, up to AICA_RAM_MAX), for the machine to set before its reset.
static void aicaSetRamSize(struct AICA* A, uint32_t bytes) {
	A->ramMask = bytes - 1;
}

// The ARM's decoded instructions all go, to be decoded again as they're run.
static void aicaDecodedClear(struct AICA* A) {
	for (unsigned i = 0; i < AICA_DECODE_SLOTS; ++i) {
		A->armDecoded[i].address = 1;  // matches no ARM instruction's
	}
}

static void aicaReset(struct AICA* A) {
	memset(A->regs, 0, sizeof(A->regs));
	memset(A->ram, 0, (size_t) A->ramMask + 1);
	aicaSetReg(A, AICA_ARMRST, 1);
	A->rtc = (50u * 365 + 12) * 86400;
	A->rtcSince = AICA_NOW(A);
	A->rtcWritable = false;
	A->midiInCount = A->midiInAt = 0;
	uint32_t x = AICA_ARM_HZ, y = AICA_HZ;
	while (y) {
		uint32_t z = x % y;
		x = y;
		y = z;
	}
	A->ratio[0] = AICA_ARM_HZ / x;
	A->ratio[1] = AICA_HZ / x;
	A->armClock = aicaArmClockAt(A, AICA_NOW(A));
	A->samples = A->armClock / AICA_SAMPLE_CLOCKS;
	memset(A->timerSteps, 0, sizeof(A->timerSteps));
	aicaSoundReset(A);
	A->level = 0;
	A->readOnly = false;
	A->armStrays = 0;
	A->armStrayAddress = 0;
	memset(&A->arm, 0, sizeof(A->arm));
	aicaDecodedClear(A);
	A->nextEvent = aicaClockOf(A, (A->samples + AICA_SLICE) * AICA_SAMPLE_CLOCKS);
	AICA_SCHEDULE(A);
}

// ---- The main CPU's side

// The samples made since the frontend last took them, up to max (left and right in turn); how many
static size_t aicaTakeSamples(struct AICA* A, int16_t* lr, size_t max) {
	aicaCatchUp(A);
	size_t n = A->outCount < max ? A->outCount : max;
	memcpy(lr, A->out, n * 2 * sizeof(int16_t));
	memmove(A->out, A->out[n], (A->outCount - n) * 2 * sizeof(int16_t));
	A->outCount -= (uint32_t) n;
	return n;
}

// The registers at H'00700000 (a, the offset): a word read, and a write of size bytes
static uint32_t aicaRead(struct AICA* A, uint32_t a) {
	aicaCatchUp(A);
	uint32_t v = aicaRegWord(A, a & (AICA_REGS_SIZE - 4), false);
	aicaMidiRead(A, a);
	return v;
}

static void aicaWrite(struct AICA* A, uint32_t a, unsigned size, uint32_t v) {
	aicaCatchUp(A);
	aicaRegStore(A, a & (AICA_REGS_SIZE - 1), size, v, false);
	// (its interrupts wanted: not as late as a thread's next event could be)
	uint64_t next = (A->samples + AICA_SLICE) * AICA_SAMPLE_CLOCKS;
	if ((aicaReg(A, AICA_MCIEB) & AICA_INT_ALL & ~AICA_INT_CPU) && A->nextEvent > aicaClockOf(A, next)) {
		A->nextEvent = aicaClockOf(A, next);
		AICA_SCHEDULE(A);
	}
}

// The sound RAM at H'00800000 (repeated to H'00FFFFFF): a word read, and a write of size bytes, which
// RP can forbid
static uint32_t aicaRamRead(struct AICA* A, uint32_t a) {
	aicaCatchUp(A);
	uint32_t v;
	memcpy(&v, &A->ram[a & (A->ramMask & ~3u)], 4);
	return v;
}

static void aicaRamWrite(struct AICA* A, uint32_t a, unsigned size, uint32_t v) {
	aicaCatchUp(A);
	if (!A->readOnly) {
		AICA_RAM_WRITTEN(A, a & (A->ramMask & ~(size - 1)), size);
		memcpy(&A->ram[a & (A->ramMask & ~(size - 1))], &v, size);
	}
}

// ---- The real-time clock

static uint32_t aicaRtcNow(struct AICA* A) {
	uint64_t seconds = (AICA_NOW(A) - A->rtcSince) / AICA_HZ;
	A->rtc += (uint32_t) seconds;
	A->rtcSince += seconds * AICA_HZ;
	return A->rtc;
}

// H'00710000: the upper 16 bits of the count; H'00710004: the lower 16; H'00710008: bit 0 (EN) enables
// writing the count. Writing the lower half clears the count below a second; writing the upper half
// protects the count again (the system architecture manual, 4.2.3.1).
static uint32_t aicaRtcRead(struct AICA* A, uint32_t a) {
	switch (a & 0xC) {
	case 0: return aicaRtcNow(A) >> 16;
	case 4: return aicaRtcNow(A) & 0xFFFF;
	}
	return 0;
}

static void aicaRtcWrite(struct AICA* A, uint32_t a, uint32_t v) {
	switch (a & 0xC) {
	case 0:
		if (A->rtcWritable) {
			A->rtc = (aicaRtcNow(A) & 0xFFFF) | (v & 0xFFFF) << 16;
			A->rtcWritable = false;
		}
		break;
	case 4:
		if (A->rtcWritable) {
			aicaRtcNow(A);
			A->rtc = (A->rtc & 0xFFFF0000) | (v & 0xFFFF);
			A->rtcSince = AICA_NOW(A);
		}
		break;
	case 8: A->rtcWritable = v & 1; break;
	}
}
