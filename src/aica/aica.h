/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The AICA, Yamaha's sound chip, as far as it goes: its registers (H'00700000-H'00707FFF on the CPU's
// side), its real-time clock (H'00710000), its sound RAM (H'00800000), and its ARM7DI with the timers
// and the interrupts it takes. The 64 channels, the DSP, the MIDI ports and its DMA aren't here yet:
// their registers keep what is written. aica.inc is the code.
//
// Written from Sega's "AICA (FQ8005) Sound-block User's Manual" Ver. 1.00 (a transcription is on Sega
// Retro) and KallistiOS's sound drivers (BSD-3-Clause: hardware/spu.c, sound/arm/crt0.s and aica.c),
// with MAME and Flycast read as places to look; docs/OPEN.md says where they disagree.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "arm.h"

enum { AICA_RAM_SIZE = 2 << 20, AICA_REGS_SIZE = 0x8000, AICA_DECODE_SLOTS = 4096 };

// The ARM7DI's registers, as Arqulators' ARM core keeps them (arqulators/cpu/arm/arm.h).
struct AicaArm {
	uint32_t r[16], cpsr, spsr;
	uint32_t bank[6][7];
	uint32_t bankSpsr[6];
	uint32_t prefetch[2];
	uint32_t mode;
	bool irqMasked;
	bool fetchSeq;
};

struct AICA {
	// The registers as written, a 16-bit register in each 32-bit word's lower half; the timers' counts
	// and the interrupts' pending bits are kept here too.
	uint8_t regs[AICA_REGS_SIZE];
	// The real-time clock: seconds since 1 January 1950, as at the clock rtcSince (the machine's), and
	// whether its write enable is set.
	uint32_t rtc;
	uint64_t rtcSince;
	bool rtcWritable;

	// The sound side's time, in the ARM's clocks (64 a sample of 44.1 kHz), and the samples whose end
	// it has passed; the machine's clock is turned into it by ratio[0] / ratio[1]. nextEvent is the
	// machine's clock by which it next catches up.
	uint64_t armClock;
	uint64_t samples;
	uint32_t ratio[2];
	uint64_t nextEvent;
	// The samples each timer has counted toward its next step (TxCTL's period).
	uint8_t timerSteps[3];
	// The interrupt level the ARM is being given (the L register; 0 for none, when FIQ is off).
	uint8_t level;
	// The main CPU may only read the sound RAM (the M register's RP bit).
	bool readOnly;
	// The ARM's accesses to addresses with nothing there: how many, and the last.
	uint32_t armStrays;
	uint32_t armStrayAddress;
	struct AicaArm arm;
	struct Inst armDecoded[AICA_DECODE_SLOTS];
	uint8_t ram[AICA_RAM_SIZE];
};
