/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The AICA's registers and its real-time clock (aica.h). The machine includes this file with
//   AICA_NOW(A)  the machine's clock now
//   AICA_HZ      its clocks in a second
// defined, and calls aicaReset() at power-on and the read and write functions for H'00700000-H'00707FFF
// and H'00710000-H'0071000B (the CPU reaches them 32 bits at a time over the G2 bus).

// The registers this code knows of, by offset
enum {
	AICA_ARMRST = 0x2C00,  // bit 0: the ARM held in reset; bits 8-9: the video cable (KallistiOS writes it)
};

// The clock starts at 00:00:00 on 1 January 2000 (50 years and 12 leap days after 1950) unless the
// machine sets it.
static void aicaReset(struct AICA* A) {
	memset(A->regs, 0, sizeof(A->regs));
	memset(A->ram, 0, sizeof(A->ram));
	A->regs[AICA_ARMRST] = 1;
	A->rtc = (50u * 365 + 12) * 86400;
	A->rtcSince = AICA_NOW(A);
	A->rtcWritable = false;
}

static uint32_t aicaRegRead(struct AICA* A, uint32_t a, unsigned size) {
	uint32_t v = 0;
	memcpy(&v, &A->regs[a & (AICA_REGS_SIZE - 1)], size);
	return v;
}

static void aicaRegWrite(struct AICA* A, uint32_t a, unsigned size, uint32_t v) {
	memcpy(&A->regs[a & (AICA_REGS_SIZE - 1)], &v, size);
}

static uint32_t aicaRtcNow(struct AICA* A) {
	uint64_t seconds = (AICA_NOW(A) - A->rtcSince) / AICA_HZ;
	A->rtc += (uint32_t) seconds;
	A->rtcSince += seconds * AICA_HZ;
	return A->rtc;
}

// H'00710000: the upper 16 bits of the count; H'00710004: the lower 16; H'00710008: bit 0 enables
// writing the count. Writing the lower half restarts the second and clears the enable.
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
		}
		break;
	case 4:
		if (A->rtcWritable) {
			aicaRtcNow(A);
			A->rtc = (A->rtc & 0xFFFF0000) | (v & 0xFFFF);
			A->rtcSince = AICA_NOW(A);
			A->rtcWritable = false;
		}
		break;
	case 8: A->rtcWritable = v & 1; break;
	}
}
