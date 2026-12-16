/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The arcade boards' sets (Atomiswave, NAOMI, NAOMI 2), as MAME's zips hold them: a set is found by the
// CRC-32s of the files in the zip it is given (src/board/sets.inc lists each set's), and the files it
// lacks are looked for in the zips beside it (a clone's parent, the BIOS's) and in the system folder.
// Its cartridge ROM is then laid out as the board sees it, and the system's BIOS read.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The cartridge boards
enum {
	BOARD_AW,   // Atomiswave: data scrambled by an 8-bit key
	BOARD_ROM,  // NAOMI's plain ROM board
	BOARD_M1,   // NAOMI's M1: compressed
	BOARD_M2,   // NAOMI's M2: the 315-5881's encryption
	BOARD_M4,   // NAOMI's M4: its own encryption
	BOARD_GD,   // NAOMI's GD-ROM board (the DIMM board, its PIC's DES key)
};

// What the game is played with
enum {
	BOARD_CONTROLS_STICKS,    // a stick and buttons a player
	BOARD_CONTROLS_FOUR,      // four of them
	BOARD_CONTROLS_WHEEL,     // a wheel, pedals
	BOARD_CONTROLS_GUN,       // light guns
	BOARD_CONTROLS_KEYBOARD,  // keyboards
	BOARD_CONTROLS_HOPPER,    // a medal game's hopper
	BOARD_CONTROLS_ROTARY,    // rotary encoders: an encoder board (837-13938) before the I/O board
};

struct BoardImage {
	int system;    // DC_SYSTEM_*
	int board;     // BOARD_*
	int controls;  // BOARD_CONTROLS_*
	uint32_t key;  // the board's key (BOARD_AW, BOARD_M1, BOARD_M2; an M4's its PIC's two subkeys), 0, or all ones for an M2 board that has none
	uint32_t id;   // the cartridge's ID word (the M2 and M4 boards report it), 0 for none
	// The cartridge's ROM as the board sees it, romSize bytes
	uint8_t* rom;
	size_t romSize;
	// The BIOS (2 MB; an Atomiswave's 128 KB at its start), as the CPU reads it
	uint8_t* bios;
	size_t biosSize;
	int biosNumber;          // which (64 times its BIOS set's number and MAME's ROM_SYSTEM_BIOS)
	unsigned headerRegions;  // the regions the cartridge's header names (bits: 1 Japan, 2 USA, 4 export, 8 Korea), 0 for none
	// The GD-ROM board's PIC (its key) or the M4 board's PIC's readout, and the EEPROMs a set brings: what
	// isn't there is NULL
	uint8_t* pic;
	size_t picSize;
	uint8_t* eeprom;
	size_t eepromSize;
	uint8_t* bdEeprom;
	size_t bdEepromSize;
	// The NAOMI's MIE's boot ROM (2 KB, from the BIOS's zip), NULL for none
	uint8_t* mie;
	// The files read, and those missing (the set's CRCs); a set loads only with none missing
	unsigned files, missing;
	uint32_t firstMissing;
};

// Whether path is a zip that holds an arcade set's files (the most files of any set).
bool boardIsSet(const char* path);
// The set in the zip at path, its files found there, in the zips beside it and in systemDir's (NULL for
// none): false, with why in error, when it isn't a set or a file is missing.
bool boardOpen(const char* path, const char* systemDir, struct BoardImage* image, char* error, size_t errorSize);
void boardClose(struct BoardImage* image);
