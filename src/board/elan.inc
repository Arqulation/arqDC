/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The NAOMI 2's Elan: VideoLogic's geometry and lighting chip, between the CPU and the two CLX2s. The
// CPU gives it commands 32 bytes at a time at H'09000000 (or has it read lists of them from its 32 MB
// of RAM at H'0A000000): the tile accelerator's own parameters, which it passes on, and its own (the
// PCW's bit 27 set; bits 8-11 which): matrices, lights, the global model parameters, models (a list in
// its RAM, with their polygon's state), polygons whose vertices it transforms and lights (ICH lists),
// links (a list in its RAM, or a texture to copy into video RAM), and waits on the tile accelerator
// (taken as the list's end). Its registers are at H'08800000. Flycast's elan.cpp, read for how it
// behaves (docs/notes/flycast.md), is where this comes from; the code is this file's own.

enum {
	ELAN_NULL = 0,
	ELAN_PROJECTION = 3,
	ELAN_MATRIX_OR_LIGHT = 4,
	ELAN_GMP = 5,
	ELAN_ICH = 7,
	ELAN_MODEL = 8,
	ELAN_WAIT = 0xE,
	ELAN_LINK = 0xF,
};

// The sizes of its commands (bytes)
enum {
	ELAN_INSTANCE_SIZE = 160,
	ELAN_GMP_SIZE = 64,
	ELAN_ICH_SIZE = 32,
};

#define ELAN_RAM_MASK (DC_ELAN_RAM_SIZE - 1)

static inline uint32_t elanWord(const struct DC* dc, uint32_t at) {
	uint32_t v;
	memcpy(&v, &dc->elanRam[at & ELAN_RAM_MASK & ~3u], 4);
	return v;
}

#include "board/elantl.inc"

// An ICH list's vertices' size, by its flags (0 for a kind it doesn't know)
static unsigned elanVertexSize(uint32_t flags) {
	switch (flags) {
	case 0x002: return 16;   // the position
	case 0x00A: return 24;   // and U, V
	case 0x00E: return 40;   // a normal (3 floats) and U, V
	case 0x042: return 24;   // two packed colours
	case 0x04A: return 32;   // U, V and two packed colours
	case 0x10A: return 40;   // U, V and a bump map's vectors
	}
	return 0;
}

static uint32_t elanRead(struct DC* dc, uint32_t r) {
	struct Elan* E = &dc->board.elan;
	switch (r & 0xFF) {
	case 0x00: return 0xE1AD0000;  // its magic number
	case 0x04: return 0x10;        // its revision
	case 0x0C: return 1;           // the command queue's fill (a program waits for less than 2, or 3)
	case 0x10: return E->reg10;    // the interface's control: bit 2 the second CLX2 on
	case 0x14: return 0x2029;      // the SDRAM's refresh
	case 0x1C: return 0x87320961;  // the SDRAM's configuration
	case 0x30: return E->reg30;    // the macro tiler's configuration
	case 0x74: return E->reg74;    // interrupts: bit 0 a DMA done, 1 a command done, 4 an error
	}
	return 0;
}

static void elanWrite(struct DC* dc, uint32_t r, uint32_t v) {
	struct Elan* E = &dc->board.elan;
	switch (r & 0xFF) {
	case 0x08:
		// a reset (1 then 0, or 5)
		if (v == 0) {
			E->reg74 = 0;
		}
		break;
	case 0x10: E->reg10 = v; break;
	case 0x30: E->reg30 = v; break;
	case 0x74: E->reg74 &= ~v; break;
	}
}

static void elanRun(struct DC* dc, uint32_t at, int32_t size, unsigned depth, const uint32_t* inline32);

// One command at at (in its RAM, or the 32 bytes the CPU just wrote): its size, 0 to stop (an error)
static uint32_t elanCommand(struct DC* dc, uint32_t at, const uint32_t* w, int32_t left, unsigned depth) {
	struct Elan* E = &dc->board.elan;
	struct Holly* H = &dc->holly;
	uint32_t pcw = w[0];
	if (!(pcw & 0x08000000) || H->taHalf) {
		// the tile accelerator's own: passed on
		hollyTaParameter(H, w);
		return 32;
	}
	switch ((pcw >> 8) & 0xF) {
	case ELAN_NULL:
		return 32;
	case ELAN_PROJECTION:
		elanTlProjection(dc, at, w);
		return 32;
	case ELAN_MATRIX_OR_LIGHT:
		if (w[1] == 0xF && w[2] == 0x7F) {
			elanTlInstance(dc, at);
			return ELAN_INSTANCE_SIZE;
		}
		elanTlLight(dc, at, w);
		return 32;
	case ELAN_GMP:
		elanTlGmp(dc, at);
		return ELAN_GMP_SIZE;
	case ELAN_ICH: {
		unsigned size = elanVertexSize(w[6]);
		uint32_t count = w[7];
		if (!size || count > (1u << 16)) {
			E->reg74 |= 0x12;
			return 0;
		}
		if (at != HOLLY_TA_NONE) {
			elanTlPolygon(dc, at, w, size, count);
		}
		return ELAN_ICH_SIZE + size * count;
	}
	case ELAN_MODEL:
		// a model: its polygons' state, and its list
		elanTlModel(dc, w, true);
		if (depth < 32) {
			elanRun(dc, w[4] & 0x1FFFFFF8, (int32_t) w[6], depth + 1, NULL);
		}
		elanTlModel(dc, w, false);
		return 32;
	case ELAN_WAIT:
		// a wait on the tile accelerator's register (the mask its interrupt's bit): the list's end
		if (w[1] != 0xFFFFFFFF && w[3]) {
			for (unsigned b = 0; b < 22; ++b) {
				if (w[3] & (1u << b)) {
					hollyRaise(H, b);
				}
			}
			elanTlReset(dc);
		}
		return 32;
	case ELAN_LINK: {
		uint32_t offset = w[1], vram = w[2], size = w[3];
		if (offset & 0xA0000000) {
			// a texture copied into video RAM (both CLX2s'): from the RAM where the CPU's DMA channel 2
			// points, or from its own
			if (size > H->vramMask + 1) {
				E->reg74 |= 0x12;
				return 0;
			}
			for (uint32_t i = 0; i < size; i += 4) {
				uint32_t v = offset & 0x80000000 ? dcRead(dc, (dc->cpu.sar[2] + i) & 0x1FFFFFFF, 4) : elanWord(dc, offset + i);
				uint32_t to = (vram + i) & H->vramMask;
				memcpy(H->vram + to, &v, 4);
				HOLLY_VRAM_WRITTEN(H, to);
				if (H->vramB) {
					memcpy(H->vramB + to, &v, 4);  // (both CLX2s take it)
				}
			}
			E->reg74 |= 1;
			E->dma = 1;
		} else if (depth < 32) {
			elanRun(dc, offset & ELAN_RAM_MASK, (int32_t) size, depth + 1, NULL);
		}
		return 32;
	}
	}
	(void) left;
	E->reg74 |= 0x12;
	return 0;
}

// A list of commands: in its RAM at at, size bytes, or the 32 the CPU wrote (inline32)
static void elanRun(struct DC* dc, uint32_t at, int32_t size, unsigned depth, const uint32_t* inline32) {
	// (a list's last command a link to another list: that list goes on in its place, which is how a
	// program chains its lists, however many; the commands one run takes are counted, in case a chain
	// goes round)
	for (uint32_t taken = 0; size >= 32 && taken < (1u << 22); ++taken) {
		uint32_t w[8];
		if (inline32) {
			memcpy(w, inline32, 32);
		} else if ((at & ELAN_RAM_MASK) + 32 <= DC_ELAN_RAM_SIZE) {
			memcpy(w, &dc->elanRam[at & ELAN_RAM_MASK & ~3u], 32);
		} else {
			return;
		}
		if (!inline32 && size == 32 && (w[0] & 0x08000000) && !dc->holly.taHalf && ((w[0] >> 8) & 0xF) == ELAN_LINK
			&& !(w[1] & 0xA0000000)) {
			at = w[1] & ELAN_RAM_MASK;
			size = (int32_t) w[3];
			continue;
		}
		uint32_t used = elanCommand(dc, inline32 ? HOLLY_TA_NONE : at, w, size, depth);
		if (!used || inline32) {
			return;
		}
		at += used;
		size -= (int32_t) used;
	}
}

// The CPU writing its command buffer (H'09000000): each 32 bytes a command
static void elanCommandWrite(struct DC* dc, uint32_t a, uint32_t v) {
	struct Elan* E = &dc->board.elan;
	unsigned i = (a >> 2) & 7;
	E->cmd[i] = v;
	if (i == 7) {
		// done, but not a command that started a DMA: its end is the DMA's (a program that sees both
		// at once takes it for something else)
		E->dma = 0;
		elanRun(dc, 0, 32, 0, E->cmd);
		E->reg74 |= E->dma ? 0 : 2;
	}
}
