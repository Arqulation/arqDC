/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// aicatest: the AICA's timers and interrupts against Sega's AICA manual, and its ARM running a sound
// driver's timer the way KallistiOS's does (sound/arm/crt0.s and aica.c): timer A every 10 samples on
// the FIQ at level 2, acknowledged through SCIRE and M.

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

int main(void) {
	struct AICA* A = calloc(1, sizeof(*A));
	if (!A) {
		return 1;
	}
	testClock(A);
	testTimers(A);
	testInterrupts(A);
	testArm(A);
	printf("aicatest: %d checks, %d failed\n", checks, failures);
	free(A);
	return failures != 0;
}
