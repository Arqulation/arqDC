/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The Dreamcast as far as it goes: the SH-4 with the boot ROM, the flash and the main RAM on its bus.
// Holly (the system block, the PowerVR2, the G1 and G2 buses, Maple), the AICA and the GD-ROM are not
// here yet: their addresses read as 0 and ignore writes, and the machine counts those accesses so the
// runner can show where the BIOS goes looking.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sh4/sh4.h"

enum {
	DC_RAM_SIZE = 16 << 20,     // area 3: H'0C000000, mirrored to H'0FFFFFFF
	DC_BIOS_SIZE = 2 << 20,     // area 0: H'00000000, the boot ROM
	DC_FLASH_SIZE = 128 << 10,  // area 0: H'00200000, the settings and the console's ID
};

// The CPU's clock (Iφ), and its clocks in one NTSC frame (59.94 Hz) until the SPG times the frames.
#define DC_CPU_HZ 200000000
#define DC_FRAME_CLOCKS 3336667

// The video cable, as the console reads it on port A's pins 8 and 9.
enum { DC_CABLE_VGA = 0, DC_CABLE_RGB = 2, DC_CABLE_COMPOSITE = 3 };

// What the SH-4's serial port (SCIF) has sent, the latest DC_SERIAL_KEPT bytes.
enum { DC_SERIAL_KEPT = 4096 };

// The accesses no part of the machine answers yet: how many, and the first DC_UNMAPPED_KEPT distinct
// ones (address, size and direction) with their counts, kept as a hash table (count 0: a free slot).
enum { DC_UNMAPPED_KEPT = 4096 };  // a power of 2
struct DCUnmapped {
	uint32_t address;
	uint8_t size;
	bool write;
	uint32_t count;
};

// The machine's state: one flat struct, the CPU first (the bus finds the machine from it).
struct DC {
	struct SH4 cpu;
	uint64_t frames;
	uint8_t cable;  // DC_CABLE_*: composite unless the frontend says otherwise
	uint32_t serialLength;
	char serial[DC_SERIAL_KEPT];
	uint32_t unmappedCount;
	uint32_t unmappedKept;
	struct DCUnmapped unmapped[DC_UNMAPPED_KEPT];
	uint8_t ram[DC_RAM_SIZE];
	uint8_t bios[DC_BIOS_SIZE];
	uint8_t flash[DC_FLASH_SIZE];
};

// A machine with nothing loaded, or NULL without the memory for one.
struct DC* dcCreate(void);
void dcDestroy(struct DC* dc);
// The boot ROM (2 MB) and the flash (128 KB). False when the size is wrong.
bool dcLoadBios(struct DC* dc, const uint8_t* data, size_t size);
bool dcLoadFlash(struct DC* dc, const uint8_t* data, size_t size);
// The power-on reset: RAM cleared, the CPU at H'A0000000 (the boot ROM).
void dcReset(struct DC* dc);
// One frame's clocks of the CPU, or one instruction.
void dcRunFrame(struct DC* dc);
void dcStep(struct DC* dc);
// For the runner's trace: the instruction at a virtual address, and its name.
uint16_t dcPeek(struct DC* dc, uint32_t address);
const char* dcOpName(uint16_t op);
