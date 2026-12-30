/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Holly's system block and the PowerVR2's registers with the SPG (holly.h says what they are and where
// they come from). The machine includes this file with these defined:
//   HOLLY_NOW(H)          the CPU's clock now (200 MHz)
//   HOLLY_IRL(H, level)   the interrupt level Holly puts on the CPU's IRL pins: 6, 4, 2 or 0 for none
//   HOLLY_SCHEDULE(H)     H->nextEvent changed: the machine calls hollyEvents() at that clock
//   HOLLY_SYSTEM_RESET(H) SB_SFRES was written with its key: the whole machine resets
//   HOLLY_CH2_DMA(H)      the ch2 DMA's transfer: SB_C2DLEN bytes from the CPU's DMA channel 2's source
//                         to SB_C2DSTAT, through hollyTaInput(); the machine moves channel 2 on too
//   HOLLY_PVR_DMA(H)      the PVR DMA's transfer: SB_PDLEN bytes between system memory (SB_PDSTAR)
//                         and the PowerVR's side (SB_PDSTAP) through the CPU's DMA channel 0, the way
//                         SB_PDDIR gives; false while that channel can't move it
//   HOLLY_SORT_DMA(H)     the sort DMA's transfer: the blocks the link table at SB_SDSTAW leads to, through
//                         hollyTaInput(); gives the bytes it moved
//   HOLLY_MAPLE_DMA(H)    the Maple DMA's transfers, the list at SB_MDSTAR; gives the CPU's clocks
//                         they take
//   HOLLY_RENDER(H)       STARTRENDER was written: hollyRender() with the machine's struct HollyCore
//   HOLLY_GD_DMA(H)       the GD-DMA has started: the machine moves what the drive has read, with
//                         hollyGdWants() and hollyGdMoved(), now and whenever the drive reads more
//   HOLLY_G2_DMA(H, c)    G2 DMA channel c (0 the AICA's) has started: the machine moves its data, as
//                         its registers give it, and says how many of the CPU's clocks that takes
//   HOLLY_VRAM_WRITTEN(H, at)  Holly wrote the video RAM's byte at at (a 64-bit path offset): textures
//                         and the frame buffer through the tile accelerator's paths, the renderer's pixels
//   HOLLY_VRAM_ROW_WRITTEN(H, first, last)  the same of the words from first to last (32-bit path offsets,
//                         in one bank), all at once; false to be told of each with HOLLY_VRAM_WRITTEN()
//   HOLLY_TA_RUNS(H)      the machine's struct HollyTaRuns (holly.h), or NULL to keep none
//   HOLLY_TA_FEED(H, b)   whether something else takes the FIFO's 32 bytes b (ta-thread.inc);
//                         HOLLY_TA_READ(H, r) is a register the accelerator changes, once it has
//                         done all it was given, HOLLY_TA_RAISE(H, s) is its interrupts,
//                         HOLLY_TA_REG(H, r, v) says a register it or a scene goes by was written,
//                         HOLLY_TA_STROBE(H, r) one that starts it over, HOLLY_TA_REGS(H) its registers
// and calls hollyReset() at power-on, hollyEvents() when HOLLY_NOW() reaches H->nextEvent, and
// hollySbRead/Write() and hollyPvrRead/Write() for the registers (32-bit accesses; the machine answers
// for addresses these say they don't know).
//
// Register names are the manual's (SB_ for the system block). Not here yet: the light gun latch.

#ifndef HOLLY_NEVER
#define HOLLY_NEVER UINT64_MAX
#endif
#ifndef HOLLY_VRAM_WRITTEN
#define HOLLY_VRAM_WRITTEN(H, at) ((void) 0)
#define HOLLY_VRAM_ROW_WRITTEN(H, first, last) true
#endif
#ifndef HOLLY_VRAM_ROW_WRITTEN
#define HOLLY_VRAM_ROW_WRITTEN(H, first, last) false
#endif
#ifndef HOLLY_TA_FEED
#define HOLLY_TA_FEED(H, block) false
#define HOLLY_TA_READ(H, r) HOLLY_TPVR(H, r)
#define HOLLY_TA_REG(H, r, v) ((void) 0)
#define HOLLY_TA_STROBE(H, r) hollyTaStrobe(H, r)
#define HOLLY_TA_REGS(H) ((H)->pvr)
#define HOLLY_TA_RAISE(H, source) hollyRaise(H, source)
#endif
#ifndef HOLLY_TA_RUNS
#define HOLLY_TA_RUNS(H) ((struct HollyTaRuns*) NULL)
#endif
// A render's length: half a millisecond, whatever it draws, until the renderer is timed (docs/OPEN.md 16)
#define HOLLY_RENDER_CLOCKS 100000

// The system block's registers, by offset from H'005F6800
enum {
	SB_C2DSTAT = 0x000, SB_C2DLEN = 0x004, SB_C2DST = 0x008,
	SB_SDSTAW = 0x010, SB_SDBAAW = 0x014, SB_SDWLT = 0x018, SB_SDLAS = 0x01C, SB_SDST = 0x020,
	SB_SDDIV = 0x060,
	SB_DBREQM = 0x040, SB_BAVLWC = 0x044, SB_C2DPRYC = 0x048, SB_C2DMAXL = 0x04C,
	SB_TFREM = 0x080, SB_LMMODE0 = 0x084, SB_LMMODE1 = 0x088, SB_FFST = 0x08C, SB_SFRES = 0x090,
	SB_SBREV = 0x09C, SB_RBSPLT = 0x0A0,
	SB_ISTNRM = 0x100, SB_ISTEXT = 0x104, SB_ISTERR = 0x108,
	SB_IML2NRM = 0x110, SB_IML2EXT = 0x114, SB_IML2ERR = 0x118,
	SB_IML4NRM = 0x120, SB_IML4EXT = 0x124, SB_IML4ERR = 0x128,
	SB_IML6NRM = 0x130, SB_IML6EXT = 0x134, SB_IML6ERR = 0x138,
	SB_PDTNRM = 0x140, SB_PDTEXT = 0x144, SB_G2DTNRM = 0x150, SB_G2DTEXT = 0x154,
	// Maple, H'005F6C00
	SB_MDSTAR = 0x404, SB_MDTSEL = 0x410, SB_MDEN = 0x414, SB_MDST = 0x418,
	SB_MSYS = 0x480, SB_MST = 0x484, SB_MSHTCL = 0x488, SB_MDAPRO = 0x48C, SB_MMSEL = 0x4E8,
	SB_MTXDAD = 0x4F4, SB_MRXDAD = 0x4F8, SB_MRXDBD = 0x4FC,
	// The G1 bus, H'005F7400 (the GD-ROM drive's own registers at H'005F7000 are the drive's)
	SB_GDSTAR = 0xC04, SB_GDLEN = 0xC08, SB_GDDIR = 0xC0C, SB_GDEN = 0xC14, SB_GDST = 0xC18,
	SB_G1RRC = 0xC80, SB_G1RWC = 0xC84, SB_G1FRC = 0xC88, SB_G1FWC = 0xC8C, SB_G1CRC = 0xC90, SB_G1CWC = 0xC94,
	SB_G1GDRC = 0xCA0, SB_G1GDWC = 0xCA4, SB_G1SYSM = 0xCB0, SB_G1CRDYC = 0xCB4, SB_GDAPRO = 0xCB8,
	SB_GDUNLOCK = 0xCE4, SB_GDSTARD = 0xCF4, SB_GDLEND = 0xCF8,
	// The G2 bus, H'005F7800: four DMA channels (AICA, external 1 and 2, the development port) of eight
	// registers each, then the bus's settings and each channel's counters
	SB_ADSTAG = 0x1000, SB_G2_CHANNEL = 0x20, SB_G2_STAG = 0x0, SB_G2_STAR = 0x4, SB_G2_LEN = 0x8, SB_G2_DIR = 0xC,
	SB_G2_TSEL = 0x10, SB_G2_EN = 0x14, SB_G2_ST = 0x18, SB_G2_SUSP = 0x1C,
	SB_G2ID = 0x1080, SB_G2DSTO = 0x1090, SB_G2TRTO = 0x1094, SB_G2MDMTO = 0x1098, SB_G2MDMW = 0x109C,
	SB_G2APRO = 0x10BC, SB_ADSTAGD = 0x10C0,
	// The PVR DMA, H'005F7C00
	SB_PDSTAP = 0x1400, SB_PDSTAR = 0x1404, SB_PDLEN = 0x1408, SB_PDDIR = 0x140C, SB_PDTSEL = 0x1410,
	SB_PDEN = 0x1414, SB_PDST = 0x1418, SB_PDAPRO = 0x1480, SB_PDSTAPD = 0x14F0, SB_PDSTARD = 0x14F4, SB_PDLEND = 0x14F8,
};

// The PowerVR2's registers, by offset from H'005F8000 (KallistiOS's pvr_regs.h has the same offsets
// under other names: its PVR_SCAN_CLK is SPG_LOAD, PVR_IL_CFG SPG_CONTROL, PVR_BORDER_X and _Y
// SPG_HBLANK and SPG_VBLANK, PVR_VPOS_IRQ SPG_VBLANK_INT, PVR_FB_CFG_1 FB_R_CTRL, PVR_SYNC_STATUS
// SPG_STATUS)
enum {
	PVR_ID = 0x000, PVR_REVISION = 0x004, PVR_SOFTRESET = 0x008, PVR_STARTRENDER = 0x014, PVR_TEST_SELECT = 0x018,
	PVR_PARAM_BASE = 0x020, PVR_REGION_BASE = 0x02C, PVR_SPAN_SORT_CFG = 0x030,
	PVR_VO_BORDER_COL = 0x040, PVR_FB_R_CTRL = 0x044, PVR_FB_W_CTRL = 0x048, PVR_FB_W_LINESTRIDE = 0x04C,
	PVR_FB_R_SOF1 = 0x050, PVR_FB_R_SOF2 = 0x054, PVR_FB_R_SIZE = 0x05C, PVR_FB_W_SOF1 = 0x060, PVR_FB_W_SOF2 = 0x064,
	PVR_FB_X_CLIP = 0x068, PVR_FB_Y_CLIP = 0x06C,
	PVR_SPG_TRIGGER_POS = 0x0C4, PVR_SPG_HBLANK_INT = 0x0C8, PVR_SPG_VBLANK_INT = 0x0CC, PVR_SPG_CONTROL = 0x0D0,
	PVR_SPG_HBLANK = 0x0D4, PVR_SPG_LOAD = 0x0D8, PVR_SPG_VBLANK = 0x0DC, PVR_SPG_WIDTH = 0x0E0,
	PVR_TEXT_CONTROL = 0x0E4, PVR_VO_CONTROL = 0x0E8, PVR_VO_STARTX = 0x0EC, PVR_VO_STARTY = 0x0F0,
	PVR_SCALER_CTL = 0x0F4, PVR_PAL_RAM_CTRL = 0x108, PVR_SPG_STATUS = 0x10C, PVR_FB_BURSTCTRL = 0x110,
	PVR_FB_C_SOF = 0x114, PVR_Y_COEFF = 0x118, PVR_PT_ALPHA_REF = 0x11C,
	PVR_TA_OL_BASE = 0x124, PVR_TA_ISP_BASE = 0x128, PVR_TA_OL_LIMIT = 0x12C, PVR_TA_ISP_LIMIT = 0x130,
	PVR_TA_NEXT_OPB = 0x134, PVR_TA_ITP_CURRENT = 0x138, PVR_TA_GLOB_TILE_CLIP = 0x13C, PVR_TA_ALLOC_CTRL = 0x140,
	PVR_TA_LIST_INIT = 0x144, PVR_TA_YUV_TEX_BASE = 0x148, PVR_TA_YUV_TEX_CTRL = 0x14C, PVR_TA_YUV_TEX_CNT = 0x150,
	PVR_TA_LIST_CONT = 0x160, PVR_TA_NEXT_OPB_INIT = 0x164,
	PVR_FOG_TABLE = 0x200, PVR_TA_OL_POINTERS = 0x600, PVR_PALETTE = 0x1000,
};

#define HOLLY_SB(H, r) ((H)->sb[(r) >> 2])
#define HOLLY_PVR(H, r) ((H)->pvr[(r) >> 2])
// The same as the tile accelerator and a scene's walk see them (the thread they may be on has its own)
#define HOLLY_TPVR(H, r) (HOLLY_TA_REGS(H)[(r) >> 2])

// ---- The video RAM

// Its two 4 MB banks: the 64-bit path (H'04000000) alternates between them a word at a time, the 32-bit
// path (H'05000000) has bank 0's then bank 1's. VRAM is kept as the 64-bit path sees it; this is where
// a 32-bit path offset is.
// (A NAOMI's 16 MB is two such 8 MB halves: bit 23 picks the half as it is.)
static inline uint32_t hollyVram32(uint32_t a) {
	return ((a & 0x3FFFFC) << 1) | ((a >> 20) & 4) | (a & 0xFF800003);
}

// ---- The interrupt controller

// The level on the CPU's IRL pins: 6, 4 or 2 for the highest level whose masks let a status bit
// through (SB_IML6*, SB_IML4*, SB_IML2* against SB_ISTNRM, SB_ISTEXT and SB_ISTERR), 0 for none.
static void hollyUpdateIrl(struct Holly* H) {
	uint32_t nrm = HOLLY_SB(H, SB_ISTNRM), ext = HOLLY_SB(H, SB_ISTEXT), err = HOLLY_SB(H, SB_ISTERR);
	unsigned level = 0;
	for (unsigned i = 0; i < 3 && !level; ++i) {
		uint32_t m = SB_IML6NRM - 0x10 * i;
		if ((nrm & HOLLY_SB(H, m)) | (ext & HOLLY_SB(H, m + 4)) | (err & HOLLY_SB(H, m + 8)) | (H->nrmB & H->imlB[i])) {
			level = 6 - 2 * i;
		}
	}
	HOLLY_IRL(H, level);
}

static void hollyRaise(struct Holly* H, unsigned source) {
	HOLLY_SB(H, SB_ISTNRM + 4 * (source >> 8)) |= 1u << (source & 31);
	if (H->naomi2 && !(source >> 8)) {
		H->nrmB |= 1u << (source & 31);
	}
	hollyUpdateIrl(H);
}

// An external source (SB_ISTEXT) follows its device's line: set while the device asks, cleared at the
// device, not by writing the register.
static inline void hollyExternal(struct Holly* H, unsigned source, bool asserted) {
	uint32_t bit = 1u << (source & 31);
	HOLLY_SB(H, SB_ISTEXT) = asserted ? HOLLY_SB(H, SB_ISTEXT) | bit : HOLLY_SB(H, SB_ISTEXT) & ~bit;
	hollyUpdateIrl(H);
}

// ---- The SPG

// A line in the SPG's clocks (the CPU's times 27): SPG_LOAD.hcount + 1 clocks of the video clock, 27 MHz
// with FB_R_CTRL.vclk_div set and 13.5 MHz with it clear.
static uint64_t hollyLineLength(const struct Holly* H) {
	uint32_t pixels = (HOLLY_PVR(H, PVR_SPG_LOAD) & 0x3FF) + 1;
	return (uint64_t) pixels * ((HOLLY_PVR(H, PVR_FB_R_CTRL) >> 23) & 1 ? 200 : 400);
}

// The lines in the field: SPG_LOAD.vcount + 1, shared between the two fields when interlaced (263 and
// 262 of NTSC's 525). docs/OPEN.md 11.
static uint32_t hollyFieldLines(const struct Holly* H) {
	uint32_t lines = ((HOLLY_PVR(H, PVR_SPG_LOAD) >> 16) & 0x3FF) + 1;
	if (HOLLY_PVR(H, PVR_SPG_CONTROL) & 0x10) {
		return H->field ? lines / 2 : lines - lines / 2;
	}
	return lines;
}

static inline uint64_t hollyClockOf(uint64_t spgClock) {
	return (spgClock + 26) / 27;
}

static void hollySchedule(struct Holly* H) {
	uint64_t next = hollyClockOf(H->lineStart + hollyLineLength(H));
	for (unsigned i = 0; i < HOLLY_EVENT_COUNT; ++i) {
		next = H->eventAt[i] < next ? H->eventAt[i] : next;
	}
	H->nextEvent = next;
	HOLLY_SCHEDULE(H);
}

static void hollyAt(struct Holly* H, unsigned event, uint64_t clock) {
	H->eventAt[event] = clock;
	hollySchedule(H);
}

#include "ta.inc"
#include "core.inc"

static void hollyMapleStart(struct Holly* H);

// A line begins: the interrupts set for it. SPG_VBLANK_INT's two lines (vblank-in in bits 0-9,
// vblank-out in 16-25) and SPG_HBLANK_INT's (its line in bits 0-9; bits 12-13: 0 that line only, 1
// every that many lines, 2 every line) count lines in the field.
static void hollyLine(struct Holly* H) {
	H->lineStart += hollyLineLength(H);
	if (++H->line >= hollyFieldLines(H)) {
		H->line = 0;
		H->field = HOLLY_PVR(H, PVR_SPG_CONTROL) & 0x10 ? H->field ^ 1 : 0;
		++H->fields;
	}
	if (H->gunLatch >> 31 && H->line == ((H->gunLatch >> 16) & 0x3FF)) {
		HOLLY_PVR(H, PVR_SPG_TRIGGER_POS) = H->gunLatch & 0x03FF03FF;
		H->gunLatch = 0;
	}
	uint32_t vint = HOLLY_PVR(H, PVR_SPG_VBLANK_INT), hint = HOLLY_PVR(H, PVR_SPG_HBLANK_INT);
	if (H->line == (vint & 0x3FF)) {
		hollyRaise(H, HOLLY_INT_VBLANK_IN);
		// SB_MDTSEL bit 0: the Maple DMA starts at vblank-in (docs/OPEN.md 18)
		if (HOLLY_SB(H, SB_MDTSEL) & 1) {
			hollyMapleStart(H);
		}
	}
	if (H->line == ((vint >> 16) & 0x3FF)) {
		hollyRaise(H, HOLLY_INT_VBLANK_OUT);
	}
	uint32_t compare = hint & 0x3FF;
	switch ((hint >> 12) & 3) {
	case 0:
		if (H->line == compare) {
			hollyRaise(H, HOLLY_INT_HBLANK_IN);
		}
		break;
	case 1:
		if (compare && H->line % compare == 0) {
			hollyRaise(H, HOLLY_INT_HBLANK_IN);
		}
		break;
	case 2: hollyRaise(H, HOLLY_INT_HBLANK_IN); break;
	}
}

// SPG_STATUS: the line (bits 0-9), the field (10), blanking (11), hsync (12), vsync (13). Blanking is
// SPG_VBLANK's lines (from bits 0-9 to bits 16-25) or SPG_HBLANK's clocks in the line (likewise); in
// interlaced modes SPG_VBLANK counts both fields' lines (docs/OPEN.md 11). The sync bits are those
// intervals too until SPG_WIDTH's widths are known to mean more.
static uint32_t hollySpgStatus(const struct Holly* H) {
	uint64_t at = HOLLY_NOW(H) * 27;
	uint32_t x = at > H->lineStart ? (uint32_t) ((at - H->lineStart) / (hollyLineLength(H) / ((HOLLY_PVR(H, PVR_SPG_LOAD) & 0x3FF) + 1))) : 0;
	bool interlaced = HOLLY_PVR(H, PVR_SPG_CONTROL) & 0x10;
	uint32_t y = interlaced ? H->line * 2 + H->field : H->line;
	uint32_t vb = HOLLY_PVR(H, PVR_SPG_VBLANK), hb = HOLLY_PVR(H, PVR_SPG_HBLANK);
	uint32_t vbStart = vb & 0x3FF, vbEnd = (vb >> 16) & 0x3FF, hbStart = hb & 0x3FF, hbEnd = (hb >> 16) & 0x3FF;
	bool vblank = vbStart <= vbEnd ? y >= vbStart && y < vbEnd : y >= vbStart || y < vbEnd;
	bool hblank = hbStart <= hbEnd ? x >= hbStart && x < hbEnd : x >= hbStart || x < hbEnd;
	return H->line | (uint32_t) H->field << 10 | (uint32_t) (vblank || hblank) << 11 | (uint32_t) hblank << 12 | (uint32_t) vblank << 13;
}

// ---- Events

// The ch2 DMA's end: the transfer itself (done here, at its end, all at once), the registers moved on,
// and its interrupt.
static void hollyCh2End(struct Holly* H) {
	HOLLY_CH2_DMA(H);
	uint32_t destination = HOLLY_SB(H, SB_C2DSTAT);
	if ((destination & 0x01000000) != 0) {
		// the texture paths count up; the tile accelerator's FIFO stays where it is
		HOLLY_SB(H, SB_C2DSTAT) = ((destination + HOLLY_SB(H, SB_C2DLEN)) & 0x03FFFFE0) | 0x10000000;
	}
	HOLLY_SB(H, SB_C2DLEN) = 0;
	HOLLY_SB(H, SB_C2DST) = 0;
	hollyRaise(H, HOLLY_INT_CH2_DMA);
}

// The PVR DMA's end, timed as the ch2 DMA's: the transfer, done here all at once, the registers moved
// on, and its interrupt. While the CPU's DMA controller can't take it, it waits as it is.
static void hollyPvrDmaEnd(struct Holly* H) {
	if (!HOLLY_PVR_DMA(H)) {
		return;
	}
	uint32_t length = HOLLY_SB(H, SB_PDLEN);
	HOLLY_SB(H, SB_PDSTAPD) = HOLLY_SB(H, SB_PDSTAP) + length;
	HOLLY_SB(H, SB_PDSTARD) = HOLLY_SB(H, SB_PDSTAR) + length;
	HOLLY_SB(H, SB_PDLEND) = length;
	HOLLY_SB(H, SB_PDST) = 0;
	hollyRaise(H, HOLLY_INT_PVR_DMA);
}

// The sort DMA's end: its blocks went to the tile accelerator at its start; now its interrupt.
static void hollySortDmaEnd(struct Holly* H) {
	HOLLY_SB(H, SB_SDST) = 0;
	hollyRaise(H, HOLLY_INT_SORT_DMA);
}

// The Maple DMA: its list is sent and the replies written at its start, and it ends when the bus would
// be done (src/maple/maple.inc).
static void hollyMapleStart(struct Holly* H) {
	if ((HOLLY_SB(H, SB_MDEN) & 1) && !(HOLLY_SB(H, SB_MDST) & 1)) {
		HOLLY_SB(H, SB_MDST) = 1;
		hollyAt(H, HOLLY_EVENT_MAPLE_DMA, HOLLY_NOW(H) + HOLLY_MAPLE_DMA(H));
	}
}

static void hollyMapleEnd(struct Holly* H) {
	HOLLY_SB(H, SB_MDST) = 0;
	hollyRaise(H, HOLLY_INT_MAPLE_DMA);
}

// The G2 DMA (KallistiOS's g2dma.c): a channel's SB_ADST written 1 with its SB_ADEN set starts it;
// the machine moves SB_ADLEN's bytes between system memory (SB_ADSTAR) and the G2 bus (SB_ADSTAG), the
// way SB_ADDIR says (0: to the G2 bus), all at once. At its end SB_ADST is 0, the counters have moved
// on, SB_ADEN is cleared if SB_ADLEN's bit 31 asked for that, and the channel's interrupt comes.
static void hollyG2Start(struct Holly* H, unsigned c) {
	uint32_t base = SB_ADSTAG + c * SB_G2_CHANNEL;
	if (!(HOLLY_SB(H, base + SB_G2_EN) & 1) || (HOLLY_SB(H, base + SB_G2_ST) & 1)) {
		return;
	}
	HOLLY_SB(H, base + SB_G2_ST) = 1;
	hollyAt(H, HOLLY_EVENT_G2_DMA + c, HOLLY_NOW(H) + HOLLY_G2_DMA(H, c));
}

static void hollyG2End(struct Holly* H, unsigned c) {
	uint32_t base = SB_ADSTAG + c * SB_G2_CHANNEL, counters = SB_ADSTAGD + 0x10 * c;
	uint32_t length = HOLLY_SB(H, base + SB_G2_LEN) & 0x01FFFFE0;
	HOLLY_SB(H, counters) = HOLLY_SB(H, base + SB_G2_STAG) + length;
	HOLLY_SB(H, counters + 4) = HOLLY_SB(H, base + SB_G2_STAR) + length;
	HOLLY_SB(H, counters + 8) = 0;
	HOLLY_SB(H, base + SB_G2_ST) = 0;
	if (HOLLY_SB(H, base + SB_G2_LEN) >> 31) {
		HOLLY_SB(H, base + SB_G2_EN) = 0;
	}
	hollyRaise(H, HOLLY_INT_AICA_DMA + c);
}

// A render's end: the ISP, the TSP and the video's end-of-render interrupts. Nothing is drawn yet.
static void hollyRenderEnd(struct Holly* H) {
	hollyRaise(H, HOLLY_INT_RENDER_ISP);
	hollyRaise(H, HOLLY_INT_RENDER_TSP);
	hollyRaise(H, HOLLY_INT_RENDER_VIDEO);
}

// The GD-DMA (the manual's 2.6.3, and SB_GDAPRO's and SB_GDST's descriptions): SB_GDST started with
// SB_GDEN set takes SB_GDSTAR, SB_GDLEN (0: 32 MB) and SB_GDDIR as they are then, and moves the drive's
// data there as its reads bring it, a burst of 32 bytes at a time, a last burst's spare bytes zeros;
// then SB_GDST is 0 again and the end's interrupt comes (SB_GDEN stays set). Into system memory it goes
// only within SB_GDAPRO's range: started outside it, it doesn't start (an illegal address error), and
// running out of it, it stops there (an overrun error); either clears SB_GDEN. Writing 0 to SB_GDEN
// stops it, without the interrupt. From memory to the drive (SB_GDDIR 0) nothing is moved and it ends
// at once (docs/OPEN.md 13).

// Whether the GD-DMA may write at a physical address: system memory (area 3) within SB_GDAPRO's range
// (its bits 14-8 the first MB, bits 6-0 the last, as address bits 26-20)
static bool hollyGdAllowed(const struct Holly* H, uint32_t a) {
	if (((a >> 26) & 7) != 3) {
		return true;
	}
	uint32_t pro = HOLLY_SB(H, SB_GDAPRO), mb = (a >> 20) & 0x7F;
	return mb >= ((pro >> 8) & 0x7F) && mb <= (pro & 0x7F);
}

static void hollyGdStop(struct Holly* H, unsigned error) {
	HOLLY_SB(H, SB_GDST) = 0;
	HOLLY_SB(H, SB_GDEN) = 0;
	hollyRaise(H, error);
}

static void hollyGdStart(struct Holly* H) {
	if (!(HOLLY_SB(H, SB_GDEN) & 1) || (HOLLY_SB(H, SB_GDST) & 1)) {
		return;
	}
	uint32_t start = HOLLY_SB(H, SB_GDSTAR);
	H->gdLength = HOLLY_SB(H, SB_GDLEN) ? HOLLY_SB(H, SB_GDLEN) : 0x02000000;
	HOLLY_SB(H, SB_GDSTARD) = start;
	HOLLY_SB(H, SB_GDLEND) = 0;
	if (!hollyGdAllowed(H, start)) {
		hollyGdStop(H, HOLLY_INT_GD_DMA_ILLEGAL);
		return;
	}
	HOLLY_SB(H, SB_GDST) = 1;
	if (!(HOLLY_SB(H, SB_GDDIR) & 1)) {
		HOLLY_SB(H, SB_GDST) = 0;
		hollyRaise(H, HOLLY_INT_GD_DMA);
		return;
	}
	HOLLY_GD_DMA(H);
}

// How many more bytes the GD-DMA takes now (0 when it isn't under way), and where they go
static uint32_t hollyGdWants(const struct Holly* H, uint32_t* address) {
	*address = HOLLY_SB(H, SB_GDSTARD);
	return HOLLY_SB(H, SB_GDST) & 1 ? H->gdLength - HOLLY_SB(H, SB_GDLEND) : 0;
}

// The machine has moved n bytes to the address hollyGdWants() gave: false when the next would go out
// of SB_GDAPRO's range (it has stopped with its overrun error). At its length's end it pads its last
// burst (the machine writes padding zeros from the address it gives) and ends.
static bool hollyGdMoved(struct Holly* H, uint32_t n, uint32_t* padFrom, uint32_t* padding) {
	uint32_t a = HOLLY_SB(H, SB_GDSTARD) + n;
	HOLLY_SB(H, SB_GDSTARD) = a;
	HOLLY_SB(H, SB_GDLEND) += n;
	*padding = 0;
	if (HOLLY_SB(H, SB_GDLEND) >= H->gdLength) {
		*padFrom = a;
		*padding = (32 - (a & 31)) & 31;
		HOLLY_SB(H, SB_GDSTARD) = a + *padding;
		HOLLY_SB(H, SB_GDST) = 0;
		hollyRaise(H, HOLLY_INT_GD_DMA);
		return true;
	}
	if (!hollyGdAllowed(H, a)) {
		hollyGdStop(H, HOLLY_INT_GD_DMA_OVERRUN);
		return false;
	}
	return true;
}

static void hollyEvents(struct Holly* H) {
	uint64_t at = HOLLY_NOW(H);
	while (hollyClockOf(H->lineStart + hollyLineLength(H)) <= at) {
		hollyLine(H);
	}
	for (unsigned i = 0; i < HOLLY_EVENT_COUNT; ++i) {
		if (H->eventAt[i] <= at) {
			H->eventAt[i] = HOLLY_NEVER;
			switch (i) {
			case HOLLY_EVENT_CH2_DMA: hollyCh2End(H); break;
			case HOLLY_EVENT_MAPLE_DMA: hollyMapleEnd(H); break;
			case HOLLY_EVENT_RENDER: hollyRenderEnd(H); break;
			case HOLLY_EVENT_PVR_DMA: hollyPvrDmaEnd(H); break;
			case HOLLY_EVENT_SORT_DMA: hollySortDmaEnd(H); break;
			default: hollyG2End(H, i - HOLLY_EVENT_G2_DMA); break;
			}
		}
	}
	hollySchedule(H);
}

// ---- Reset

// Power-on values: the identity registers as the chip reads them back (SB_SBREV H'0B, SB_G2ID H'12,
// ID H'17FD11DB, REVISION H'11: Holly 2.42's, from the System Architecture manual's §1.4, §8.4.2 and
// Table 9-1; MAME gives the same), the DMA protection registers open as far as their keys go (the
// manual's top H'7F and bottom 0), and NTSC's 240-line timing in the SPG until the BIOS sets its own.
static void hollyReset(struct Holly* H) {
	memset(H->sb, 0, sizeof(H->sb));
	memset(H->pvr, 0, sizeof(H->pvr));
	memset(H->vram, 0, (size_t) H->vramMask + 1);
	HOLLY_SB(H, SB_C2DSTAT) = 0x10000000;
	HOLLY_SB(H, SB_SDSTAW) = HOLLY_SB(H, SB_SDBAAW) = 0x08000000;
	HOLLY_SB(H, SB_TFREM) = 8;
	HOLLY_SB(H, SB_SBREV) = 0x0B;
	HOLLY_SB(H, SB_G1SYSM) = 1;
	HOLLY_SB(H, SB_G2ID) = 0x12;
	HOLLY_SB(H, SB_PDAPRO) = HOLLY_SB(H, SB_GDAPRO) = 0x7F00;
	HOLLY_PVR(H, PVR_ID) = 0x17FD11DB;
	HOLLY_PVR(H, PVR_REVISION) = 0x11;
	HOLLY_PVR(H, PVR_SPG_LOAD) = 262u << 16 | 857;
	// the manual's defaults: the samples at the pixels' centres, the scaler at 1, punch-through's alpha
	// reference 1.0, the translucent cache 0x100 vertices and punch-through's chunks 0x200
	HOLLY_PVR(H, PVR_HALF_OFFSET) = 7;
	HOLLY_PVR(H, PVR_SCALER_CTL) = 0x400;
	HOLLY_PVR(H, PVR_PT_ALPHA_REF) = 0xFF;
	HOLLY_PVR(H, PVR_ISP_FEED_CFG) = 0x100 << 14 | 0x200 << 4;
	HOLLY_PVR(H, PVR_SPG_VBLANK_INT) = 21u << 16 | 260;
	H->nrmB = 0;
	memset(H->imlB, 0, sizeof(H->imlB));
	H->lineStart = HOLLY_NOW(H) * 27;
	H->line = 0;
	H->field = 0;
	H->gunLatch = 0;
	for (unsigned i = 0; i < HOLLY_EVENT_COUNT; ++i) {
		H->eventAt[i] = HOLLY_NEVER;
	}
	hollyTaReset(H);
	hollyUpdateIrl(H);
	hollySchedule(H);
}

// ---- The system block's registers

// Which bits of each register keep what is written (0: not a register we know; the machine counts
// those accesses). From the fields of each register in Sega's System Architecture manual, §8.4.1;
// a register that is only read or only written is kept whole. docs/OPEN.md 12 lists where the manual
// changed what was here before.
static uint32_t hollySbBits(uint32_t r) {
	if (r >= SB_ADSTAG && r < SB_ADSTAG + 4 * SB_G2_CHANNEL) {
		static const uint32_t g2[8] = { 0x1FFFFFE0, 0x1FFFFFE0, 0x81FFFFE0, 1, 7, 1, 1, 1 };
		return g2[(r & 0x1F) >> 2];
	}
	if (r >= SB_ADSTAGD && r < SB_ADSTAGD + 0x40 && (r & 0xF) != 0xC) {
		return 0xFFFFFFFF;  // the channels' counters (read only)
	}
	switch (r) {
	case SB_C2DSTAT: return 0x03FFFFE0;
	case SB_C2DLEN: return 0x00FFFFE0;
	case SB_SDSTAW:
	case SB_SDBAAW: return 0x07FFFFE0;
	case SB_C2DST:
	case SB_SDST:
	case SB_SDWLT:
	case SB_SDLAS:
	case SB_DBREQM:
	case SB_LMMODE0:
	case SB_LMMODE1:
	case SB_MDTSEL:
	case SB_MDEN:
	case SB_MDST:
	case SB_MMSEL:
	case SB_GDDIR:
	case SB_GDEN:
	case SB_GDST:
	case SB_PDDIR:
	case SB_PDTSEL:
	case SB_PDEN:
	case SB_PDST: return 1;
	case SB_BAVLWC: return 0x1F;
	case SB_C2DPRYC: return 0xF;
	case SB_C2DMAXL: return 3;
	case SB_RBSPLT: return 0x80000000;
	case SB_ISTNRM: return 0x003FFFFF;  // (bits 31 and 30, read only, are SB_ISTERR and SB_ISTEXT)
	case SB_ISTERR: return 0x9FFFFFFF;  // (bits 30 and 29 reserved)
	case SB_IML2NRM:
	case SB_IML4NRM:
	case SB_IML6NRM:
	case SB_PDTNRM:
	case SB_G2DTNRM: return 0x003FFFFF;
	case SB_IML2EXT:
	case SB_IML4EXT:
	case SB_IML6EXT:
	case SB_PDTEXT:
	case SB_G2DTEXT: return 0xF;
	case SB_IML2ERR:
	case SB_IML4ERR:
	case SB_IML6ERR: return 0xFFFFFFFF;
	case SB_MDSTAR:
	case SB_GDSTAR: return 0x1FFFFFE0;
	case SB_PDSTAP:
	case SB_PDSTAR: return 0x0FFFFFE0;
	case SB_MSYS: return 0xFFFF130F;
	case SB_GDLEN: return 0x01FFFFFF;
	case SB_PDLEN: return 0x00FFFFE0;
	case SB_G2DSTO:
	case SB_G2TRTO: return 0xFFF;
	case SB_G2MDMTO:
	case SB_G2MDMW: return 0xFF;
	// read only, or write only
	case SB_TFREM:
	case SB_FFST:
	case SB_SFRES:
	case SB_SBREV:
	case SB_ISTEXT:
	case SB_MST:
	case SB_MSHTCL:
	case SB_MDAPRO:
	case SB_MTXDAD:
	case SB_MRXDAD:
	case SB_MRXDBD:
	case SB_G1RRC:
	case SB_G1RWC:
	case SB_G1FRC:
	case SB_G1FWC:
	case SB_G1CRC:
	case SB_G1CWC:
	case SB_G1GDRC:
	case SB_G1GDWC:
	case SB_G1SYSM:
	case SB_G1CRDYC:
	case SB_GDAPRO:
	case SB_GDUNLOCK:  // (not in the manual: the BIOS writes it; MAME's dccons_m.cpp calls it SB_SECUR_EADR)
	case SB_GDSTARD:
	case SB_GDLEND:
	case SB_G2ID:
	case SB_G2APRO:
	case SB_PDAPRO:
	case SB_PDSTAPD:
	case SB_PDSTARD:
	case SB_PDLEND: return 0xFFFFFFFF;
	// written as 0 by the BIOS, and not in the manual
	case 0x0A4:
	case 0x0AC:
	case 0x10A0:
	case 0x10A4:
	case 0x10A8:
	case 0x10AC:
	case 0x10B0:
	case 0x10B4:
	case 0x10B8: return 0xFFFFFFFF;
	}
	return 0;
}

// r is the offset from H'005F6800, a word's; false for an address we don't know.
static bool hollySbRead(struct Holly* H, uint32_t r, uint32_t* v) {
	if (!hollySbBits(r)) {
		return false;
	}
	switch (r) {
	case SB_ISTNRM: {
		// bits 30 and 31: SB_ISTEXT and SB_ISTERR have something set
		uint32_t nrm = HOLLY_SB(H, SB_ISTNRM) & 0x3FFFFFFF;
		*v = nrm | (HOLLY_SB(H, SB_ISTEXT) ? 1u << 30 : 0) | (HOLLY_SB(H, SB_ISTERR) ? 1u << 31 : 0);
		return true;
	}
	case SB_FFST: *v = 0; return true;  // every FIFO empty: the writes they hold are done at once
	case SB_SFRES:
	case SB_MSHTCL:
	case SB_MDAPRO:
	case SB_G1RRC:
	case SB_G1RWC:
	case SB_G1FRC:
	case SB_G1FWC:
	case SB_G1CRC:
	case SB_G1CWC:
	case SB_G1GDRC:
	case SB_G1GDWC:
	case SB_G1CRDYC:
	case SB_GDAPRO:
	case SB_GDUNLOCK:
	case SB_G2APRO:
	case SB_PDAPRO: *v = 0; return true;  // write only
	}
	*v = H->sb[r >> 2];
	return true;
}

static bool hollySbWrite(struct Holly* H, uint32_t r, uint32_t v) {
	uint32_t bits = hollySbBits(r);
	if (!bits) {
		return false;
	}
	switch (r) {
	case SB_ISTNRM:
	case SB_ISTERR:
		// a 1 clears the bit
		H->sb[r >> 2] &= ~(v & bits);
		hollyUpdateIrl(H);
		return true;
	case SB_IML2NRM:
	case SB_IML2EXT:
	case SB_IML2ERR:
	case SB_IML4NRM:
	case SB_IML4EXT:
	case SB_IML4ERR:
	case SB_IML6NRM:
	case SB_IML6EXT:
	case SB_IML6ERR:
		H->sb[r >> 2] = v & bits;
		hollyUpdateIrl(H);
		return true;
	case SB_SFRES:
		if ((v & 0xFFFF) == 0x7611) {
			HOLLY_SYSTEM_RESET(H);
		}
		return true;
	case SB_C2DSTAT: H->sb[r >> 2] = (v & bits) | 0x10000000; return true;
	case SB_C2DST:
		// a start: the transfer takes a quarter of a clock a byte (32 bytes in 4 clocks of the 100 MHz,
		// 64-bit bus), and ends with its interrupt. docs/OPEN.md 16.
		if ((v & 1) && !(H->sb[r >> 2] & 1)) {
			H->sb[r >> 2] = 1;
			hollyAt(H, HOLLY_EVENT_CH2_DMA, HOLLY_NOW(H) + HOLLY_SB(H, SB_C2DLEN) / 4 + 16);
		}
		return true;
	case SB_SDST:
		// a start: the blocks are sent now, and it ends as long after as the ch2 DMA would take for them
		if ((v & 1) && !(H->sb[r >> 2] & 1)) {
			H->sb[r >> 2] = 1;
			hollyAt(H, HOLLY_EVENT_SORT_DMA, HOLLY_NOW(H) + HOLLY_SORT_DMA(H) / 4 + 16);
		}
		return true;
	case SB_PDST:
		// a start, when enabled (by the CPU's write: SB_PDTSEL's other trigger isn't wired here)
		if ((v & 1) && !(H->sb[r >> 2] & 1) && (HOLLY_SB(H, SB_PDEN) & 1)) {
			H->sb[r >> 2] = 1;
			hollyAt(H, HOLLY_EVENT_PVR_DMA, HOLLY_NOW(H) + HOLLY_SB(H, SB_PDLEN) / 4 + 16);
		}
		return true;
	case SB_MDST:
		// a start, when SB_MDEN allows it; a 0 doesn't stop one under way
		if (v & 1) {
			hollyMapleStart(H);
		}
		return true;
	case SB_GDST:
		// a start, when SB_GDEN allows it; a 0 is ignored
		if (v & 1) {
			hollyGdStart(H);
		}
		return true;
	case SB_ADSTAG + SB_G2_ST:
	case SB_ADSTAG + SB_G2_CHANNEL + SB_G2_ST:
	case SB_ADSTAG + 2 * SB_G2_CHANNEL + SB_G2_ST:
	case SB_ADSTAG + 3 * SB_G2_CHANNEL + SB_G2_ST:
		// a start, when the channel's SB_ADEN allows it; a 0 is ignored
		if (v & 1) {
			hollyG2Start(H, (r - SB_ADSTAG) / SB_G2_CHANNEL);
		}
		return true;
	case SB_GDEN:
		// 0 stops a GD-DMA under way
		H->sb[r >> 2] = v & 1;
		if (!(v & 1)) {
			HOLLY_SB(H, SB_GDST) = 0;
		}
		return true;
	case SB_GDAPRO:
		// the range changes only with the key H'8843 in the upper 16 bits
		if ((v >> 16) == 0x8843) {
			H->sb[r >> 2] = v & 0x7F7F;
		}
		return true;
	case SB_SDSTAW:
	case SB_SDBAAW: H->sb[r >> 2] = (v & bits) | 0x08000000; return true;
	case SB_TFREM:
	case SB_FFST:
	case SB_SBREV:
	case SB_ISTEXT:
	case SB_MST:
	case SB_MTXDAD:
	case SB_MRXDAD:
	case SB_MRXDBD:
	case SB_G1SYSM:
	case SB_GDSTARD:
	case SB_GDLEND:
	case SB_G2ID:
	case SB_PDSTAPD:
	case SB_PDSTARD:
	case SB_PDLEND: return true;  // read only
	case SB_MDAPRO:
	case SB_G2APRO:
	case SB_PDAPRO:
		// the other DMA protection registers: written with a key in the upper 16 bits (Maple's H'6155,
		// G2's H'4659, per KallistiOS); the range they set isn't checked yet
		H->sb[r >> 2] = v & 0xFFFF;
		return true;
	}
	if (r >= SB_ADSTAGD && r < SB_ADSTAGD + 0x40) {
		return true;  // read only
	}
	H->sb[r >> 2] = v & bits;
	return true;
}

// ---- The PowerVR2's registers

// r is the offset from H'005F8000, a word's.
static bool hollyPvrRead(struct Holly* H, uint32_t r, uint32_t* v) {
	if (r == PVR_TA_NEXT_OPB || r == PVR_TA_ITP_CURRENT || (r >= PVR_TA_OL_POINTERS && r < PVR_TA_OL_POINTERS + 4 * HOLLY_TILES)) {
		*v = HOLLY_TA_READ(H, r);
		return true;
	}
	switch (r) {
	case PVR_SPG_STATUS: *v = hollySpgStatus(H); return true;
	case PVR_STARTRENDER: *v = 0; return true;
	}
	*v = H->pvr[r >> 2];
	return true;
}

// SOFTRESET's bit 0, TA_LIST_INIT's or TA_LIST_CONT's strobe
static void hollyTaStrobe(struct Holly* H, uint32_t r) {
	if (r == PVR_SOFTRESET) {
		hollyTaReset(H);
	} else {
		hollyTaInit(H, r == PVR_TA_LIST_CONT);
	}
}

static bool hollyPvrWrite(struct Holly* H, uint32_t r, uint32_t v) {
	if (r == PVR_PARAM_BASE || r == PVR_REGION_BASE || (r >= PVR_FPU_SHAD_SCALE && r <= PVR_ISP_FEED_CFG) ||
	    (r >= PVR_TA_OL_BASE && r <= PVR_TA_ALLOC_CTRL && r != PVR_TA_NEXT_OPB && r != PVR_TA_ITP_CURRENT) || r == PVR_TA_NEXT_OPB_INIT) {
		HOLLY_TA_REG(H, r, v);
	}
	switch (r) {
	case PVR_ID:
	case PVR_REVISION:
	case PVR_SPG_STATUS:
	case PVR_SPG_TRIGGER_POS:
	case PVR_FB_C_SOF:
	case PVR_TA_NEXT_OPB:
	case PVR_TA_ITP_CURRENT:
	case PVR_TA_YUV_TEX_CNT: return true;  // read only
	case PVR_STARTRENDER:
		// a render, drawn at once; its end comes after a fixed time (docs/OPEN.md 16)
		HOLLY_RENDER(H);
		hollyAt(H, HOLLY_EVENT_RENDER, HOLLY_NOW(H) + HOLLY_RENDER_CLOCKS);
		return true;
	case PVR_SOFTRESET:
		// bit 0 resets the tile accelerator (bit 1 the renderer, which keeps nothing between renders)
		H->pvr[r >> 2] = v & 7;
		if (v & 1) {
			HOLLY_TA_STROBE(H, r);
		}
		return true;
	case PVR_TA_LIST_INIT:
		// a strobe: it reads 0 again at once (the NAOMI 2's BIOS checks it has)
		H->pvr[r >> 2] = 0;
		if (v & 0x80000000) {
			HOLLY_TA_STROBE(H, r);
		}
		return true;
	case PVR_TA_YUV_TEX_BASE:
	case PVR_TA_YUV_TEX_CTRL:
		// (the converter begins a picture)
		H->pvr[r >> 2] = v & (r == PVR_TA_YUV_TEX_BASE ? 0xFFFFF8 : 0x01013F3F);
		taYuvStart(H);
		return true;
	case PVR_TA_LIST_CONT:
		H->pvr[r >> 2] = v & 0x80000000;
		if (v & 0x80000000) {
			HOLLY_TA_STROBE(H, r);
		}
		return true;
	case PVR_SPG_LOAD:
	case PVR_SPG_CONTROL:
	case PVR_FB_R_CTRL: {
		// the line's length may change: the current line keeps its start
		H->pvr[r >> 2] = v;
		uint32_t lines = hollyFieldLines(H);
		if (H->line >= lines) {
			H->line = lines - 1;
		}
		hollySchedule(H);
		return true;
	}
	}
	if (r >= PVR_TA_OL_POINTERS && r < PVR_TA_OL_POINTERS + 4 * HOLLY_TILES) {
		return true;  // read only
	}
	H->pvr[r >> 2] = v;
	return true;
}
