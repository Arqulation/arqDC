/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// aicatest: the AICA's timers, clock and interrupts against Sega's manuals, and its ARM running a sound
// driver's timer the way KallistiOS's does (sound/arm/crt0.s and aica.c): timer A every 10 samples on
// the FIQ at level 2, acknowledged through SCIRE and M. Then its sound against the manual: 16-bit PCM
// looped, the pitch's octave, ADPCM decoded by the manual's formula, a decay's time from its table,
// the key's release, the monitor, the DSP's memory format and a program sending MIXS to EFREG, and
// CD-DA through EXTS.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aica/aica.h"

static uint64_t now;
static bool mainInt;
#define AICA_NOW(A) now
#define AICA_HZ 200000000u
#define AICA_SCHEDULE(A) ((void) 0)
#define AICA_MAIN_INT(A, on) (mainInt = (on))
static int16_t cdda[2];
#define AICA_CDDA(A, clock, lr) ((void) (clock), (lr)[0] = cdda[0], (lr)[1] = cdda[1])
#include "aica/aica.inc"

static int checks, failures;

static void check(int line, const char* what, uint64_t got, uint64_t want) {
	++checks;
	if (got != want) {
		++failures;
		printf("line %d: %s: %llX, should be %llX\n", line, what, (unsigned long long) got, (unsigned long long) want);
	}
}
#define CHECK(what, got, want) check(__LINE__, what, got, want)

// The machine's clock at the end of sample n, from the AICA's power-on at 0
static uint64_t sampleEnd(uint64_t n) {
	return (n * 200000000 + 44099) / 44100;
}

static void runTo(struct AICA* A, uint64_t t) {
	now = t;
	aicaCatchUp(A);
}

// The ARM's side of the registers, as its code reaches them
static uint32_t armRead(struct AICA* A, uint32_t r) {
	return aicaArmLoad(A, 0x00800000 + r, 4);
}

static void armWrite(struct AICA* A, uint32_t r, uint32_t v) {
	aicaArmStore(A, 0x00800000 + r, v, 4);
}

static void testClock(struct AICA* A) {
	now = 0;
	aicaReset(A);
	CHECK("the ARM's clocks in a second", aicaArmClockAt(A, 200000000), 2822400);
	CHECK("the machine's clock at a sample's end", aicaClockOf(A, 64), 4536);
	CHECK("and back", aicaArmClockAt(A, 4536), 64);
	CHECK("a clock short of it", aicaArmClockAt(A, 4535), 63);
	CHECK("held in reset", aicaRead(A, AICA_ARMRST) & 1, 1);

	// The real-time clock (the system architecture manual, 4.2.3.1): written while EN is set, the
	// lower half first as the BIOS does; the upper half protects it again.
	uint32_t start = aicaRtcRead(A, 0) << 16 | aicaRtcRead(A, 4);
	aicaRtcWrite(A, 4, 0x1234);
	CHECK("the clock protected", aicaRtcRead(A, 4), start & 0xFFFF);
	aicaRtcWrite(A, 8, 1);
	aicaRtcWrite(A, 4, 0x1600);
	aicaRtcWrite(A, 0, 0x5C24);
	aicaRtcWrite(A, 0, 0x0001);
	CHECK("the clock written", aicaRtcRead(A, 0) << 16 | aicaRtcRead(A, 4), 0x5C241600);
	now += AICA_HZ * 3;
	CHECK("three seconds on", aicaRtcRead(A, 4), 0x1603);
}

static void testTimers(struct AICA* A) {
	now = 0;
	aicaReset(A);
	// timer A from H'F6, a step a sample: H'FF to 0 at the 10th sample's end
	aicaWrite(A, AICA_TIMER, 4, 0xF6);
	runTo(A, sampleEnd(9));
	CHECK("timer A after 9 samples", aicaRead(A, AICA_TIMER) & 0xFF, 0xFF);
	CHECK("no interrupt yet", aicaRead(A, AICA_SCIPD) & AICA_INT_TIMER_A, 0);
	runTo(A, sampleEnd(10));
	CHECK("timer A wrapped", aicaRead(A, AICA_TIMER) & 0xFF, 0);
	CHECK("its interrupt pending for the ARM", aicaRead(A, AICA_SCIPD) & AICA_INT_TIMER_A, AICA_INT_TIMER_A);
	CHECK("and for the main CPU", aicaRead(A, AICA_MCIPD) & AICA_INT_TIMER_A, AICA_INT_TIMER_A);
	CHECK("the main CPU's not enabled", mainInt, 0);
	aicaWrite(A, AICA_MCIEB, 4, AICA_INT_TIMER_A);
	CHECK("enabled: the main CPU's line", mainInt, 1);
	aicaWrite(A, AICA_MCIRE, 4, AICA_INT_TIMER_A);
	CHECK("MCIRE clears it", aicaRead(A, AICA_MCIPD) & AICA_INT_TIMER_A, 0);
	CHECK("and the line", mainInt, 0);
	CHECK("but not the ARM's", aicaRead(A, AICA_SCIPD) & AICA_INT_TIMER_A, AICA_INT_TIMER_A);
	// timer B a step every 8 samples (TBCTL 3), from H'FE: wraps after 16
	aicaWrite(A, AICA_TIMER + 4, 4, 3 << 8 | 0xFE);
	uint64_t from = A->samples;
	runTo(A, sampleEnd(from + 15));
	CHECK("timer B after 15 samples", aicaRead(A, AICA_TIMER + 4) & 0xFF, 0xFF);
	runTo(A, sampleEnd(from + 16));
	CHECK("timer B after 16", aicaRead(A, AICA_TIMER + 4), 3 << 8);
	CHECK("timer B's interrupt", aicaRead(A, AICA_SCIPD) & (AICA_INT_TIMER_A << 1), AICA_INT_TIMER_A << 1);
	// the one-sample interrupt
	aicaWrite(A, AICA_SCIRE, 4, AICA_INT_SAMPLE);
	CHECK("SCIRE clears the sample's", aicaRead(A, AICA_SCIPD) & AICA_INT_SAMPLE, 0);
	runTo(A, sampleEnd(A->samples + 1));
	CHECK("raised again by the next", aicaRead(A, AICA_SCIPD) & AICA_INT_SAMPLE, AICA_INT_SAMPLE);
}

static void testInterrupts(struct AICA* A) {
	now = 0;
	aicaReset(A);
	// KallistiOS's levels: timer A (source 6) at 2, from bit 6 of SCILV1
	aicaWrite(A, AICA_SCILV0, 4, 0x18);
	aicaWrite(A, AICA_SCILV1, 4, 0x50);
	aicaWrite(A, AICA_SCILV2, 4, 0x08);
	aicaWrite(A, AICA_SCIEB, 4, AICA_INT_TIMER_A);
	CHECK("nothing pending: no level", armRead(A, AICA_L), 0);
	aicaWrite(A, AICA_TIMER, 4, 0xFF);
	runTo(A, sampleEnd(1));
	CHECK("timer A at level 2", armRead(A, AICA_L), 2);
	CHECK("the main CPU doesn't read L", aicaRead(A, AICA_L), 0);
	aicaWrite(A, AICA_M, 4, 1);
	CHECK("M is the ARM's only", armRead(A, AICA_L), 2);
	armWrite(A, AICA_M, 1);
	CHECK("M with the source still pending: given again", armRead(A, AICA_L), 2);
	armWrite(A, AICA_SCIRE, AICA_INT_TIMER_A);
	CHECK("SCIRE alone leaves the level", armRead(A, AICA_L), 2);
	armWrite(A, AICA_M, 1);
	CHECK("then M ends it", armRead(A, AICA_L), 0);
	// sources 7 to 10 share SCILV's bit 7; the highest level wins
	aicaWrite(A, AICA_SCILV0, 4, 0x80);
	aicaWrite(A, AICA_SCILV2, 4, 0x80);
	aicaWrite(A, AICA_SCIEB, 4, AICA_INT_TIMER_A | AICA_INT_SAMPLE);
	runTo(A, sampleEnd(A->samples + 1));
	CHECK("the sample's interrupt at level 5", armRead(A, AICA_L), 5);
	// the main CPU raises the ARM's data interrupt (bit 5), and only that, by writing SCIPD
	armWrite(A, AICA_SCIEB, 0);
	armWrite(A, AICA_M, 1);
	armWrite(A, AICA_SCIRE, AICA_INT_ALL);
	aicaWrite(A, AICA_SCIPD, 4, 0x7FF);
	CHECK("SCIPD: only bit 5 is set by a write", aicaRead(A, AICA_SCIPD), AICA_INT_CPU);
	armWrite(A, AICA_MCIPD, AICA_INT_CPU);
	CHECK("and the ARM the main CPU's", aicaRead(A, AICA_MCIPD) & AICA_INT_CPU, AICA_INT_CPU);
	// RP: the ARM makes the sound RAM read only to the main CPU
	aicaRamWrite(A, 0x100, 4, 0x12345678);
	armWrite(A, AICA_M, 0x100);
	aicaRamWrite(A, 0x100, 4, 0xFFFFFFFF);
	CHECK("RP set: the main CPU's write ignored", aicaRamRead(A, 0x100), 0x12345678);
	armWrite(A, AICA_M, 0);
	aicaRamWrite(A, 0x100, 4, 0xFFFFFFFF);
	CHECK("RP clear: written", aicaRamRead(A, 0x100), 0xFFFFFFFF);
}

// The ARM's program: KallistiOS's timer, hand-assembled. At 0 the vectors (reset to 0x80, the others
// loop); at H'1C the FIQ handler: H'21000 counts the ticks, timer A is set to H'F6 again, SCIRE clears
// its interrupt, M ends it. At H'80: the stack, the levels, timer A, SCIEB, FIQ on, and a loop.
static const uint32_t program[] = {
	0xEA00001E,  // 00: b 0x80
	0xEAFFFFFE, 0xEAFFFFFE, 0xEAFFFFFE, 0xEAFFFFFE, 0xEAFFFFFE, 0xEAFFFFFE,  // b .
	0xE3A08A21,  // 1C: mov r8, #0x21000
	0xE5989000,  //     ldr r9, [r8]
	0xE2899001,  //     add r9, r9, #1
	0xE5889000,  //     str r9, [r8]
	0xE3A08880,  //     mov r8, #0x800000
	0xE2888C28,  //     add r8, r8, #0x2800
	0xE3A090F6,  //     mov r9, #0xF6
	0xE5889090,  //     str r9, [r8, #0x90]   timer A
	0xE3A09040,  //     mov r9, #0x40
	0xE58890A4,  //     str r9, [r8, #0xA4]   SCIRE
	0xE2888C05,  //     add r8, r8, #0x500
	0xE3A09001,  //     mov r9, #1
	0xE5889004,  //     str r9, [r8, #4]      M
	0xE25EF004,  //     subs pc, lr, #4
};
static const uint32_t start[] = {
	0xE3A0DA0B,  // 80: mov sp, #0xB000
	0xE3A00880,  //     mov r0, #0x800000
	0xE2800C28,  //     add r0, r0, #0x2800
	0xE3A01018,  //     mov r1, #0x18
	0xE58010A8,  //     str r1, [r0, #0xA8]   SCILV0
	0xE3A01050,  //     mov r1, #0x50
	0xE58010AC,  //     str r1, [r0, #0xAC]   SCILV1
	0xE3A01008,  //     mov r1, #0x08
	0xE58010B0,  //     str r1, [r0, #0xB0]   SCILV2
	0xE3A010F6,  //     mov r1, #0xF6
	0xE5801090,  //     str r1, [r0, #0x90]   timer A
	0xE3A01040,  //     mov r1, #0x40
	0xE580109C,  //     str r1, [r0, #0x9C]   SCIEB
	0xE10F1000,  //     mrs r1, cpsr
	0xE3C11040,  //     bic r1, r1, #0x40     F clear
	0xE121F001,  //     msr cpsr_c, r1
	0xEAFFFFFE,  //     b .
};

static void testArm(struct AICA* A) {
	now = 0;
	aicaReset(A);
	memcpy(A->ram, program, sizeof(program));
	memcpy(A->ram + 0x80, start, sizeof(start));
	runTo(A, 100000);
	CHECK("in reset: the ARM doesn't run", A->arm.r[15], 0);
	aicaWrite(A, AICA_ARMRST, 4, 0);
	// a second and 5 samples: timer A set during sample 22 wraps at the ends of samples 31, 41, ...
	// 44121 (4410 times), the last 5 samples before the end
	runTo(A, 100000 + 200000000 + 5 * 4536);
	uint32_t ticks;
	memcpy(&ticks, A->ram + 0x21000, 4);
	CHECK("timer A every 10 samples: 4410 ticks", ticks, 4410);
	CHECK("the ARM in its loop", A->arm.r[15] - 4, 0xC0);
	CHECK("in supervisor mode, FIQ on", A->arm.cpsr & 0xFF, MODE_SUPERVISOR | PSR_I);
	CHECK("nothing touched outside the map", A->armStrays, 0);
	CHECK("no interrupt left under way", armRead(A, AICA_L), 0);
	aicaWrite(A, AICA_ARMRST, 4, 1);
	runTo(A, 100000 + 300000000);
	memcpy(&ticks, A->ram + 0x21000, 4);
	CHECK("held in reset again: no more ticks", ticks, 4410);
}

// ---- Sound

// A slot set up to play from H'1000 (PCMS pcms, LSA to LEA, looped or not) at 0 dB in the middle, the
// filter and the envelope out of the way (instant attack, no decay, instant release); keyed on.
static void playSlot(struct AICA* A, unsigned s, unsigned pcms, unsigned lsa, unsigned lea, bool loop, unsigned pitch) {
	uint32_t base = s * 0x80;
	aicaWrite(A, base + AICA_SLOT_SA, 4, 0x1000);
	aicaWrite(A, base + AICA_SLOT_LSA, 4, lsa);
	aicaWrite(A, base + AICA_SLOT_LEA, 4, lea);
	aicaWrite(A, base + AICA_SLOT_RATES, 4, 31);           // AR 31, D1R and D2R 0
	aicaWrite(A, base + AICA_SLOT_LEVEL, 4, 15 << 10 | 31); // KRS off, DL 0, RR 31
	aicaWrite(A, base + AICA_SLOT_PITCH, 4, pitch);
	aicaWrite(A, base + AICA_SLOT_DIRECT, 4, 15 << 8);      // DISDL 0 dB, DIPAN the middle
	aicaWrite(A, base + AICA_SLOT_TL, 4, 4);                // TL 0, Q 4
	for (unsigned i = 0; i < 5; ++i) {
		aicaWrite(A, base + AICA_SLOT_FLV + 4 * i, 4, 0x1FFF);
	}
	aicaWrite(A, AICA_MASTER, 4, 15);
	aicaWrite(A, base + AICA_SLOT_PLAY, 4, 0xC000 | (loop ? 0x200 : 0) | pcms << 7);
}

static void put16(struct AICA* A, uint32_t a, int16_t v) {
	A->ram[a] = (uint8_t) v;
	A->ram[a + 1] = (uint8_t) ((uint16_t) v >> 8);
}

static void testPcm(struct AICA* A) {
	now = 0;
	aicaReset(A);
	for (unsigned i = 0; i < 8; ++i) {
		put16(A, 0x1000 + 2 * i, (int16_t) (1000 * i));
	}
	playSlot(A, 0, 0, 2, 8, true, 0);
	runTo(A, sampleEnd(12));
	int16_t out[64][2];
	size_t n = aicaTakeSamples(A, &out[0][0], 64);
	CHECK("12 samples made", n, 12);
	CHECK("the first silent (the attack begins)", (uint16_t) out[0][0], 0);
	CHECK("then the data, left", out[1][0], 1000);
	CHECK("and right", out[1][1], 1000);
	CHECK("on to LEA's sample before", out[7][0], 7000);
	CHECK("LEA is LSA's: back to it", out[8][0], 2000);
	CHECK("and on", out[9][0], 3000);
	CHECK("LP set", aicaRead(A, AICA_STATUS) >> 15 & 1, 1);
	CHECK("and cleared by the read", aicaRead(A, AICA_STATUS) >> 15 & 1, 0);
	CHECK("CA: the slot's sample", aicaRead(A, AICA_POSITION), 6);
	CHECK("SGC: decay 2 (DL 0)", aicaRead(A, AICA_STATUS) >> 13 & 3, AICA_DECAY2);
	// the release: RR 31 with KRS off is 62, 3.6 ms from 0 dB to silence (159 samples); KYONEX
	// written with the slot's KYONB clear (the rest of its register as it was)
	aicaWrite(A, AICA_SLOT_PLAY, 4, (aicaRead(A, AICA_SLOT_PLAY) & ~0x4000u) | 0x8000);
	runTo(A, sampleEnd(12 + 150));
	CHECK("releasing", aicaRead(A, AICA_STATUS) >> 13 & 3, AICA_RELEASE);
	CHECK("still sounding after 150 samples", A->slot[0].sounding, 1);
	runTo(A, sampleEnd(12 + 160));
	CHECK("silent after 160", A->slot[0].sounding, 0);
	// an octave down: half a sample a sample, the next one's half added
	now = 0;
	aicaReset(A);
	for (unsigned i = 0; i < 8; ++i) {
		put16(A, 0x1000 + 2 * i, (int16_t) (1000 * i));
	}
	playSlot(A, 1, 0, 0, 8, true, 0xF << 11);
	runTo(A, sampleEnd(4));
	n = aicaTakeSamples(A, &out[0][0], 64);
	CHECK("an octave down: halfway to the second sample", out[1][0], 500);
	CHECK("then the second", out[2][0], 1000);
	CHECK("then halfway to the third", out[3][0], 1500);
}

static void testAdpcm(struct AICA* A) {
	now = 0;
	aicaReset(A);
	// codes 7, F, 0, 0 (the lower nibble first): by the manual, from 0 and a width of 127:
	// +15/8 x 127 = 238, width x 2.398 = 304; -15/8 x 304 = -332, width 729; -332 + 729/8 = -241
	A->ram[0x1000] = 0xF7;
	A->ram[0x1001] = 0x00;
	playSlot(A, 0, 2, 0, 3, false, 0);
	runTo(A, sampleEnd(3));
	int16_t out[8][2];
	aicaTakeSamples(A, &out[0][0], 8);
	CHECK("ADPCM: the second sample", out[1][0], -332);
	CHECK("ADPCM: the third", out[2][0], -241);
	CHECK("ADPCM's width after the fourth code (0: x 0.898)", A->slot[0].adpcmStep, 587);
	runTo(A, sampleEnd(4));
	CHECK("no loop: ended at LEA", A->slot[0].sounding, 0);
}

static void testDecay(struct AICA* A) {
	now = 0;
	aicaReset(A);
	put16(A, 0x1000, 1000);
	put16(A, 0x1002, 1000);
	playSlot(A, 0, 0, 0, 1, true, 0);
	// D1R 31 (62 with KRS off: 3.6 ms, 158.8 samples for H'3FF steps) to DL 31
	aicaWrite(A, AICA_SLOT_RATES, 4, 31 << 6 | 31);
	aicaWrite(A, AICA_SLOT_LEVEL, 4, 15 << 10 | 31 << 5 | 31);
	runTo(A, sampleEnd(81));
	unsigned eg = aicaRead(A, AICA_STATUS) & 0x1FFF;
	CHECK("80 samples of decay 1: H'3FF x 80 / 158.8 steps", eg >> 3 >= 514 && eg >> 3 <= 516, 1);
	CHECK("EG's low 3 bits 0", eg & 7, 0);
	CHECK("in decay 1", aicaRead(A, AICA_STATUS) >> 13 & 3, AICA_DECAY1);
	runTo(A, sampleEnd(160));
	CHECK("past DL: decay 2", aicaRead(A, AICA_STATUS) >> 13 & 3, AICA_DECAY2);
}

static void testDsp(struct AICA* A) {
	CHECK("float: 0", aicaDspPack(0), 0x6000);
	CHECK("float: -1", aicaDspPack(-1), 0xE7FF);
	CHECK("float: -1 back", (uint32_t) aicaDspUnpack(0xE7FF), 0xFFFFFFFF);
	CHECK("float: the largest", aicaDspPack(0x7FFFFF), 0x07FF);
	CHECK("float: the largest back (its low 11 bits lost)", (uint32_t) aicaDspUnpack(0x07FF), 0x7FF800);
	CHECK("float: a small one, exact", (uint32_t) aicaDspUnpack(aicaDspPack(-1234)), (uint32_t) -1234);
	CHECK("float: a mid one", (uint32_t) aicaDspUnpack(aicaDspPack(0x123456)), 0x123400);

	now = 0;
	aicaReset(A);
	for (unsigned i = 0; i < 2; ++i) {
		put16(A, 0x1000 + 2 * i, 1000);
	}
	playSlot(A, 0, 0, 0, 1, true, 0);
	aicaWrite(A, AICA_SLOT_DIRECT, 4, 0);       // nothing direct
	aicaWrite(A, AICA_SLOT_SEND, 4, 15 << 4);   // IMXL 0 dB, to MIXS 0
	// step 0: INPUTS from MIXS 0 times COEF 0 (0.5), nothing added; step 1: that to EFREG 0
	aicaWrite(A, AICA_COEF, 4, 2048 << 3);
	aicaWrite(A, AICA_MPRO + 4, 4, 1u << 15 | 1u << 13 | 0x20u << 7);
	aicaWrite(A, AICA_MPRO + 8, 4, 1u << 1);
	aicaWrite(A, AICA_MPRO + 16 + 8, 4, 1u << 12);
	aicaWrite(A, AICA_EFFECT, 4, 15 << 8);      // EFREG 0 at 0 dB, the middle
	runTo(A, sampleEnd(4));
	int16_t out[8][2];
	aicaTakeSamples(A, &out[0][0], 8);
	CHECK("the DSP's two steps", A->dsp.steps, 2);
	CHECK("MIXS: the slot's 1000 at 20 bits", A->dsp.mixs[0], 16000);
	CHECK("the sample before: nothing yet", (uint16_t) out[1][0], 0);
	CHECK("half the slot through EFREG", out[2][0], 500);
	CHECK("EFREG read", aicaRead(A, AICA_EFREG), 500);

	// CD-DA through EXTS: the left to the left (EFPAN H'1F), the right to the right (H'0F)
	now = 0;
	aicaReset(A);
	cdda[0] = 1000;
	cdda[1] = -1000;
	aicaWrite(A, AICA_MASTER, 4, 15);
	aicaWrite(A, AICA_EFFECT + 64, 4, 15 << 8 | 0x1F);
	aicaWrite(A, AICA_EFFECT + 68, 4, 15 << 8 | 0x0F);
	runTo(A, sampleEnd(2));
	aicaTakeSamples(A, &out[0][0], 8);
	CHECK("CD-DA's left", out[1][0], 1000);
	CHECK("CD-DA's right", out[1][1], -1000);
	cdda[0] = cdda[1] = 0;
}

int main(void) {
	struct AICA* A = calloc(1, sizeof(*A));
	if (!A) {
		return 1;
	}
	aicaSetRamSize(A, 2 << 20);  // a Dreamcast's
	testClock(A);
	testTimers(A);
	testInterrupts(A);
	testArm(A);
	testPcm(A);
	testAdpcm(A);
	testDecay(A);
	testDsp(A);
	printf("aicatest: %d checks, %d failed\n", checks, failures);
	free(A);
	return failures != 0;
}
