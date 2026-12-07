/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Holly, the Dreamcast's system chip: its system block (the registers at H'005F6800-H'005F7FFF: the
// interrupt controller, the DMA engines and the G1 and G2 buses' settings), and the PowerVR2 core's
// registers (H'005F8000-H'005F9FFF) with the sync pulse generator (SPG) that times the video, and the
// video RAM. Its state is here; holly.inc is the code, which the machine includes.
//
// Sega's hardware manual isn't public. The registers are written from KallistiOS's drivers
// (BSD-3-Clause: dc/asic.h, hardware/asic.c, dc/pvr/pvr_regs.h, hardware/video.c, dc/fifo.h,
// hardware/g2dma.c, dc/maple.h) and the community's register notes, with Flycast and MAME read as
// places to look (docs/notes/flycast.md); docs/OPEN.md says where they disagree.

#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { HOLLY_VRAM_SIZE = 8 << 20 };

// The interrupt sources: the status register in bits 8-9 (0 SB_ISTNRM, 1 SB_ISTEXT, 2 SB_ISTERR) and
// the bit in it below, as KallistiOS's asic.h numbers them.
enum {
	HOLLY_INT_RENDER_VIDEO = 0,
	HOLLY_INT_RENDER_ISP = 1,
	HOLLY_INT_RENDER_TSP = 2,
	HOLLY_INT_VBLANK_IN = 3,
	HOLLY_INT_VBLANK_OUT = 4,
	HOLLY_INT_HBLANK_IN = 5,
	HOLLY_INT_YUV = 6,
	HOLLY_INT_OPAQUE = 7,
	HOLLY_INT_OPAQUE_MODIFIER = 8,
	HOLLY_INT_TRANSLUCENT = 9,
	HOLLY_INT_TRANSLUCENT_MODIFIER = 10,
	HOLLY_INT_PVR_DMA = 11,
	HOLLY_INT_MAPLE_DMA = 12,
	HOLLY_INT_MAPLE_VBLANK_OVER = 13,
	HOLLY_INT_GD_DMA = 14,
	HOLLY_INT_AICA_DMA = 15,
	HOLLY_INT_EXT1_DMA = 16,
	HOLLY_INT_EXT2_DMA = 17,
	HOLLY_INT_DEV_DMA = 18,
	HOLLY_INT_CH2_DMA = 19,
	HOLLY_INT_SORT_DMA = 20,
	HOLLY_INT_PUNCH_THROUGH = 21,
	HOLLY_INT_GDROM = 0x100,
	HOLLY_INT_AICA = 0x101,
	HOLLY_INT_MODEM = 0x102,
	HOLLY_INT_EXTERNAL = 0x103,
};

// What Holly does at a time of its own: the end of a DMA transfer or of a render.
enum { HOLLY_EVENT_CH2_DMA, HOLLY_EVENT_MAPLE_DMA, HOLLY_EVENT_RENDER, HOLLY_EVENT_COUNT };

struct Holly {
	// The system block's registers, a word each from H'005F6800 (sb[0]) to H'005F7FFF; the PowerVR2's,
	// from H'005F8000 (pvr[0]) to H'005F9FFF, the fog table and the palette among them. What a register
	// does when it is read or written is in holly.inc; the rest just keep what was written.
	uint32_t sb[0x600];
	uint32_t pvr[0x800];

	// The SPG. Clocks here are the CPU's (200 MHz) times 27, so that a line of the video clock (27 MHz,
	// or 13.5 MHz with FB_R_CTRL.vclk_div clear) is a whole number of them. The line that began at
	// lineStart (that clock, times 27) and its number in the field; the field (interlaced, 0 or 1).
	uint64_t lineStart;
	uint32_t line;
	uint8_t field;
	uint64_t fields;  // fields begun since power-on

	// When each of those comes (HOLLY_NEVER for none), and the earliest thing Holly has to do.
	uint64_t eventAt[HOLLY_EVENT_COUNT];
	uint64_t nextEvent;

	// The tile accelerator: the list it is taking (TA_LIST_NONE between lists), how many 32-byte blocks
	// to pass over (a 64-byte parameter's second half), whether its vertices take 64 bytes; and the
	// words the CPU has written into its FIFO toward the next 32 bytes.
	uint8_t taList, taSkip;
	bool taVertex64;
	uint8_t taFill;
	uint32_t taBlock[8];

	// The video RAM, 8 MB, kept as the 64-bit path (H'04000000) sees it.
	uint8_t vram[HOLLY_VRAM_SIZE];
};
