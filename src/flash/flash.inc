/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The flash's commands (flash.h): the bytes read as they are until a command sequence asks for
// something else, as the Am29LV001B's datasheet gives them. Each takes the chip's state, the bytes,
// the offset in the chip (0 to H'1FFFF) and the time, in the CPU's clocks (200 MHz).
//
// A sequence opens with two unlock cycles, H'AA to H'555 and H'55 to H'2AA (the address's bits 11-16
// don't count), and its command to H'555: H'90 autoselect, H'A0 program a byte (the next write), H'80
// erase (two more unlock cycles, then H'10 to H'555 for the chip or H'30 to a sector), H'20 unlock
// bypass (then a program needs only H'A0, and H'90 then H'00 leaves it). H'F0 anywhere goes back to
// reading. While a program or erase runs, a read gives its status (Table 6): DQ7 the programmed
// bit's complement (0 erasing), DQ6 toggling, DQ3 1 once the sector erase timer has run out, DQ2
// toggling in a sector being erased. H'B0 suspends an erase and H'30 resumes it.

#include <string.h>

#include "flash.h"

// Where the sectors start: the console's partitions (docs/OPEN.md 22), the last the end
static const uint32_t flashSectorStart[FLASH_SECTORS + 1] = { 0x00000, 0x10000, 0x18000, 0x1A000, 0x1C000, 0x20000 };

// The times: Am29LV001B's typical (byte program 9 us, sector erase 0.7 s, chip erase 7 s) and its
// sector erase timer (50 us), in the CPU's clocks
#define FLASH_MICROSECONDS(n) ((uint64_t) (n) * 200)
enum { FLASH_MANUFACTURER = 0x01, FLASH_DEVICE = 0xED };

static unsigned flashSector(uint32_t offset) {
	unsigned s = 0;
	while (offset >= flashSectorStart[s + 1]) {
		++s;
	}
	return s;
}

static unsigned flashSectorCount(uint8_t sectors) {
	unsigned n = 0;
	for (; sectors; sectors &= (uint8_t) (sectors - 1)) {
		++n;
	}
	return n;
}

// The machine's reset: the chip back to reading, what it was doing dropped (what it has changed is
// still to be saved)
static void flashReset(struct FlashChip* F) {
	bool changed = F->changed;
	memset(F, 0, sizeof(*F));
	F->changed = changed;
}

// A program or erase that has had its time finished: an erase's sectors are all ones now
static void flashCatchUp(struct FlashChip* F, uint8_t* bytes, uint64_t now) {
	if ((F->mode == FLASH_PROGRAM || F->mode == FLASH_ERASE) && now >= F->done) {
		if (F->mode == FLASH_ERASE) {
			for (unsigned s = 0; s < FLASH_SECTORS; ++s) {
				if (F->sectors >> s & 1) {
					memset(bytes + flashSectorStart[s], 0xFF, flashSectorStart[s + 1] - flashSectorStart[s]);
				}
			}
			F->sectors = 0;
			F->changed = true;
		}
		F->mode = FLASH_READ;
	}
}

// Whether a read gives the bytes as they are (else flashRead says what it gives)
static bool flashReadsArray(struct FlashChip* F, uint8_t* bytes, uint64_t now) {
	flashCatchUp(F, bytes, now);
	return F->mode == FLASH_READ;
}

// A read: the byte, the codes, or the status. flip: this read is one the toggle bits count (the first
// byte of an access).
static uint8_t flashRead(struct FlashChip* F, uint8_t* bytes, uint32_t offset, uint64_t now, bool flip) {
	flashCatchUp(F, bytes, now);
	bool erasing = F->sectors >> flashSector(offset) & 1;
	if (flip) {
		F->toggle ^= 0x44;
	}
	switch (F->mode) {
	case FLASH_AUTOSELECT:
		// A1 and A0: the maker, the device, the sector's protection (none)
		return (offset & 3) == 0 ? FLASH_MANUFACTURER : (offset & 3) == 1 ? FLASH_DEVICE : 0x00;
	case FLASH_PROGRAM:
		return (uint8_t) ((~F->programmed & 0x80) | (F->toggle & 0x40));
	case FLASH_ERASE:
		return (uint8_t) ((F->toggle & 0x40) | (now >= F->timer ? 0x08 : 0) | (erasing ? F->toggle & 0x04 : 0));
	case FLASH_SUSPENDED:
		return erasing ? (uint8_t) (0x80 | (F->toggle & 0x04)) : bytes[offset];
	default:
		return bytes[offset];
	}
}

static void flashStartErase(struct FlashChip* F, uint8_t sectors, uint64_t timer) {
	F->mode = FLASH_ERASE;
	F->sectors = sectors;
	F->timer = timer;
	F->done = timer + flashSectorCount(sectors) * FLASH_MICROSECONDS(700000);
}

static void flashWrite(struct FlashChip* F, uint8_t* bytes, uint32_t offset, uint8_t v, uint64_t now) {
	flashCatchUp(F, bytes, now);
	uint32_t low = offset & 0x7FF;
	switch (F->mode) {
	case FLASH_PROGRAM:
		return;  // busy: writes are ignored
	case FLASH_ERASE:
		if (v == 0xB0) {
			// suspended: what is left kept in timer until it resumes
			F->mode = FLASH_SUSPENDED;
			F->timer = F->done - now;
		} else if (now < F->timer && v == 0x30) {
			// another sector, while the timer runs: the timer starts again
			flashStartErase(F, (uint8_t) (F->sectors | 1 << flashSector(offset)), now + FLASH_MICROSECONDS(50));
		} else if (now < F->timer) {
			// anything else in the timer's time: back to reading, nothing erased
			F->mode = FLASH_READ;
			F->sectors = 0;
		}
		return;
	case FLASH_SUSPENDED:
		if (v == 0x30) {
			F->mode = FLASH_ERASE;
			F->done = now + F->timer;
			F->timer = now;
		}
		return;
	}
	if (F->command == 0xA0) {
		// the byte programmed: only an erase turns a 0 back to 1
		uint8_t old = bytes[offset];
		bytes[offset] = old & v;
		F->changed |= bytes[offset] != old;
		F->programmed = v;
		F->address = offset;
		F->command = 0;
		F->mode = FLASH_PROGRAM;
		F->done = now + FLASH_MICROSECONDS(9);
		return;
	}
	if (F->bypass) {
		// unlock bypass: H'A0 and the byte, or H'90 and H'00 to leave
		F->command = v == 0xA0 ? 0xA0 : v == 0x90 ? 0x90 : 0;
		if (v == 0x00 && F->cycle == 1) {
			F->bypass = false;
		}
		F->cycle = v == 0x90;
		return;
	}
	if (v == 0xF0) {
		F->mode = FLASH_READ;
		F->cycle = 0;
		F->command = 0;
		return;
	}
	switch (F->cycle) {
	case 0:
		if (low == 0x555 && v == 0xAA) {
			F->cycle = 1;
		} else {
			F->command = 0;
		}
		return;
	case 1:
		F->cycle = low == 0x2AA && v == 0x55 ? 2 : 0;
		if (!F->cycle) {
			F->command = 0;
		}
		return;
	}
	F->cycle = 0;
	if (F->command == 0x80) {
		F->command = 0;
		if (v == 0x10 && low == 0x555) {
			flashStartErase(F, (1u << FLASH_SECTORS) - 1, now);
			F->done = now + FLASH_MICROSECONDS(7000000);
		} else if (v == 0x30) {
			flashStartErase(F, (uint8_t) (1u << flashSector(offset)), now + FLASH_MICROSECONDS(50));
		}
		return;
	}
	if (low != 0x555) {
		return;
	}
	switch (v) {
	case 0x90:
		F->mode = FLASH_AUTOSELECT;
		break;
	case 0xA0:
	case 0x80:
		F->command = v;
		break;
	case 0x20:
		F->bypass = true;
		break;
	}
}
