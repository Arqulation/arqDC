/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The AICA, Yamaha's sound chip, as far as it goes: its registers (H'00700000-H'00707FFF on the CPU's
// side), its real-time clock (H'00710000) and its sound RAM (H'00800000). Its ARM7, the 64 channels,
// the DSP and the timers aren't here yet: the registers keep what is written. aica.inc is the code.
//
// Written from the community's register notes (Neill Corlett's AICA notes, KallistiOS's sound and
// video drivers), with MAME and Flycast read as places to look.

#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { AICA_RAM_SIZE = 2 << 20, AICA_REGS_SIZE = 0x8000 };

struct AICA {
	uint8_t regs[AICA_REGS_SIZE];
	// The real-time clock: seconds since 1 January 1950, as at the clock rtcSince (the machine's), and
	// whether its write enable is set.
	uint32_t rtc;
	uint64_t rtcSince;
	bool rtcWritable;
	uint8_t ram[AICA_RAM_SIZE];
};
