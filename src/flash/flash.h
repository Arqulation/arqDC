/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The flash: 128 KB at H'00200000, a byte-wide chip of the AMD kind that keeps the console's settings
// and its factory data. Its state is here; flash.inc is the code, and the bytes are the machine's (DC's
// flash[]).
//
// Written from AMD's Am29LV001B datasheet (publication 21557, a 1 Mbit 3.0 V boot sector flash): its
// command definitions (Table 5), its autoselect codes (Table 4) and its write operation status
// (Table 6), with its typical program and erase times. The console's own chip isn't named in a manual;
// its sectors here are the console's flash partitions (docs/OPEN.md 22).

#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { FLASH_SIZE = 128 << 10, FLASH_SECTORS = 5 };

// What the chip does with a read, and where a command sequence is
enum {
	FLASH_READ,        // the array
	FLASH_AUTOSELECT,  // the maker's and device's codes
	FLASH_PROGRAM,     // a byte being programmed: status
	FLASH_ERASE,       // sectors (or the chip) being erased: status
	FLASH_SUSPENDED,   // an erase suspended: the other sectors read, the erased ones status
};

struct FlashChip {
	uint8_t mode;
	// The command sequence: the unlock cycles written so far (0-2), the command they unlocked (H'80
	// waits for its own unlock and H'10 or H'30; H'A0 for the byte to program), and the unlock bypass
	uint8_t cycle, command;
	bool bypass;
	// The program or erase under way: the byte programmed (and where), the sectors to erase (a bit
	// each; the chip's all for a chip erase), when the sector erase timer runs out (after that no
	// sector is added: DQ3 is 1), and when it is done, in the CPU's clocks
	uint32_t address;
	uint8_t programmed;
	uint8_t sectors;
	uint64_t timer, done;
	// What the bits that toggle read last (DQ6, DQ2)
	uint8_t toggle;
	// Set by every change to the bytes, for the frontend to save them and clear
	bool changed;
};
