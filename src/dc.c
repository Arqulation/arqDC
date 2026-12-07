/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "dc.h"

#include <stdlib.h>
#include <string.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "arqDC keeps the Dreamcast's memory as it is, little-endian: it builds for little-endian hosts"
#endif

#define DC_OF(S) ((struct DC*) (S))

static void dcUnmapped(struct DC* dc, uint32_t a, unsigned size, bool write) {
	++dc->unmappedCount;
	uint32_t i = ((a * 0x9E3779B1u) ^ size ^ (uint32_t) write << 4) >> 20;
	for (uint32_t probes = 0; probes < DC_UNMAPPED_KEPT; ++probes, i = (i + 1) & (DC_UNMAPPED_KEPT - 1)) {
		struct DCUnmapped* u = &dc->unmapped[i];
		if (!u->count) {
			if (dc->unmappedKept * 4 < DC_UNMAPPED_KEPT * 3) {  // up to three quarters full
				*u = (struct DCUnmapped) { a, (uint8_t) size, write, 1 };
				++dc->unmappedKept;
			}
			return;
		}
		if (u->address == a && u->size == size && u->write == write) {
			++u->count;
			return;
		}
	}
}

// Where a physical address (29 bits) lands in the machine's memory, or NULL for what isn't there yet.
// Area 0 holds the boot ROM and the flash; area 3 the RAM, mirrored.
static inline uint8_t* dcMemory(struct DC* dc, uint32_t a, bool write) {
	switch (a >> 26) {
	case 0:
		if (a < 0x00200000) {
			return write ? NULL : dc->bios + a;
		}
		if (a < 0x00220000) {
			return write ? NULL : dc->flash + (a - 0x00200000);  // its write commands aren't here yet
		}
		return NULL;
	case 3: return dc->ram + (a & (DC_RAM_SIZE - 1));
	}
	return NULL;
}

static inline uint32_t dcRead(struct DC* dc, uint32_t a, unsigned size) {
	const uint8_t* p = dcMemory(dc, a, false);
	if (!p) {
		dcUnmapped(dc, a, size, false);
		return 0;
	}
	uint32_t v = 0;
	memcpy(&v, p, size);
	return v;
}

static inline void dcWrite(struct DC* dc, uint32_t a, unsigned size, uint32_t v) {
	uint8_t* p = dcMemory(dc, a, true);
	if (!p) {
		dcUnmapped(dc, a, size, true);
		return;
	}
	memcpy(p, &v, size);
}

static inline uint64_t dcRead64(struct DC* dc, uint32_t a) {
	return dcRead(dc, a, 4) | (uint64_t) dcRead(dc, a + 4, 4) << 32;
}

static inline void dcWrite64(struct DC* dc, uint32_t a, uint64_t v) {
	dcWrite(dc, a, 4, (uint32_t) v);
	dcWrite(dc, a + 4, 4, (uint32_t) (v >> 32));
}

#define SH4_FETCH(S, a) ((uint16_t) dcRead(DC_OF(S), a, 2))
#define SH4_READ8(S, a) dcRead(DC_OF(S), a, 1)
#define SH4_READ16(S, a) dcRead(DC_OF(S), a, 2)
#define SH4_READ32(S, a) dcRead(DC_OF(S), a, 4)
#define SH4_READ64(S, a) dcRead64(DC_OF(S), a)
#define SH4_WRITE8(S, a, v) dcWrite(DC_OF(S), a, 1, v)
#define SH4_WRITE16(S, a, v) dcWrite(DC_OF(S), a, 2, v)
#define SH4_WRITE32(S, a, v) dcWrite(DC_OF(S), a, 4, v)
#define SH4_WRITE64(S, a, v) dcWrite64(DC_OF(S), a, v)
// Port A as the board wires it: the cable on pins 8 and 9, and pins 0 and 1 joined to each other. The
// BIOS checks the second at its start: it drives pin 0 and reads pin 1, then the other way round, and
// stops for good if they differ. With neither pin driving, the pair is high (on its pull-up, and
// assumed high when that is off too; both driving, low wins). The other pins are left high.
static inline uint16_t dcPortA(struct DC* dc) {
	const struct SH4* S = &dc->cpu;
	bool out0 = S->pctra & 1, out1 = (S->pctra >> 2) & 1;
	unsigned pair = 1;
	if (out0) {
		pair &= S->pdtra & 1;
	}
	if (out1) {
		pair &= (S->pdtra >> 1) & 1;
	}
	return (uint16_t) (0xFCFC | dc->cable << 8 | pair * 3);
}

static inline void dcSerialOut(struct DC* dc, uint8_t byte) {
	if (dc->serialLength == DC_SERIAL_KEPT) {
		memmove(dc->serial, dc->serial + 1, DC_SERIAL_KEPT - 1);
		--dc->serialLength;
	}
	dc->serial[dc->serialLength++] = (char) byte;
}

// P4 registers no module of the SH-4 has
#define SH4_IO_READ(S, a, size) (dcUnmapped(DC_OF(S), a, size, false), 0u)
#define SH4_IO_WRITE(S, a, size, v) dcUnmapped(DC_OF(S), a, size, true)
#define SH4_PORT_A(S) dcPortA(DC_OF(S))
#define SH4_SERIAL_OUT(S, byte) dcSerialOut(DC_OF(S), byte)
#include "sh4/sh4.inc"

struct DC* dcCreate(void) {
	struct DC* dc = calloc(1, sizeof(*dc));
	if (dc) {
		dc->cable = DC_CABLE_COMPOSITE;
		dcReset(dc);
	}
	return dc;
}

void dcDestroy(struct DC* dc) {
	free(dc);
}

bool dcLoadBios(struct DC* dc, const uint8_t* data, size_t size) {
	if (size != DC_BIOS_SIZE) {
		return false;
	}
	memcpy(dc->bios, data, size);
	return true;
}

bool dcLoadFlash(struct DC* dc, const uint8_t* data, size_t size) {
	if (size != DC_FLASH_SIZE) {
		return false;
	}
	memcpy(dc->flash, data, size);
	return true;
}

void dcReset(struct DC* dc) {
	memset(dc->ram, 0, sizeof(dc->ram));
	dc->frames = 0;
	dc->unmappedCount = dc->unmappedKept = 0;
	memset(dc->unmapped, 0, sizeof(dc->unmapped));
	dc->serialLength = 0;
	sh4Reset(&dc->cpu);
}

void dcRunFrame(struct DC* dc) {
	uint64_t end = dc->cpu.cycles + DC_FRAME_CLOCKS;
	sh4StopBy(&dc->cpu, end);
	while (dc->cpu.cycles < end) {
		sh4Step(&dc->cpu);
	}
	++dc->frames;
}

void dcStep(struct DC* dc) {
	sh4Step(&dc->cpu);
}

uint16_t dcPeek(struct DC* dc, uint32_t address) {
	const uint8_t* p = dcMemory(dc, address & 0x1FFFFFFF, false);
	uint16_t v = 0;
	if (p) {
		memcpy(&v, p, 2);
	}
	return v;
}

const char* dcOpName(uint16_t op) {
	sh4DecodeInit();
	return sh4OpInfo[sh4OpOf[op]].name;
}
