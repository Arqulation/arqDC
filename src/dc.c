/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#define _POSIX_C_SOURCE 200809L  // localtime_r
#define _DEFAULT_SOURCE          // syscall
#define _DARWIN_C_SOURCE         // MAP_ANONYMOUS, on macOS

#include "dc.h"
#include "board/romset.h"
#include "jit/jit.h"
#include "miniz.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "arqDC keeps the Dreamcast's memory as it is, little-endian: it builds for little-endian hosts"
#endif

#define DC_OF(S) ((struct DC*) (S))

// An access counted in a table of DC_UNMAPPED_KEPT (unmapped[] or io[])
static void dcTally(struct DCUnmapped* table, uint32_t* kept, uint32_t* count, uint32_t a, unsigned size, bool write) {
	++*count;
	uint32_t i = ((a * 0x9E3779B1u) ^ size ^ (uint32_t) write << 4) >> 20;
	for (uint32_t probes = 0; probes < DC_UNMAPPED_KEPT; ++probes, i = (i + 1) & (DC_UNMAPPED_KEPT - 1)) {
		struct DCUnmapped* u = &table[i];
		if (!u->count) {
			if (*kept * 4 < DC_UNMAPPED_KEPT * 3) {  // up to three quarters full
				*u = (struct DCUnmapped) { a, (uint8_t) size, write, 1 };
				++*kept;
			}
			return;
		}
		if (u->address == a && u->size == size && u->write == write) {
			++u->count;
			return;
		}
	}
}

static void dcUnmapped(struct DC* dc, uint32_t a, unsigned size, bool write) {
	dcTally(dc->unmapped, &dc->unmappedKept, &dc->unmappedCount, a, size, write);
}

#define DC_OF_HOLLY(H) ((struct DC*) ((char*) (H) - offsetof(struct DC, holly)))
#define DC_OF_AICA(A) ((struct DC*) ((char*) (A) - offsetof(struct DC, aica)))
#define DC_OF_GDROM(G) ((struct DC*) ((char*) (G) - offsetof(struct DC, gdrom)))
static inline void sh4SetIrl(struct SH4* S, unsigned level);
static inline void sh4StopBy(struct SH4* S, uint64_t clock);

// The latest the CPU runs before the machine has something to do: Holly's next event, the AICA's or the
// drive's, or the end of the frame.
static void dcSchedule(struct DC* dc) {
	uint64_t next = dc->holly.nextEvent < dc->aica.nextEvent ? dc->holly.nextEvent : dc->aica.nextEvent;
	next = dc->gdrom.nextEvent < next ? dc->gdrom.nextEvent : next;
	dc->nextEvent = next;
	sh4StopBy(&dc->cpu, next < dc->limit ? next : dc->limit);
}

#define HOLLY_NOW(H) (DC_OF_HOLLY(H)->cpu.cycles)
#define HOLLY_IRL(H, level) sh4SetIrl(&DC_OF_HOLLY(H)->cpu, level)
#define HOLLY_SCHEDULE(H) dcSchedule(DC_OF_HOLLY(H))
#define HOLLY_SYSTEM_RESET(H) (DC_OF_HOLLY(H)->resetPending = true)
#define HOLLY_CH2_DMA(H) dcCh2Dma(DC_OF_HOLLY(H))
#define HOLLY_PVR_DMA(H) dcPvrDma(DC_OF_HOLLY(H))
static bool dcPvrDma(struct DC* dc);
#define HOLLY_SORT_DMA(H) dcSortDma(DC_OF_HOLLY(H))
static uint32_t dcSortDma(struct DC* dc);
static void dcCh2Dma(struct DC* dc);
#define HOLLY_MAPLE_DMA(H) dcMapleDma(DC_OF_HOLLY(H))
static uint64_t dcMapleDma(struct DC* dc);
#define HOLLY_RENDER(H) dcRender(DC_OF_HOLLY(H))
static void dcRender(struct DC* dc);
static void dcRenderLeft(struct DC* dc, unsigned at);
static void dcSkipStill(struct DC* dc);
static inline void dcVramWritten(struct DC* dc, uint32_t at);
// The tile accelerator on a thread of its own (dcSetTaThread()): what it is given, waiting for it, and
// the interrupts it raises
static bool dcTaFeed(struct DC* dc, const uint32_t* block);
static void dcTaSync(struct DC* dc);
static uint32_t dcTaRead(struct DC* dc, uint32_t r);
static void dcTaRaise(struct DC* dc, unsigned source);
#define HOLLY_TA_FEED(H, block) (DC_OF_HOLLY(H)->taThread && dcTaFeed(DC_OF_HOLLY(H), block))
#define HOLLY_TA_READ(H, r) dcTaRead(DC_OF_HOLLY(H), r)
struct TaLater;
static inline struct TaLater* dcTaLater(struct DC* dc);
#define HOLLY_TA_LATER(H) dcTaLater(DC_OF_HOLLY(H))
#define HOLLY_TA_RAISE(H, source) dcTaRaise(DC_OF_HOLLY(H), source)
static void dcTaReg(struct DC* dc, uint32_t r, uint32_t v);
static void dcTaStrobe(struct DC* dc, uint32_t r);
#define HOLLY_TA_REG(H, r, v) dcTaReg(DC_OF_HOLLY(H), r, v)
#define HOLLY_TA_STROBE(H, r) (dcSkipOver(DC_OF_HOLLY(H), r), dcTaStrobe(DC_OF_HOLLY(H), r))
static void dcSkipOver(struct DC* dc, uint32_t r);
static void dcSkipForget(struct DC* dc);
#define HOLLY_TA_REGS(H) (DC_OF_HOLLY(H)->taRegs)
#define HOLLY_VRAM_WRITTEN(H, at) dcVramWritten(DC_OF_HOLLY(H), at)
// Words that follow each other on the 32-bit path (offsets, in one bank) about to be written, all told at once: false
// when it isn't so simple, and each has to be
static inline bool dcVramRowWritten(struct DC* dc, uint32_t first, uint32_t last);
#define HOLLY_VRAM_ROW_WRITTEN(H, first, last) dcVramRowWritten(DC_OF_HOLLY(H), first, last)
#define HOLLY_TA_RUNS(H) (&DC_OF_HOLLY(H)->taRuns)
#define HOLLY_GD_DMA(H) dcGdDma(DC_OF_HOLLY(H))
static void dcGdDma(struct DC* dc);
#define HOLLY_G2_DMA(H, c) dcG2Dma(DC_OF_HOLLY(H), c)
static uint64_t dcG2Dma(struct DC* dc, unsigned channel);
#include "holly/holly.inc"
#include "holly/ta-thread.inc"
#include "holly/core-thread.inc"

// The video RAM's byte at at (a 64-bit path offset) written: the textures a renderer on the GPU made from
// its page go, and so does a tile accelerator's run whose lists it is in
static inline void dcVramWritten(struct DC* dc, uint32_t at) {
	at &= dc->holly.vramMask;
	dc->core.written[at >> 12] = dc->core.renders;
	if (!dc->taThread || dcTaWritten(dc, at)) {
		hollyTaRunsWritten(&dc->taRuns, at);
	}
}

static inline bool dcVramRowWritten(struct DC* dc, uint32_t first, uint32_t last) {
	if ((dc->taThread && !dcTaRowApart(dc, first, last)) || !hollyTaRunsApart(&dc->taRuns, first, last)) {
		return false;
	}
	for (uint32_t page = hollyVram32(first) >> 12; page <= hollyVram32(last) >> 12; ++page) {
		dc->core.written[page] = dc->core.renders;
	}
	return true;
}
#define AICA_NOW(A) (DC_OF_AICA(A)->cpu.cycles)
#define AICA_HZ DC_CPU_HZ
#define AICA_SCHEDULE(A) dcSchedule(DC_OF_AICA(A))
// (the sound side on a thread of its own: aica/aica-thread.inc)
static void dcSoundInt(struct DC* dc, bool on);
static void dcSoundSync(struct DC* dc);
static unsigned dcSoundPost(struct DC* dc, uint64_t until);
#define AICA_MAIN_INT(A, on) dcSoundInt(DC_OF_AICA(A), on)
#define AICA_SYNC(A) dcSoundSync(DC_OF_AICA(A))
#define AICA_POST(A, until) dcSoundPost(DC_OF_AICA(A), until)
#define AICA_CDDA(A, clock, lr) dcCdda(DC_OF_AICA(A), clock, lr)
#define AICA_MIDI_OUT(A, byte) dcMidiOut(DC_OF_AICA(A), byte)
static void dcCdda(struct DC* dc, uint64_t clock, int16_t lr[2]);
static void dcMidiOut(struct DC* dc, uint8_t byte);
static bool dcArmRun(struct AICA* A, uint64_t stop);
static void dcArmJumped(struct AICA* A);
static void dcAicaWritten(struct AICA* A, uint32_t at, unsigned size);
static void dcArmRegStored(struct AICA* A);
#define AICA_ARM_RUN(A, stop) dcArmRun(A, stop)
#define AICA_ARM_JUMPED(A) dcArmJumped(A)
#define AICA_RAM_WRITTEN(A, at, size) dcAicaWritten(A, at, size)
#define AICA_ARM_REG_STORED(A) dcArmRegStored(A)
static bool dcDspRun(struct AICA* A, uint32_t ringMask, uint32_t base);
static void dcDspDecoded(struct AICA* A);
#define AICA_NO_EFFECTS(A) (DC_OF_AICA(A)->noEffects)
#define AICA_DSP_RUN(A, ringMask, base) dcDspRun(A, ringMask, base)
#define AICA_DSP_DECODED(A) dcDspDecoded(A)
#include "aica/aica.inc"
#include "aica/armjit.inc"
#define AICA_ARM_WORDS(A) (DC_OF_AICA(A)->armJit ? (const uint32_t*) DC_OF_AICA(A)->armJit->words : NULL)
#include "aica/dspjit.inc"

// The ARM from blocks while the recompiler is on
static bool dcArmRun(struct AICA* A, uint64_t stop) {
	struct DC* dc = DC_OF_AICA(A);
	if (!dc->jit) {
		return false;
	}
	if (!dc->armJit) {
		dc->armJit = aicaJitCreate();
		if (!dc->armJit) {
			return false;
		}
		aicaJitCodeStart(dc->armJit, A);
	}
	return aicaJitRun(dc->armJit, A, stop);
}

static void dcArmJumped(struct AICA* A) {
	struct AicaJit* J = DC_OF_AICA(A)->armJit;
	if (J && J->running) {
		J->jumped = true;
	}
}

static inline void dcAicaWritten(struct AICA* A, uint32_t at, unsigned size) {
	aicaJitCheck(DC_OF_AICA(A)->armJit, at, size);
}

// The DSP's program from host code while the recompiler is on
static bool dcDspRun(struct AICA* A, uint32_t ringMask, uint32_t base) {
	struct DC* dc = DC_OF_AICA(A);
	if (!dc->jit) {
		return false;
	}
	if (!dc->dspJit) {
		dc->dspJit = aicaDspJitCreate();
	}
	return aicaDspJitRun(dc->dspJit, A, ringMask, base);
}

static void dcDspDecoded(struct AICA* A) {
	aicaDspJitChanged(DC_OF_AICA(A)->dspJit);
}

static void dcArmRegStored(struct AICA* A) {
	struct AicaJit* J = DC_OF_AICA(A)->armJit;
	if (J && J->running) {
		J->leave = true;
	}
}
#define GDROM_NOW(G) (DC_OF_GDROM(G)->cpu.cycles)
#define GDROM_HZ DC_CPU_HZ
#define GDROM_SCHEDULE(G) dcSchedule(DC_OF_GDROM(G))
#define GDROM_INTRQ(G, asserted) hollyExternal(&DC_OF_GDROM(G)->holly, HOLLY_INT_GDROM, asserted)
#define GDROM_READ(G, fad, sector) dcDiscRead(DC_OF_GDROM(G), fad, sector)
#define GDROM_EXPECT(G, fad) dcDiscRead(DC_OF_GDROM(G), fad, NULL)
#define GDROM_DMA(G) dcGdDma(DC_OF_GDROM(G))
#define GDROM_PACKET(G) (DC_OF_GDROM(G)->packetTrace ? DC_OF_GDROM(G)->packetTrace(DC_OF_GDROM(G), (G)->packet) : (void) 0)
static inline bool dcDiscRead(struct DC* dc, uint32_t fad, uint8_t* sector) {
	return dc->discRead && dc->discRead(dc->discUser, fad, sector);
}
#include "gdrom/gdrom.inc"
#include "aica/aica-thread.inc"
#include "flash/flash.inc"
#include "board/board.inc"
static uint64_t dcSerialByte(const struct DC* dc);
#include "board/hopper.inc"
#include "board/kartcards.inc"
static inline uint32_t dcRead(struct DC* dc, uint32_t a, unsigned size);
#include "board/elan.inc"

// The console reads or writes video RAM where a render is still only on the GPU: all such renders written
// there first
static __attribute__((noinline, cold)) void dcFetchDrawn(struct DC* dc) {
	if (dc->rendererFetch) {
		// (a game that does so again and again wants the real picture; once may only be it clearing the memory)
		if (dc->core.renders - dc->skip.fetched < 120) {
			dc->skip.keep = 600;
		}
		dc->skip.fetched = dc->core.renders;
		dc->rendererFetch(dc->rendererUser, dc);
	}
	// (what is left had no picture any more)
	for (uint32_t i = 0; i < sizeof(dc->drawn); ++i) {
		dc->drawn[i] &= 2;
	}
}

// Where a physical address (29 bits) lands in the machine's memory, or NULL for a register or what
// isn't there. Area 0 (its upper half a copy of the lower) holds the boot ROM, the flash, the registers
// and the sound RAM (H'00800000-H'00FFFFFF, which goes through the AICA, for its ARM to catch up
// first), then the G2 bus's expansion devices (H'01000000-H'01FFFFFF: none here, so nothing answers,
// as on a NAOMI that isn't linked to other boards); area 1 the video RAM by its two paths; area 3 the
// RAM, mirrored.
static inline uint8_t* dcMemory(struct DC* dc, uint32_t a, bool write) {
	switch (a >> 26) {
	case 0:
		a &= 0x01FFFFFF;
		if (a < 0x00200000) {
			return write ? NULL : dc->bios + a;
		}
		if (a < 0x00220000) {
			if (dc->system != DC_SYSTEM_DREAMCAST) {
				// an arcade board's battery-backed RAM (NAOMI's 32 KB, repeated)
				return dc->flash + ((a - 0x00200000) & (dc->system == DC_SYSTEM_ATOMISWAVE ? DC_FLASH_SIZE - 1 : 0x7FFF));
			}
			// read as it is until a command asks for something else; written through its commands
			return write || !flashReadsArray(&dc->flashChip, dc->flash, dc->cpu.cycles) ? NULL : dc->flash + (a - 0x00200000);
		}
		return NULL;
	case 1: {
		uint32_t offset = a & dc->holly.vramMask;
		// (H'06000000 on: the NAOMI 2's second CLX2's own, elsewhere the same)
		uint8_t* vram = (a & 0x02000000) && dc->holly.vramB ? dc->holly.vramB : dc->holly.vram;
		bool path32 = (a >> 24) & 1;
		uint32_t at = path32 ? offset : (offset & 0x800000) | (offset & 4) << 20 | ((offset >> 1) & 0x3FFFFC);
		if (dc->skip.ready && dc->skip.here[at >> 11] && vram == dc->holly.vram) {
			dcRenderLeft(dc, dc->skip.here[at >> 11] - 1);  // (to be read, or written over)
		}
		if (dc->drawn[at >> 11] == 1 && vram == dc->holly.vram) {
			dcFetchDrawn(dc);
		}
		return vram + (path32 ? hollyVram32(offset) : offset);
	}
	case 2:
		// the NAOMI 2's Elan's RAM
		return dc->elanRam && (a & 0x02000000) ? dc->elanRam + (a & (DC_ELAN_RAM_SIZE - 1)) : NULL;
	case 3: return dc->ram + (a & dc->ramMask);
	}
	return NULL;
}

// The registers: a word's value, of which an access of 1 or 2 bytes takes its part. False when nothing
// answers.
// The NAOMI 2's second CLX2's system block and registers (H'025F6800, H'025F8000): its interrupt
// status and masks its own, the rest read as the first's; what's written to it alone, but for those, it
// doesn't need (it draws the same lists as the first).
static bool dcClxBRead(struct DC* dc, uint32_t w, uint32_t* v) {
	struct Holly* H = &dc->holly;
	if (w == 0x005F6800 + SB_ISTNRM) {
		*v = (H->nrmB & 0x3FFFFFFF) | (HOLLY_SB(H, SB_ISTEXT) ? 1u << 30 : 0) | (HOLLY_SB(H, SB_ISTERR) ? 1u << 31 : 0);
		return true;
	}
	for (unsigned i = 0; i < 3; ++i) {
		if (w == 0x005F6800 + SB_IML6NRM - 0x10 * i) {
			*v = H->imlB[i];
			return true;
		}
	}
	return false;
}

static void dcClxBWrite(struct DC* dc, uint32_t w, uint32_t v) {
	struct Holly* H = &dc->holly;
	if (w == 0x005F6800 + SB_ISTNRM) {
		H->nrmB &= ~(v & 0x003FFFFF);
	}
	for (unsigned i = 0; i < 3; ++i) {
		if (w == 0x005F6800 + SB_IML6NRM - 0x10 * i) {
			H->imlB[i] = v & 0x003FFFFF;
		}
	}
	hollyUpdateIrl(H);
}

static bool dcIoRead(struct DC* dc, uint32_t a, uint32_t* v) {
	switch (a >> 26) {
	case 0: {
		uint32_t w = a & 0x01FFFFFC;
		if ((a & 0x02000000) && dc->system == DC_SYSTEM_NAOMI2 && w >= 0x005F6800 && w < 0x005FA000 && dcClxBRead(dc, w, v)) {
			return true;
		}
		if (w >= 0x005F7000 && w < 0x005F7100) {
			// the G1 bus: the GD-ROM drive, or an arcade board's cartridge
			*v = dc->system == DC_SYSTEM_DREAMCAST ? gdromRead(&dc->gdrom, w - 0x005F7000) : boardRead(dc, w - 0x005F7000);
			return true;
		}
		if (w >= 0x00600000 && w < 0x00600800 && dc->system == DC_SYSTEM_ATOMISWAVE) {
			return awIoRead(dc, w - 0x00600000, v);
		}
		if (w >= 0x005F6800 && w < 0x005F8000) {
			return hollySbRead(&dc->holly, w - 0x005F6800, v);
		}
		if (w >= 0x005F8000 && w < 0x005FA000) {
			return hollyPvrRead(&dc->holly, w - 0x005F8000, v);
		}
		if (w >= 0x00800000 && w < 0x01000000) {
			*v = aicaRamRead(&dc->aica, w);
			return true;
		}
		if (w >= 0x00700000 && w < 0x00708000) {
			*v = aicaRead(&dc->aica, w);
			return true;
		}
		if (w >= 0x00710000 && w < 0x0071000C) {
			*v = aicaRtcRead(&dc->aica, w);
			return true;
		}
		return false;
	}
	case 2:
		// the NAOMI 2's area 2: both CLX2s' registers written together, the Elan's registers
		if (dc->system == DC_SYSTEM_NAOMI2) {
			uint32_t w = a & 0x03FFFFFC;
			if (w >= 0x005F6800 && w < 0x005F8000) {
				return hollySbRead(&dc->holly, w - 0x005F6800, v);
			}
			if (w >= 0x005F8000 && w < 0x005FA000) {
				return hollyPvrRead(&dc->holly, w - 0x005F8000, v);
			}
			if (w >= 0x00800000 && w < 0x00800100) {
				*v = elanRead(dc, w);
				return true;
			}
		}
		return false;
	}
	return false;
}

static bool dcIoWrite(struct DC* dc, uint32_t a, unsigned size, uint32_t v) {
	switch (a >> 26) {
	case 0: {
		uint32_t w = a & 0x01FFFFFC;
		if ((a & 0x02000000) && dc->system == DC_SYSTEM_NAOMI2 && w >= 0x005F6800 && w < 0x005FA000) {
			dcClxBWrite(dc, w, v);
			return true;
		}
		if (w >= 0x00200000 && w < 0x00220000) {
			// the flash takes a byte: a wider write gives it its lowest
			flashWrite(&dc->flashChip, dc->flash, (a & 0x01FFFFFF) - 0x00200000, (uint8_t) v, dc->cpu.cycles);
			return true;
		}
		if (w >= 0x00800000 && w < 0x01000000) {
			aicaRamWrite(&dc->aica, a, size, v);
			return true;
		}
		if (w >= 0x00700000 && w < 0x00708000) {
			aicaWrite(&dc->aica, a, size, v);
			return true;
		}
		if (w >= 0x005F7000 && w < 0x005F7100) {
			if (dc->system == DC_SYSTEM_DREAMCAST) {
				gdromWrite(&dc->gdrom, w - 0x005F7000, v);
			} else {
				boardWrite(dc, w - 0x005F7000, v);
			}
			return true;
		}
		if (w >= 0x00600000 && w < 0x00600800 && dc->system == DC_SYSTEM_ATOMISWAVE) {
			awIoWrite(dc, w - 0x00600000, v);
			return true;
		}
		// the other registers take a word; a smaller write lands in its place in it
		uint32_t shift = (a & 3) * 8, old = 0;
		if (size < 4 && dcIoRead(dc, a, &old)) {
			uint32_t mask = (size == 1 ? 0xFFu : 0xFFFFu) << shift;
			v = (old & ~mask) | ((v << shift) & mask);
		}
		if (w >= 0x005F6800 && w < 0x005F8000) {
			return hollySbWrite(&dc->holly, w - 0x005F6800, v);
		}
		if (w >= 0x005F8000 && w < 0x005FA000) {
			return hollyPvrWrite(&dc->holly, w - 0x005F8000, v);
		}
		if (w >= 0x00710000 && w < 0x0071000C) {
			aicaRtcWrite(&dc->aica, w, v);
			return true;
		}
		return false;
	}
	case 2:
		// the NAOMI 2's area 2: both CLX2s' registers written together, the Elan's registers and its
		// command buffer
		if (dc->system == DC_SYSTEM_NAOMI2) {
			uint32_t w = a & 0x03FFFFFC;
			if (w >= 0x005F6800 && w < 0x005F8000) {
				dcClxBWrite(dc, w & 0x01FFFFFC, v);
				return hollySbWrite(&dc->holly, w - 0x005F6800, v);
			}
			if (w >= 0x005F8000 && w < 0x005FA000) {
				return hollyPvrWrite(&dc->holly, w - 0x005F8000, v);
			}
			if (w >= 0x00800000 && w < 0x00800100) {
				elanWrite(dc, w, v);
				return true;
			}
			if (w >= 0x01000000 && w < 0x02000000) {
				elanCommandWrite(dc, w, v);
				return true;
			}
		}
		return false;
	case 4:
		// the tile accelerator's area: its FIFO, the YUV converter, the paths to texture memory
		hollyTaWrite(&dc->holly, a, size, v);
		return true;
	}
	return false;
}

static inline uint32_t dcRead(struct DC* dc, uint32_t a, unsigned size) {
	const uint8_t* p = dcMemory(dc, a, false);
	uint32_t v = 0;
	if (p) {
		memcpy(&v, p, size);
		return v;
	}
	uint32_t flash = (a & 0x01FFFFFF) - 0x00200000;
	if (a >> 26 == 0 && flash < DC_FLASH_SIZE) {
		// the flash's codes or status: its toggle bits count the access once
		for (unsigned i = 0; i < size; ++i) {
			v |= (uint32_t) flashRead(&dc->flashChip, dc->flash, (flash + i) & (DC_FLASH_SIZE - 1), dc->cpu.cycles, i == 0) << (8 * i);
		}
		return v;
	}
	if (!dcIoRead(dc, a, &v)) {
		dcUnmapped(dc, a, size, false);
		return 0;
	}
	if (dc->ioWatch) {
		dcTally(dc->io, &dc->ioKept, &dc->ioCount, a, size, false);
	}
	if (size < 4) {
		v = (v >> ((a & 3) * 8)) & (size == 1 ? 0xFFu : 0xFFFFu);
	}
	return v;
}

// Blocks decoded from RAM that is written, and all of them (sh4/blocks.inc)
static void blocksWritten(struct DC* dc, uint32_t address, uint32_t size);
static void blocksFlush(struct DC* dc);
static void blocksDeinit(struct DC* dc);
// What a loop looked at for a wait does (the same)
static void blockWaitSaw(struct DC* dc, uint32_t address, unsigned size, uint32_t value);
static void blockWaitOther(struct DC* dc);

static inline void dcWrite(struct DC* dc, uint32_t a, unsigned size, uint32_t v) {
	uint8_t* p = dcMemory(dc, a, true);
	if (p) {
		memcpy(p, &v, size);
		// a write into RAM that compiled code was made from, or into the video RAM that a renderer on the
		// GPU may have made a texture from
		if ((a >> 26) == 3 && dc->ramCode[(a & dc->ramMask) >> 2]) {
			if (dc->blocks) {
				blocksWritten(dc, a, size);
			} else {
				jitCodeWritten(dc, a, (int) size);
			}
		} else if ((a >> 26) == 1) {
			// (not the NAOMI 2's second CLX2's, which no texture is made from)
			uint8_t* B = dc->holly.vramB;
			if (!B || p < B || p >= B + HOLLY_VRAM_MAX) {
				dcVramWritten(dc, (uint32_t) (p - dc->holly.vram));
			}
		} else if ((a >> 26) == 0) {
			// an arcade board's battery-backed RAM: for the frontend to save
			dc->flashChip.changed = true;
		}
	} else if (!dcIoWrite(dc, a, size, v)) {
		dcUnmapped(dc, a, size, true);
	} else if (dc->ioWatch) {
		dcTally(dc->io, &dc->ioKept, &dc->ioCount, a, size, true);
	}
}

// The CPU's data accesses, which the recompiler watches while it goes round a loop to see whether it
// waits.
static inline uint32_t dcCpuRead(struct DC* dc, uint32_t a, unsigned size) {
	uint32_t v = dcRead(dc, a, size);
	if (dc->idleProbing) {
		dc->blocks ? blockWaitSaw(dc, a, size, v) : jitIdleRead(dc, a, (int) size, v);
	}
	return v;
}

static inline void dcCpuWrite(struct DC* dc, uint32_t a, unsigned size, uint32_t v) {
	if (dc->idleProbing) {
		dc->blocks ? blockWaitSaw(dc, a, size, v) : jitIdleWrite(dc, a, v, (int) size);
	}
	dcWrite(dc, a, size, v);
}

static inline uint64_t dcRead64(struct DC* dc, uint32_t a) {
	return dcCpuRead(dc, a, 4) | (uint64_t) dcCpuRead(dc, a + 4, 4) << 32;
}

static inline void dcWrite64(struct DC* dc, uint32_t a, uint64_t v) {
	dcCpuWrite(dc, a, 4, (uint32_t) v);
	dcCpuWrite(dc, a + 4, 4, (uint32_t) (v >> 32));
}

// URC (MMUCR's bits 15-10) moved on n times, as each UTLB search moves it (sh4UtlbFind()): up to 63 and
// round to 0, or to 0 on reaching URB when URB isn't 0
static uint32_t dcUrcAfter(uint32_t mmucr, uint32_t n) {
	uint32_t urc = (mmucr >> 10) & 63, urb = (mmucr >> 18) & 63;
	if (!urb) {
		urc = (urc + n) & 63;
	} else if (urc < urb) {
		urc = (urc + n) % urb;
	} else if (n < 64 - urc) {
		urc += n;
	} else {
		urc = (n - (64 - urc)) % urb;
	}
	return (mmucr & ~0xFC00u) | urc << 10;
}

static void dcUtlbCatchUp(struct DC* dc) {
	if (dc->idleProbing && dc->blocks) {
		blockWaitOther(dc);  // (what the TLB has may change before the loop is next met)
	}
	if (dc->utlbSearches) {
		dc->cpu.mmucr = dcUrcAfter(dc->cpu.mmucr, dc->utlbSearches);
		dc->utlbSearches = 0;
	}
}

#define SH4_UTLB_CATCH_UP(S) dcUtlbCatchUp(DC_OF(S))
static void dcTlbChanged(struct DC* dc) {
	memset(&dc->tlbKept, 0, sizeof(dc->tlbKept));
	if (dc->jit) {
		jitTlbChanged(dc);
	}
}

#define SH4_TLB_CHANGED(S) dcTlbChanged(DC_OF(S))
#define SH4_TLB_KEPT(S) (&DC_OF(S)->tlbKept)
#define SH4_FETCH(S, a) ((uint16_t) dcRead(DC_OF(S), a, 2))
#define SH4_READ8(S, a) dcCpuRead(DC_OF(S), a, 1)
#define SH4_READ16(S, a) dcCpuRead(DC_OF(S), a, 2)
#define SH4_READ32(S, a) dcCpuRead(DC_OF(S), a, 4)
#define SH4_READ64(S, a) dcRead64(DC_OF(S), a)
#define SH4_WRITE8(S, a, v) dcCpuWrite(DC_OF(S), a, 1, v)
#define SH4_WRITE16(S, a, v) dcCpuWrite(DC_OF(S), a, 2, v)
#define SH4_WRITE32(S, a, v) dcCpuWrite(DC_OF(S), a, 4, v)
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
	uint16_t pins = (uint16_t) (0xFCFC | dc->cable << 8 | pair * 3);
	if (dc->system == DC_SYSTEM_NAOMI || dc->system == DC_SYSTEM_NAOMI2) {
		// the main board's EEPROM's data on pin 4
		pins = (uint16_t) ((pins & ~0x10u) | (dc->board.mainEeprom.out ? 0x10 : 0));
	}
	return pins;
}

// The NAOMI's main board's EEPROM on port A: chip select pin 5, clock 2, data in 3
static inline void dcPortAWritten(struct DC* dc) {
	if (dc->system == DC_SYSTEM_NAOMI || dc->system == DC_SYSTEM_NAOMI2) {
		uint16_t v = dc->cpu.pdtra;
		eeprom93Lines(&dc->board.mainEeprom, v & 0x20, v & 0x04, v & 0x08);
	}
}

// The CPU's serial port receiving what an arcade board's device on it has sent (struct BoardSerial):
// the bytes come one after another at the line's rate, the first at the queue's clock

// A byte's time on the line in CPU clocks: a start bit, 7 or 8 data bits, a parity bit or none, 1 or
// 2 stop bits, each 32 x (SCBRR2 + 1) x 4^CKS peripheral clocks (16.3.2), 4 CPU clocks each
static uint64_t dcSerialByte(const struct DC* dc) {
	unsigned smr = dc->cpu.scsmr2;
	unsigned bits = 1 + ((smr & 0x40) ? 7 : 8) + ((smr & 0x20) ? 1 : 0) + ((smr & 0x08) ? 2 : 1);
	return (uint64_t) bits * 32u * (dc->cpu.scbrr2 + 1u) * (1u << (2 * (smr & 3))) * 4u;
}

static inline unsigned dcSerialWaiting(struct DC* dc) {
	const struct BoardSerial* Q = &dc->board.serial;
	if (dc->system == DC_SYSTEM_DREAMCAST || !Q->count || dc->cpu.cycles < Q->at) {
		return 0;
	}
	uint64_t arrived = 1 + (dc->cpu.cycles - Q->at) / dcSerialByte(dc);
	return arrived < Q->count ? (unsigned) arrived : Q->count;
}

// When the line turns quiet: 15 bit times (1.5 bytes' worth) after the last byte reached the SCIF
static inline uint64_t dcSerialQuiet(struct DC* dc) {
	const struct BoardSerial* Q = &dc->board.serial;
	uint64_t byte = dcSerialByte(dc);
	return Q->at + (Q->count ? Q->count - 1u : 0u) * byte + byte * 3 / 2;
}

static inline bool dcSerialIdle(struct DC* dc) {
	return dc->system == DC_SYSTEM_DREAMCAST || !dc->board.serial.count || dc->cpu.cycles >= dcSerialQuiet(dc);
}

static inline uint64_t dcSerialNext(struct DC* dc) {
	unsigned arrived = dcSerialWaiting(dc);
	const struct BoardSerial* Q = &dc->board.serial;
	if (dc->system == DC_SYSTEM_DREAMCAST || !Q->count) {
		return UINT64_MAX;
	}
	if (arrived < Q->count) {
		return Q->at + arrived * dcSerialByte(dc);
	}
	uint64_t quiet = dcSerialQuiet(dc);
	return dc->cpu.cycles < quiet ? quiet : UINT64_MAX;
}

static inline uint8_t dcSerialIn(struct DC* dc) {
	struct BoardSerial* Q = &dc->board.serial;
	if (!dcSerialWaiting(dc)) {
		return 0;
	}
	uint8_t v = Q->queue[Q->head];
	Q->head = (uint16_t) ((Q->head + 1) % BOARD_SERIAL_QUEUE);
	--Q->count;
	Q->at += dcSerialByte(dc);
	return v;
}

static inline void dcSerialOut(struct DC* dc, uint8_t byte) {
	if (dc->board.kart.present == KART_CRP1231BR) {
		sanwaByte(dc, byte);
	} else if (dc->board.kart.present) {
		kartByte(dc, byte);
	} else {
		hopperByte(dc, byte);
	}
	if (dc->serialLength == DC_SERIAL_KEPT) {
		memmove(dc->serial, dc->serial + 1, DC_SERIAL_KEPT - 1);
		--dc->serialLength;
	}
	dc->serial[dc->serialLength++] = (char) byte;
}

// The ch2 DMA: the CPU's DMA channel 2 reads RAM from its SAR2 and Holly takes it to SB_C2DSTAT, 32 bytes
// at a time; then channel 2 has moved on as if it had counted the transfer out (SAR2 past it, DMATCR2
// at 0, CHCR2.TE set), which asks for its end interrupt (DMTE2) when CHCR2.IE is set.
static void sh4UpdateInterrupts(struct SH4* S);
static void dcCh2Dma(struct DC* dc) {
	struct SH4* S = &dc->cpu;
	uint32_t source = S->sar[2], destination = HOLLY_SB(&dc->holly, SB_C2DSTAT), length = HOLLY_SB(&dc->holly, SB_C2DLEN);
	for (uint32_t i = 0; i < length; i += 32) {
		uint32_t block[8], from = (source + i) & 0x1FFFFFFF;
		if (from >> 26 == 3 && !(from & 3) && (from & dc->ramMask) + 32 <= dc->ramMask + 1) {
			memcpy(block, dc->ram + (from & dc->ramMask), 32);
		} else {
			for (unsigned k = 0; k < 8; ++k) {
				block[k] = dcRead(dc, (from + 4 * k) & 0x1FFFFFFF, 4);
			}
		}
		hollyTaInput(&dc->holly, (destination & 0x01000000) ? destination + i : destination, block);
	}
	S->sar[2] = source + length;
	S->dmatcr[2] = 0;
	S->chcr[2] |= 2;
	sh4UpdateInterrupts(S);
}

// The PVR DMA: the CPU's DMA channel 0 moves SB_PDLEN bytes, 32 at a time, from system memory to the
// PowerVR's side (texture memory or the tile accelerator's area, as a store queue's burst goes) or back,
// as SB_PDDIR says; then channel 0 has moved on as if it had counted the transfer out. Nothing moves
// while DMAOR doesn't let the controller run (DME clear, or NMIF or AE set).
static void dcSqBurst(struct DC* dc, uint32_t a, const uint32_t* data);
static bool dcPvrDma(struct DC* dc) {
	struct SH4* S = &dc->cpu;
	if ((S->dmaor & 7) != 1) {
		return false;
	}
	const struct Holly* H = &dc->holly;
	uint32_t system = HOLLY_SB(H, SB_PDSTAR) & 0x1FFFFFE0, pvr = HOLLY_SB(H, SB_PDSTAP) & 0x1FFFFFE0;
	uint32_t length = HOLLY_SB(H, SB_PDLEN) & 0x00FFFFE0;
	bool toSystem = HOLLY_SB(H, SB_PDDIR) & 1;
	for (uint32_t i = 0; i < length; i += 32) {
		uint32_t block[8];
		for (unsigned k = 0; k < 8; ++k) {
			block[k] = dcRead(dc, (toSystem ? pvr : system) + i + 4 * k, 4);
		}
		if (toSystem) {
			for (unsigned k = 0; k < 8; ++k) {
				dcWrite(dc, system + i + 4 * k, 4, block[k]);
			}
		} else {
			dcSqBurst(dc, pvr + i, block);
		}
	}
	S->sar[0] = system + length;
	S->dmatcr[0] = 0;
	S->chcr[0] |= 2;
	sh4UpdateInterrupts(S);
	return true;
}

// The sort DMA: the link table at SB_SDSTAW (16- or 32-bit entries, SB_SDWLT) gives a block's link
// (times 32 with SB_SDLAS, else its low 5 bits cleared), an offset from SB_SDBAAW. The block's own words
// at +H'18 and +H'1C give its length in 32-byte units and the next link: 1 to take the table's next
// entry, 2 to end. SB_SDDIV counts the entries taken. Bounded at 16 MB sent, for a table that loops.
static uint32_t dcSortDma(struct DC* dc) {
	struct Holly* H = &dc->holly;
	uint32_t table = HOLLY_SB(H, SB_SDSTAW), base = HOLLY_SB(H, SB_SDBAAW), moved = 0;
	bool wide = HOLLY_SB(H, SB_SDWLT) & 1, shift = HOLLY_SB(H, SB_SDLAS) & 1;
	uint32_t index = 0;
	uint32_t link = wide ? dcRead(dc, table, 4) : dcRead(dc, table, 2);
	++index;
	while (link != 2 && moved < 0x1000000) {
		uint32_t block = (base + (shift ? link << 5 : link & ~31u)) & 0x1FFFFFE0;
		uint32_t units = dcRead(dc, block + 0x18, 4), next = dcRead(dc, block + 0x1C, 4);
		for (uint32_t i = 0; i < units && moved < 0x1000000; ++i, moved += 32) {
			uint32_t data[8];
			for (unsigned k = 0; k < 8; ++k) {
				data[k] = dcRead(dc, block + 32 * i + 4 * k, 4);
			}
			hollyTaInput(H, 0x10000000, data);
		}
		if (next == 1) {
			next = wide ? dcRead(dc, table + 4 * index, 4) : dcRead(dc, table + 2 * index, 2);
			++index;
		}
		link = next;
		moved += units ? 0 : 32;  // (an empty block still costs its read)
	}
	HOLLY_SB(H, SB_SDDIV) = index;
	return moved;
}

// The GD-DMA's data written from a physical address on, a word at a time (a byte at a time for a part
// word at the end)
static void dcGdWrite(struct DC* dc, uint32_t a, const uint8_t* data, uint32_t n) {
	uint32_t i = 0;
	for (; i + 4 <= n; i += 4) {
		uint32_t v;
		memcpy(&v, data + i, 4);
		dcWrite(dc, (a + i) & 0x1FFFFFFF, 4, v);
	}
	for (; i < n; ++i) {
		dcWrite(dc, (a + i) & 0x1FFFFFFF, 1, data[i]);
	}
}

// The GD-DMA moves what the drive has read, in parts that don't cross a megabyte (SB_GDAPRO's range is
// checked at each), until it has its length or the drive has no more yet.
static void dcGdDma(struct DC* dc) {
	struct Holly* H = &dc->holly;
	uint32_t a, want;
	while ((want = hollyGdWants(H, &a))) {
		uint8_t data[2352];
		uint32_t room = 0x100000 - (a & 0xFFFFF);
		want = want < room ? want : room;
		uint32_t take = want < sizeof(data) ? want : (uint32_t) sizeof(data);
		uint32_t n = dc->system == DC_SYSTEM_DREAMCAST ? gdromDmaTake(&dc->gdrom, data, take) : boardDmaTake(dc, data, take);
		if (!n) {
			return;
		}
		dcGdWrite(dc, a, data, n);
		uint32_t padFrom, padding;
		bool going = hollyGdMoved(H, n, &padFrom, &padding);
		if (padding) {
			static const uint8_t zeros[32];
			dcGdWrite(dc, padFrom, zeros, padding);
		}
		if (!going) {
			return;
		}
	}
}

// A G2 DMA channel's transfer (holly.inc says when): SB_ADLEN's bytes, a word at a time, between
// system memory and the G2 bus (the AICA's sound RAM and registers on channel 0), through the
// machine's bus as the CPU would reach them. It takes the G2 bus's time: 16 bits a word every two of
// its 25 MHz clocks, 8 of the CPU's clocks a byte (docs/OPEN.md 24).
static uint64_t dcG2Dma(struct DC* dc, unsigned channel) {
	const struct Holly* H = &dc->holly;
	uint32_t base = SB_ADSTAG + channel * SB_G2_CHANNEL;
	uint32_t g2 = HOLLY_SB(H, base + SB_G2_STAG) & 0x1FFFFFE0, system = HOLLY_SB(H, base + SB_G2_STAR) & 0x1FFFFFE0;
	uint32_t length = HOLLY_SB(H, base + SB_G2_LEN) & 0x01FFFFE0;
	bool toSystem = HOLLY_SB(H, base + SB_G2_DIR) & 1;
	for (uint32_t i = 0; i < length; i += 4) {
		uint32_t from = (toSystem ? g2 : system) + i, to = (toSystem ? system : g2) + i;
		dcWrite(dc, to & 0x1FFFFFFF, 4, dcRead(dc, from & 0x1FFFFFFF, 4));
	}
	return (uint64_t) length * 8 + 32;
}

// A store queue's 32 bytes: to the tile accelerator's area together, elsewhere a word at a time.
static void dcSqBurst(struct DC* dc, uint32_t a, const uint32_t* data) {
	if ((a >> 26) == 4) {
		hollyTaInput(&dc->holly, a, data);
		return;
	}
	if ((a >> 26) == 3) {
		// RAM no code was compiled from: all at once
		uint64_t code;
		memcpy(&code, dc->ramCode + ((a & dc->ramMask) >> 2), 8);
		if (!code) {
			memcpy(dc->ram + (a & dc->ramMask), data, 32);
			return;
		}
	}
	for (unsigned i = 0; i < 8; ++i) {
		dcWrite(dc, a + 4 * i, 4, data[i]);
	}
}

// The Maple DMA reads its list and writes the replies in RAM, by physical address. A device that
// doesn't answer costs the time SB_MSYS's bits 16-31 give, taken as 20 ns each (docs/OPEN.md 18).
#define DC_OF_MAPLE(M) ((struct DC*) ((char*) (M) - offsetof(struct DC, maple)))

// The NAOMI's MIE on port A: its reply (none without its boot ROM). It is first run up to the CPU's
// clock: a game that sends again at once when the MIE is busy gives it the time it has on the board.
static unsigned cardsFrame(struct DC* dc, unsigned port, const uint32_t* frame, unsigned words, uint32_t* reply);
static inline void sh4SerialArrived(struct SH4* S);

static bool dcMapleExternal(struct DC* dc, unsigned port, const uint32_t* frame, unsigned words, uint32_t* reply, unsigned* out) {
	if (dc->system != DC_SYSTEM_NAOMI && dc->system != DC_SYSTEM_NAOMI2) {
		return false;
	}
	if (port) {
		// a cabinet's card reader/writers on ports B and C
		if (port > 2 || !dc->board.cards.present) {
			return false;
		}
		*out = cardsFrame(dc, port, frame, words, reply);
		return true;
	}
	if (dc->cart.mieRom) {
		mieRun(&dc->board.mie, dc->cart.mieRom, boardInputs(dc), dc->cpu.cycles);
	}
	if (hopperFrame(dc)) {
		sh4SerialArrived(&dc->cpu);
	}
	*out = dc->cart.mieRom ? mieFrame(&dc->board.mie, dc->cart.mieRom, boardInputs(dc), frame, words, reply, 256) : 0;
	return true;
}

static void dcMapleExternalReset(struct DC* dc, unsigned port) {
	if (!port && (dc->system == DC_SYSTEM_NAOMI || dc->system == DC_SYSTEM_NAOMI2)) {
		mieMapleReset(&dc->board.mie);
	}
}
#define MAPLE_EXTERNAL(M, port, frame, words, reply, out) dcMapleExternal(DC_OF_MAPLE(M), port, frame, words, reply, out)
#define MAPLE_EXTERNAL_RESET(M, port) dcMapleExternalReset(DC_OF_MAPLE(M), port)
#define MAPLE_READ(M, a) dcRead(DC_OF_MAPLE(M), (a) & 0x1FFFFFFC, 4)
#define MAPLE_WRITE(M, a, v) dcWrite(DC_OF_MAPLE(M), (a) & 0x1FFFFFFC, 4, v)
#include "maple/maple.inc"
#include "board/cards.inc"

// The light gun: while a gun has the Maple line, its trigger pulled and pointing at the picture, it
// sees the beam go by where it points and Holly latches its HV counter then. The place in the line is
// VO_STARTX's first pixel's plus the gun's x (the picture 640 wide), and the line VO_STARTY's first
// plus its y, halved where a field has half the picture's 480 lines. docs/OPEN.md 18.
static void dcGunLatch(struct DC* dc) {
	struct Holly* H = &dc->holly;
	H->gunLatch = 0;
	if (!dc->maple.seized) {
		return;
	}
	const struct MaplePort* P = &dc->maple.port[dc->maple.seized - 1];
	if (P->device != MAPLE_GUN || !(P->buttons & MAPLE_A) || P->aimX < 0 || P->aimY < 0 || P->aimX >= 640 || P->aimY >= 480) {
		return;
	}
	uint32_t line = (HOLLY_PVR(H, PVR_VO_STARTY) & 0x3FF) + (uint32_t) (hollyFieldLines(H) > 400 ? P->aimY : P->aimY / 2);
	uint32_t place = (HOLLY_PVR(H, PVR_VO_STARTX) & 0x3FF) + (uint32_t) P->aimX;
	H->gunLatch = 0x80000000u | (line & 0x3FF) << 16 | (place & 0x3FF);
}

static uint64_t dcMapleDma(struct DC* dc) {
	uint64_t timeout = (HOLLY_SB(&dc->holly, SB_MSYS) >> 16) * 4ull;
	uint64_t clocks = mapleDma(&dc->maple, HOLLY_SB(&dc->holly, SB_MDSTAR), timeout, dc->cpu.cycles);
	dcGunLatch(dc);
	return clocks;
}

// P4 registers no module of the SH-4 has
#define SH4_IO_READ(S, a, size) (dcUnmapped(DC_OF(S), a, size, false), 0u)
#define SH4_IO_WRITE(S, a, size, v) dcUnmapped(DC_OF(S), a, size, true)
#define SH4_PORT_A(S) dcPortA(DC_OF(S))
#define SH4_PORT_A_WRITTEN(S) dcPortAWritten(DC_OF(S))
#define SH4_SERIAL_OUT(S, byte) dcSerialOut(DC_OF(S), byte)
#define SH4_SERIAL_WAITING(S) dcSerialWaiting(DC_OF(S))
#define SH4_SERIAL_IN(S) dcSerialIn(DC_OF(S))
#define SH4_SERIAL_NEXT(S) dcSerialNext(DC_OF(S))
#define SH4_SERIAL_IDLE(S) dcSerialIdle(DC_OF(S))
#define SH4_SQ_BURST(S, a, data) dcSqBurst(DC_OF(S), a, data)
#define SH4_ON_OTHER(S) (!DC_OF(S)->idleProbing ? (void) 0 : DC_OF(S)->blocks ? blockWaitOther(DC_OF(S)) : jitIdleOther(DC_OF(S)))
#define SH4_LEAN_FLOAT(S) (DC_OF(S)->leanFloat)
#include "sh4/sh4.inc"

#if defined(__linux__) && (defined(__aarch64__) || defined(__x86_64__))
#include "pages.h"

#include <sys/syscall.h>
#include <unistd.h>
#define DC_SHARED 1
#endif

// The machine's struct, zeroed. On Linux it is in shared memory, placed so that RAM starts on a large
// page of the file, for the recompiler to map RAM and the boot ROM into its fast map as well
// (ARQDC_FASTMEM=0: on the heap, with no fast map).
static struct DC* dcAlloc(void) {
#if DC_SHARED
	_Static_assert(offsetof(struct DC, ram) % _Alignof(struct DC) == 0, "RAM can start on a page");
	size_t const PAGE = LARGE_PAGE;
	const char* fast = getenv("ARQDC_FASTMEM");
	int fd = fast && !strcmp(fast, "0") ? -1 : (int) syscall(SYS_memfd_create, "arq_dc", 1u /* MFD_CLOEXEC */);
	if (fd >= 0) {
		size_t offset = (PAGE - offsetof(struct DC, ram) % PAGE) % PAGE;
		size_t size = (offset + sizeof(struct DC) + PAGE - 1) & ~(size_t) (PAGE - 1);
		uint8_t* const at = ftruncate(fd, (off_t) size) ? NULL : mapAligned(size, PROT_NONE);
		void* map = at ? mmap(at, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) : MAP_FAILED;
		if (map != MAP_FAILED) {
			askLargePages(map, size);
			struct DC* dc = (struct DC*) ((uint8_t*) map + offset);
			dc->memFd = fd;
			dc->memOffset = offset;
			dc->memMap = map;
			dc->memSize = size;
			return dc;
		}
		if (at) {
			munmap(at, size);
		}
		close(fd);
	}
#endif
	struct DC* dc = calloc(1, sizeof(*dc));
	if (dc) {
		dc->memFd = -1;
	}
	return dc;
}

struct DC* dcCreate(void) {
	struct DC* dc = dcAlloc();
	if (dc) {
		dc->cable = DC_CABLE_COMPOSITE;
		for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
			dc->maple.port[port].aimX = dc->maple.port[port].aimY = -1;
			for (unsigned i = 0; i < MAPLE_SOCKETS; ++i) {
				mapleVmuStart(&dc->maple.port[port].socket[i].vmu, 0);
			}
		}
		dcSetDevice(dc, 0, MAPLE_CONTROLLER);
		dc->cart.type = -1;
		dc->ramMask = DC_RAM_SIZE - 1;
		dc->holly.vramMask = HOLLY_VRAM_SIZE - 1;
		aicaSetRamSize(&dc->aica, 2 << 20);
		dc->taRegs = dc->holly.pvr;
		dc->taRuns.current = -1;
		dc->taRuns.walk = getenv("ARQDC_SCENEWALK") != NULL;
		dc->taRuns.check = getenv("ARQDC_SCENECHECK") != NULL;
		dcReset(dc);
	}
	return dc;
}

void dcSetSystem(struct DC* dc, int system) {
	bool jit = dc->jit != NULL;
	if (jit) {
		// (its fast memory map and code tables follow the RAM's size)
		dcSetRecompiler(dc, false);
	}
	dc->system = (uint8_t) system;
	bool naomi = system == DC_SYSTEM_NAOMI || system == DC_SYSTEM_NAOMI2;
	dc->ramMask = (naomi ? DC_RAM_MAX : DC_RAM_SIZE) - 1;
	dc->holly.vramMask = (naomi ? HOLLY_VRAM_MAX : HOLLY_VRAM_SIZE) - 1;
	dc->holly.naomi2 = system == DC_SYSTEM_NAOMI2;
	if (system == DC_SYSTEM_NAOMI2 && !dc->elanRam) {
		dc->elanRam = calloc(1, DC_ELAN_RAM_SIZE);
		dc->holly.vramB = calloc(1, HOLLY_VRAM_MAX);
	} else if (system != DC_SYSTEM_NAOMI2) {
		free(dc->elanRam);
		dc->elanRam = NULL;
		free(dc->holly.vramB);
		dc->holly.vramB = NULL;
	}
	aicaSetRamSize(&dc->aica, system == DC_SYSTEM_DREAMCAST ? 2 << 20 : AICA_RAM_MAX);
	dc->aica.midi = system == DC_SYSTEM_NAOMI || system == DC_SYSTEM_NAOMI2;
	if (system == DC_SYSTEM_DREAMCAST) {
		dc->cart = (struct BoardCart) { .type = -1 };
	}
	dcReset(dc);
	if (jit) {
		dcSetRecompiler(dc, true);
	}
}

void dcSetEncoderBoard(struct DC* dc, unsigned kind) {
	dc->board.mie.encoderBoard = (uint8_t) kind;
	dc->board.mie.encAddress = 0xFF;
}

size_t dcKartCardSize(unsigned kind) {
	return kind == KART_CRP1231BR ? 3 * KART_TRACK : KART_TRACK;
}

void dcSetFloorMat(struct DC* dc, bool fitted) {
	dc->board.mie.floorMat = fitted;
}

void dcSetKartCards(struct DC* dc, unsigned kind, const uint8_t* card) {
	struct KartCards* K = &dc->board.kart;
	memset(K, 0, sizeof(*K));
	K->present = (uint8_t) kind;
	if (card && kind) {
		memcpy(K->data, card, dcKartCardSize(kind));
		K->saved = 1;
		// the driving cabinet's player's card is in its reader from the start
		K->inserted = kind == KART_CRP1231BR;
	}
}

const uint8_t* dcKartCard(struct DC* dc, bool* changed) {
	struct KartCards* K = &dc->board.kart;
	if (changed) {
		*changed = K->changed;
		K->changed = 0;
	}
	return K->saved ? K->data : NULL;
}

void dcInsertCart(struct DC* dc, const uint8_t* rom, uint32_t size, int board, uint32_t key, uint32_t id, const uint8_t* mieRom) {
	dc->cart = (struct BoardCart) { rom, size, key, board == BOARD_GD ? BOARD_ROM : board, 0, mieRom, id, board == BOARD_GD };
	boardX76Blank(&dc->board.x76);
	if (board == BOARD_AW) {
		// the MPR area's start, from the header
		dc->cart.mprOffset = awWord(&dc->cart, 0x58 / 2) | (uint32_t) awWord(&dc->cart, 0x5A / 2) << 16;
	}
	boardReset(dc);
	boardEepromFit(dc);
	cardsFit(dc);
	hopperDefaults(&dc->board.hopper);
}

bool dcLoadEeprom(struct DC* dc, int which, const uint8_t* data, size_t size) {
	if (which == 2) {
		if (size != sizeof(dc->board.x76.data)) {
			return false;
		}
		memcpy(dc->board.x76.data, data, size);
		return true;
	}
	struct Eeprom93* E = which ? &dc->board.mie.eeprom : &dc->board.mainEeprom;
	if (size != sizeof(E->data)) {
		return false;
	}
	memcpy(E->data, data, size);
	if (which == 1) {
		boardEepromFit(dc);
	}
	return true;
}

uint8_t* dcEeprom(struct DC* dc, int which, bool* changed) {
	if (which == 2) {
		if (changed) {
			*changed = dc->board.x76.changed;
			dc->board.x76.changed = 0;
		}
		return dc->board.x76.data;
	}
	struct Eeprom93* E = which ? &dc->board.mie.eeprom : &dc->board.mainEeprom;
	if (changed) {
		*changed = E->changed;
		E->changed = 0;
	}
	return E->data;
}

void dcDestroy(struct DC* dc) {
	if (dc) {
		dcSetTaThread(dc, false);
		dcSetSoundThread(dc, false);
		jitDeinit(dc);
		blocksDeinit(dc);
		aicaJitDestroy(dc->armJit);
		aicaDspJitDestroy(dc->dspJit);
		free(dc->elanRam);
		free(dc->holly.vramB);
		renderThreadsEnd(dc);
		free(dc->core.polys);
		free(dc->core.found);
		free(dc->core.screen);
		free(dc->drawnCopy);
		free(dc->scene.polys);
		free(dc->scene.vertices);
		free(dc->scene.seen);
		free(dc->scene.order);
		free(dc->scene.spare);
		for (unsigned l = 0; l < 10; ++l) {
			free(dc->taRuns.run[l].polys);
			free(dc->taRuns.run[l].made.polys);
			free(dc->taRuns.run[l].made.vertices);
		}
#if DC_SHARED
		if (dc->memFd >= 0) {
			int fd = dc->memFd;
			munmap(dc->memMap, dc->memSize);
			close(fd);
			return;
		}
#endif
	}
	free(dc);
}

bool dcLoadBios(struct DC* dc, const uint8_t* data, size_t size) {
	if (size != DC_BIOS_SIZE) {
		return false;
	}
	memcpy(dc->bios, data, size);
	if (dc->blocks) {
		blocksFlush(dc);
	}
	if (dc->jit) {
		jitFlush(dc);
	}
	return true;
}

bool dcLoadFlash(struct DC* dc, const uint8_t* data, size_t size) {
	if (size != DC_FLASH_SIZE) {
		return false;
	}
	memcpy(dc->flash, data, size);
	dc->flashChip.changed = false;
	return true;
}

static const char dcRegionCodes[3][DC_FLASH_REGION_CODE + 1] = { "00000", "00110", "00211" };
static uint16_t dcUserBlockCrc(const uint8_t* b);

static const uint8_t dcOwnRom[] = {
#include "bios/bios.inc"
};

// its font, deflated (tools/mkfont.py), at the place the ROM's font service gives
enum { DC_OWN_FONT = 0x100020, DC_OWN_FONT_SIZE = 288 * 36 + 7078 * 72 + 129 * 128 };
static const uint8_t dcOwnFont[] = {
#include "bios/font.inc"
};

void dcOwnBios(struct DC* dc) {
	memset(dc->bios, 0, DC_BIOS_SIZE);
	memcpy(dc->bios, dcOwnRom, sizeof(dcOwnRom));
	tinfl_decompress_mem_to_mem(dc->bios + DC_OWN_FONT, DC_OWN_FONT_SIZE, dcOwnFont, sizeof(dcOwnFont), 0);
	if (dc->jit) {
		jitFlush(dc);
	}
}

void dcNewFlash(struct DC* dc) {
	enum { SETTINGS = 0x1C000 };
	static const uint32_t parts[] = { 0x00000, 0x10000, SETTINGS };
	uint8_t* f = dc->flash;
	memset(f, 0xFF, DC_FLASH_SIZE);
	// each partition that keeps blocks says so in its first
	for (int i = 0; i < 3; ++i) {
		memcpy(f + parts[i], "KATANA_FLASH____", 16);
		f[parts[i] + 16] = (uint8_t) (4 - i);
		f[parts[i] + 17] = 0;
	}
	// the region, the TV standard and the console's number
	memset(f + DC_FLASH_SYSTEM, ' ', 0x100);
	memcpy(f + DC_FLASH_SYSTEM, dcRegionCodes[DC_REGION_USA], DC_FLASH_REGION_CODE);
	static const uint8_t number[8] = { 0x61, 0x72, 0x71, 0x44, 0x43, 0x00, 0x00, 0x01 };
	memcpy(f + DC_FLASH_SYSTEM + 0x56, number, 8);
	// one block of settings (ID 5): the date it was set, English, stereo, and discs start by themselves
	uint8_t* b = f + SETTINGS + 64;
	b[0] = 5, b[1] = 0;
	for (int i = 0; i < 4; ++i) {
		b[2 + i] = (uint8_t) (dc->aica.rtc >> 8 * i);
	}
	b[7] = 1, b[8] = 0, b[9] = 0;
	uint16_t crc = dcUserBlockCrc(b);
	b[62] = (uint8_t) crc, b[63] = (uint8_t) (crc >> 8);
	f[SETTINGS + 0x3FC0] = 0x7F;
	dc->flashChip.changed = false;
}

// Power-on, or SB_SFRES's reset (which keeps the RAM)
static void dcResetParts(struct DC* dc) {
	dc->resetPending = false;
	dcTaSync(dc);
	dcSoundSync(dc);
	sh4Reset(&dc->cpu);
	aicaReset(&dc->aica);
	aicaJitFlush(dc->armJit);  // (the sound RAM cleared)
	hollyReset(&dc->holly);
	dcTaRegsTaken(dc);
	gdromReset(&dc->gdrom);
	// the video RAM cleared: whatever a renderer made from it is gone
	for (unsigned i = 0; i < HOLLY_VRAM_MAX >> 12; ++i) {
		dc->core.written[i] = dc->core.renders;
	}
	memset(dc->drawn, 0, sizeof(dc->drawn));
	memset(dc->drawnCopyAt, 0, sizeof(dc->drawnCopyAt));
	memset(dc->drawnBack, 0, sizeof(dc->drawnBack));
	memset(dc->drawnLost, 0, sizeof(dc->drawnLost));
	hollyTaRunsDrop(&dc->taRuns);
	dcSkipForget(dc);
}

void dcReset(struct DC* dc) {
	dcTaSync(dc);
	dcSoundSync(dc);  // (its ARM's MIDI goes to an arcade board)
	memset(dc->ram, 0, sizeof(dc->ram));
	if (dc->blocks) {
		blocksFlush(dc);
	}
	if (dc->jit) {
		jitFlush(dc);
		jitForgetRewrites(dc);
	}
	dc->frames = 0;
	dc->limit = SH4_NEVER;
	dc->unmappedCount = dc->unmappedKept = 0;
	memset(dc->unmapped, 0, sizeof(dc->unmapped));
	dc->serialLength = 0;
	mapleReset(&dc->maple);
	flashReset(&dc->flashChip);
	boardReset(dc);
	dcResetParts(dc);
}

// ---- Save states
//
// The tag (its number goes up when the layout changes), then each part's flat state as it stands: the
// CPU, the machine's clocks, Holly with the video RAM, the AICA with its RAM, the drive, Maple with the
// VMUs, the RAM, and the flash with its command state. The VMUs and the flash are in it because the
// program's RAM holds what it read from them: a state that took the RAM back and left a card as it is
// would have the game write a card it no longer knows (and run-ahead, which loads a state every frame,
// would see each frame's saves before it made them). So loading a state takes back what was saved
// since, as on a console's own memory card. Left out: the boot ROM, which a state never changes, and
// what isn't the machine's state (the recompiler's code, the renderer's scratch, what the runner is
// shown).
static const char dcStateTag[8] = "arqDC02";

struct DCStateClocks {
	uint64_t frames, limit, nextEvent;
	uint8_t resetPending;
	// the system (DC_SYSTEM_*): a state loads only into the one it was saved from
	uint8_t system;
	uint8_t spare[6];
};

// The AICA as a state has it: the struct up to its sound RAM, then as much of that as the system has
static size_t dcAicaStateSize(const struct DC* dc) {
	return offsetof(struct AICA, ram) + (size_t) dc->aica.ramMask + 1;
}

// And Holly: up to its video RAM, then the system's share of that
static size_t dcHollyStateSize(const struct DC* dc) {
	return offsetof(struct Holly, vram) + (size_t) dc->holly.vramMask + 1;
}

size_t dcStateSize(const struct DC* dc) {
	return sizeof(dcStateTag) + sizeof(struct SH4) + sizeof(struct DCStateClocks) + dcHollyStateSize(dc) + dcAicaStateSize(dc) +
	       sizeof(struct GDROM) + sizeof(struct Maple) + dc->ramMask + 1 + DC_FLASH_SIZE + sizeof(struct FlashChip) +
	       (dc->system != DC_SYSTEM_DREAMCAST ? sizeof(struct Board) : 0) + (dc->elanRam ? DC_ELAN_RAM_SIZE + HOLLY_VRAM_MAX : 0);
}

static uint8_t* dcPut(uint8_t* p, const void* from, size_t size) {
	memcpy(p, from, size);
	return p + size;
}

static const uint8_t* dcTake(const uint8_t* p, void* to, size_t size) {
	memcpy(to, p, size);
	return p + size;
}

void dcStateSave(const struct DC* dc, void* data) {
	dcTaRegsBack((struct DC*) dc);
	dcSoundSync((struct DC*) dc);
	struct DCStateClocks clocks = { dc->frames, dc->limit, dc->nextEvent, dc->resetPending, dc->system, { 0 } };
	uint8_t* p = dcPut(data, dcStateTag, sizeof(dcStateTag));
	// (with the searches compiled code made counted in URC)
	uint8_t* cpu = p;
	p = dcPut(p, &dc->cpu, sizeof(dc->cpu));
	uint32_t mmucr = dcUrcAfter(dc->cpu.mmucr, dc->utlbSearches);
	memcpy(cpu + offsetof(struct SH4, mmucr), &mmucr, sizeof(mmucr));
	p = dcPut(p, &clocks, sizeof(clocks));
	p = dcPut(p, &dc->holly, dcHollyStateSize(dc));
	// the AICA without what isn't the machine's: the runner's trace and the ARM's decoded instructions
	// (a state loaded decodes them again)
	uint8_t* aica = p;
	p = dcPut(p, &dc->aica, dcAicaStateSize(dc));
	memset(aica + offsetof(struct AICA, regTrace), 0, sizeof(dc->aica.regTrace));
	memset(aica + offsetof(struct AICA, regTraceUser), 0, sizeof(dc->aica.regTraceUser));
	memset(aica + offsetof(struct AICA, armDecoded), 0, sizeof(dc->aica.armDecoded));
	p = dcPut(p, &dc->gdrom, sizeof(dc->gdrom));
	// the VMUs and the flash without what they tell the frontend to write or draw again (a state loaded
	// works that out from what it brings)
	uint8_t* maple = p;
	p = dcPut(p, &dc->maple, sizeof(dc->maple));
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		for (unsigned socket = 0; socket < MAPLE_SOCKETS; ++socket) {
			const struct MapleVmu* V = &dc->maple.port[port].socket[socket].vmu;
			memset(maple + ((const uint8_t*) &V->changed - (const uint8_t*) &dc->maple), 0, sizeof(V->changed));
			memset(maple + ((const uint8_t*) &V->lcdChanged - (const uint8_t*) &dc->maple), 0, sizeof(V->lcdChanged));
		}
	}
	p = dcPut(p, dc->ram, (size_t) dc->ramMask + 1);
	p = dcPut(p, dc->flash, DC_FLASH_SIZE);
	dcPut(p, &dc->flashChip, sizeof(dc->flashChip));
	memset(p + offsetof(struct FlashChip, changed), 0, sizeof(dc->flashChip.changed));
	p += sizeof(dc->flashChip);
	if (dc->system != DC_SYSTEM_DREAMCAST) {
		dcPut(p, &dc->board, sizeof(dc->board));
		memset(p + offsetof(struct Board, mainEeprom.changed), 0, 1);
		memset(p + offsetof(struct Board, mie.eeprom.changed), 0, 1);
		memset(p + offsetof(struct Board, x76.changed), 0, 1);
		p += sizeof(dc->board);
	}
	if (dc->elanRam) {
		p = dcPut(p, dc->elanRam, DC_ELAN_RAM_SIZE);
		dcPut(p, dc->holly.vramB, HOLLY_VRAM_MAX);
	}
}

// A 4 KB page of video RAM holds two 2 KB halves by the 32-bit path, a word of each in turn: a page's halves
// are dcDrawnHalf() and 0x800 on
static uint32_t dcDrawnHalf(uint32_t page) {
	return (page & 0x800) << 1 | (page & 0x7FF);
}

static void dcHalfCopy(uint8_t* to, const uint8_t* from, unsigned half) {
	for (uint32_t at = half * 4; at < 1u << 12; at += 8) {
		memcpy(to + at, from + at, 4);
	}
}

static bool dcHalfDiffers(const uint8_t* a, const uint8_t* b, unsigned half) {
	for (uint32_t at = half * 4; at < 1u << 12; at += 8) {
		if (memcmp(a + at, b + at, 4)) {
			return true;
		}
	}
	return false;
}

// The renders that are only on the GPU into drawnCopy, by way of video RAM, which is then as it was: before
// has it
static bool dcCopyDrawn(struct DC* dc, const uint8_t* before) {
	if (!dc->drawnCopy) {
		dc->drawnCopy = calloc(1, HOLLY_VRAM_MAX);
		if (!dc->drawnCopy) {
			return false;
		}
	}
	uint8_t drawn[sizeof(dc->drawn)];
	uint64_t fetchedAt[sizeof(dc->fetchedAt) / sizeof(dc->fetchedAt[0])];
	memcpy(drawn, dc->drawn, sizeof(drawn));
	memcpy(fetchedAt, dc->fetchedAt, sizeof(fetchedAt));
	unsigned const keep = dc->skip.keep;
	uint32_t const fetched = dc->skip.fetched;
	dcFetchDrawn(dc);
	dc->skip.keep = keep;  // (it isn't the console that reads them)
	dc->skip.fetched = fetched;
	for (uint32_t page = 0; page < (dc->holly.vramMask + 1) >> 12; ++page) {
		uint8_t* now = dc->holly.vram + (page << 12);
		for (uint32_t half = 0, i = dcDrawnHalf(page); half < 2; ++half, i += 0x800) {
			if (drawn[i] == 1) {
				dcHalfCopy(dc->drawnCopy + (page << 12), now, half);
				dc->drawnCopyAt[i] = dc->drawnAt[i] + 1;
			}
		}
		if (memcmp(now, before + (page << 12), 1u << 12)) {
			memcpy(now, before + (page << 12), 1u << 12);
		}
	}
	memcpy(dc->drawn, drawn, sizeof(drawn));
	memcpy(dc->fetchedAt, fetchedAt, sizeof(fetchedAt));
	return true;
}

void dcStateSaveWhole(struct DC* dc, void* data) {
	dcStateSave(dc, data);
	uint8_t* vram = (uint8_t*) data + sizeof(dcStateTag) + sizeof(dc->cpu) + sizeof(struct DCStateClocks) + offsetof(struct Holly, vram);
	bool have = true;
	for (uint32_t i = 0; i < sizeof(dc->drawn) && have; ++i) {
		have = dc->drawn[i] != 1 || dc->drawnCopyAt[i] == dc->drawnAt[i] + 1;
	}
	if (!have && !dcCopyDrawn(dc, vram)) {
		return;
	}
	for (uint32_t page = 0; page < (dc->holly.vramMask + 1) >> 12; ++page) {
		for (uint32_t half = 0, i = dcDrawnHalf(page); half < 2; ++half, i += 0x800) {
			if (dc->drawn[i] == 1) {
				dcHalfCopy(vram + (page << 12), dc->drawnCopy + (page << 12), half);
			}
		}
	}
}

// The RAM from a state: the compiled code made from a word that changes goes (what didn't change keeps
// its code, so run-ahead doesn't compile everything again every frame).
static void dcTakeRam(struct DC* dc, const uint8_t* from) {
	enum { PAGE = 4096 };
	for (uint32_t page = 0; page <= dc->ramMask; page += PAGE) {
		if (!memcmp(dc->ram + page, from + page, PAGE)) {
			continue;
		}
		if (dc->jit || dc->blocks) {
			for (uint32_t word = page; word < page + PAGE; word += 4) {
				if (dc->ramCode[word >> 2] && memcmp(dc->ram + word, from + word, 4)) {
					if (dc->blocks) {
						blocksWritten(dc, word, 4);
					} else {
						jitInvalidate(dc, 0x0C000000u | word, 4);
					}
				}
			}
		}
		memcpy(dc->ram + page, from + page, PAGE);
	}
}

// Holly from a state: the video RAM's pages that change are copied, and a texture a renderer on the GPU
// made from one goes.
static void dcTakeHolly(struct DC* dc, const uint8_t* from) {
	dcTaSync(dc);
	const uint8_t* vram = from + offsetof(struct Holly, vram);
	uint64_t now = dc->cpu.cycles;
	bool back = false;
	for (uint32_t page = 0; page < (dc->holly.vramMask + 1) >> 12; ++page) {
		uint8_t* here = dc->holly.vram + (page << 12);
		const uint8_t* there = vram + (page << 12);
		bool same = !memcmp(here, there, 1u << 12), differs[2] = { false }, lost[2] = { false }, good[2] = { false };
		for (uint32_t half = 0, i = dcDrawnHalf(page); half < 2; ++half, i += 0x800) {
			// (a render that's still on the GPU and in the state is no difference)
			if (!same && !(dc->drawn[i] == 1 && now >= dc->drawnAt[i] && dc->drawnCopyAt[i] == dc->drawnAt[i] + 1 &&
			               !dcHalfDiffers(dc->drawnCopy + (page << 12), there, half))) {
				differs[half] = dcHalfDiffers(here, there, half);
			}
			if (differs[half]) {
				dcHalfCopy(here, there, half);
			}
			lost[half] = differs[half];
			// a render on the GPU (dcDrawn()): written here since the state was made, it's only there again, and
			// as good; drawn since, it isn't the state's, and is only still shown if the state has none
			// (dcStateSave()'s: the next render is soon there)
			if (dc->drawn[i] && now < dc->drawnAt[i]) {
				dc->drawn[i] = 0;
			} else if (dc->drawn[i] == 1 && differs[half]) {
				dc->drawn[i] = 0;
			} else if (dc->drawn[i] == 2 && now < dc->fetchedAt[i]) {
				dc->drawn[i] = 1;
				lost[half] = false;
				good[half] = true;
			}
		}
		// The page counts as written if it differs, for the textures; for the renders, drawnLost[] has it from
		// here, by the halves: two frame buffers, one in each bank, share their pages
		uint32_t written = dc->core.written[page];
		bool counts = written != dc->drawnBack[page], put = differs[0] || differs[1] || good[0] || good[1];
		for (uint32_t half = 0, i = dcDrawnHalf(page); half < 2; ++half, i += 0x800) {
			if (lost[half]) {
				dc->drawnLost[i] = dc->core.renders;
			} else if (put && !good[half] && counts && (int32_t) (written - dc->drawnLost[i]) > 0) {
				dc->drawnLost[i] = written;
			}
		}
		if (differs[0] || differs[1]) {
			dc->core.written[page] = dc->core.renders;
		}
		if (put) {
			dc->drawnBack[page] = dc->core.written[page];
			back = true;
		}
	}
	dc->core.renders += back;  // (so that a write from here on tells from drawnBack[]'s)
	uint8_t* vramB = dc->holly.vramB;
	memcpy(&dc->holly, from, offsetof(struct Holly, vram));
	dc->holly.vramB = vramB;
	dcTaRegsTaken(dc);
	hollyTaRunsDrop(&dc->taRuns);
	dcSkipForget(dc);
}

// Whether a card or the flash a state brings differs from what is there: then it is written again
static bool dcDiffers(const void* now, const void* state, size_t size) {
	return memcmp(now, state, size) != 0;
}

const struct Maple* dcStateMaple(const struct DC* dc, const void* data, size_t size) {
	if (size < dcStateSize(dc) || memcmp(data, dcStateTag, sizeof(dcStateTag))) {
		return NULL;
	}
	return (const struct Maple*) ((const uint8_t*) data + sizeof(dcStateTag) + sizeof(dc->cpu) + sizeof(struct DCStateClocks)
		+ dcHollyStateSize(dc) + dcAicaStateSize(dc) + sizeof(dc->gdrom));
}

bool dcStateLoad(struct DC* dc, const void* data, size_t size) {
	const uint8_t* p = data;
	if (size < dcStateSize(dc) || memcmp(p, dcStateTag, sizeof(dcStateTag))) {
		return false;
	}
	struct DCStateClocks clocks;
	memcpy(&clocks, p + sizeof(dcStateTag) + sizeof(struct SH4), sizeof(clocks));
	// (the video RAM's size is the system's. It isn't there in a state of a build with another layout, such as a
	// 64-bit one's in a 32-bit one. All is checked before the machine changes)
	uint32_t vramMask;
	memcpy(&vramMask, p + sizeof(dcStateTag) + sizeof(struct SH4) + sizeof(clocks) + offsetof(struct Holly, vramMask), sizeof(vramMask));
	if (clocks.system != dc->system || vramMask != dc->holly.vramMask) {
		return false;
	}
	dcSoundSync(dc);
	p += sizeof(dcStateTag);
	p = dcTake(p, &dc->cpu, sizeof(dc->cpu));
	dc->utlbSearches = 0;
	dcTlbChanged(dc);
	if (dc->jit) {
		jitStateLoaded(dc);
	}
	p += sizeof(clocks);
	dc->frames = clocks.frames;
	dc->limit = clocks.limit;
	dc->nextEvent = clocks.nextEvent;
	dc->resetPending = clocks.resetPending;
	dcTakeHolly(dc, p);
	p += dcHollyStateSize(dc);
	// the AICA's trace stays the runner's, its ARM's instructions are decoded again, and its ARM's
	// state is checked (one crafted could index past its tables)
	void (*regTrace)(void*, uint32_t, unsigned, uint32_t, bool) = dc->aica.regTrace;
	void* regTraceUser = dc->aica.regTraceUser;
	p = dcTake(p, &dc->aica, dcAicaStateSize(dc));
	dc->aica.regTrace = regTrace;
	dc->aica.regTraceUser = regTraceUser;
	aicaDecodedClear(&dc->aica);
	aicaJitFlush(dc->armJit);
	aicaDspJitChanged(dc->dspJit);
	aicaArm_Loaded(&dc->aica);
	p = dcTake(p, &dc->gdrom, sizeof(dc->gdrom));
	gdromLoaded(&dc->gdrom);  // (checked too: one crafted could index past its buffer)
	// the VMUs: a card or a screen that comes back different is written or drawn again
	const struct Maple* M = (const struct Maple*) p;
	bool cardChanged[MAPLE_PORTS][MAPLE_SOCKETS], lcdChanged[MAPLE_PORTS][MAPLE_SOCKETS];
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		for (unsigned socket = 0; socket < MAPLE_SOCKETS; ++socket) {
			const struct MapleVmu* now = &dc->maple.port[port].socket[socket].vmu;
			const struct MapleVmu* then = &M->port[port].socket[socket].vmu;
			cardChanged[port][socket] = now->changed || dcDiffers(now->flash, then->flash, MAPLE_VMU_SIZE);
			lcdChanged[port][socket] = now->lcdChanged || dcDiffers(now->lcd, then->lcd, MAPLE_VMU_LCD);
		}
	}
	p = dcTake(p, &dc->maple, sizeof(dc->maple));
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		for (unsigned socket = 0; socket < MAPLE_SOCKETS; ++socket) {
			struct MapleVmu* V = &dc->maple.port[port].socket[socket].vmu;
			V->changed = cardChanged[port][socket];
			V->lcdChanged = lcdChanged[port][socket];
		}
	}
	dcTakeRam(dc, p);
	p += (size_t) dc->ramMask + 1;
	bool flashChanged = dc->flashChip.changed || dcDiffers(dc->flash, p, DC_FLASH_SIZE);
	p = dcTake(p, dc->flash, DC_FLASH_SIZE);
	p = dcTake(p, &dc->flashChip, sizeof(dc->flashChip));
	dc->flashChip.changed = flashChanged;
	if (dc->system != DC_SYSTEM_DREAMCAST) {
		// an EEPROM that comes back different is written again
		bool changed[3] = {
			dc->board.mainEeprom.changed || dcDiffers(dc->board.mainEeprom.data, p + offsetof(struct Board, mainEeprom.data), 128),
			dc->board.mie.eeprom.changed || dcDiffers(dc->board.mie.eeprom.data, p + offsetof(struct Board, mie.eeprom.data), 128),
			dc->board.x76.changed || dcDiffers(dc->board.x76.data, p + offsetof(struct Board, x76.data), sizeof(dc->board.x76.data)),
		};
		p = dcTake(p, &dc->board, sizeof(dc->board));
		dc->board.mainEeprom.changed = changed[0];
		dc->board.mie.eeprom.changed = changed[1];
		dc->board.x76.changed = changed[2];
		mieLoaded(&dc->board.mie);
	}
	if (dc->elanRam) {
		p = dcTake(p, dc->elanRam, DC_ELAN_RAM_SIZE);
		dcTake(p, dc->holly.vramB, HOLLY_VRAM_MAX);
	}
	return true;
}

// ---- The console's region


int dcRegion(const struct DC* dc, int* tv) {
	const uint8_t* code = dc->flash + DC_FLASH_SYSTEM;
	if (tv) {
		*tv = code[4] == '1' ? DC_TV_PAL : DC_TV_NTSC;
	}
	if (code[0] != '0' || code[1] != '0' || code[2] < '0' || code[2] > '2' || (code[3] != '0' && code[3] != '1') ||
	    (code[4] != '0' && code[4] != '1')) {
		return DC_REGION_UNKNOWN;
	}
	return code[2] - '0';
}

void dcSetRegion(struct DC* dc, int region, int tv) {
	if (region < DC_REGION_JAPAN || region > DC_REGION_EUROPE) {
		return;
	}
	char code[DC_FLASH_REGION_CODE + 1];
	memcpy(code, dcRegionCodes[region], sizeof(code));
	code[4] = tv == DC_TV_PAL ? '1' : '0';
	memcpy(dc->flash + DC_FLASH_SYSTEM, code, DC_FLASH_REGION_CODE);
	// the copy, where the area has one (the console's name follows the code in both)
	if (!memcmp(dc->flash + DC_FLASH_SYSTEM_COPY + DC_FLASH_REGION_CODE, dc->flash + DC_FLASH_SYSTEM + DC_FLASH_REGION_CODE, 9)) {
		memcpy(dc->flash + DC_FLASH_SYSTEM_COPY, code, DC_FLASH_REGION_CODE);
	}
}

unsigned dcDiscRegions(struct DC* dc) {
	const struct GDROMToc* toc = &dc->gdrom.toc;
	if (!dc->discRead || !toc->sessions) {
		return 0;
	}
	unsigned session = toc->sessions;
	uint8_t sector[2352];
	for (unsigned t = toc->sessionFirst[session - 1]; t >= 1 && t <= toc->last; ++t) {
		const struct GDROMTrack* track = &toc->track[t];
		if (!track->fad || track->session != session || !(track->control & 4)) {
			continue;
		}
		if (!dc->discRead(dc->discUser, track->fad, sector)) {
			return 0;
		}
		// the user data: after the header, and a mode 2 sector's subheader
		const uint8_t* ip = sector + (sector[15] == 2 ? 24 : 16);
		if (memcmp(ip, "SEGA SEGAKATANA ", 16)) {
			return 0;
		}
		unsigned regions = 0;
		for (unsigned i = 0; i < 8; ++i) {
			regions |= ip[0x30 + i] == 'J' ? 1u << DC_REGION_JAPAN : ip[0x30 + i] == 'U' ? 1u << DC_REGION_USA : ip[0x30 + i] == 'E' ? 1u << DC_REGION_EUROPE : 0;
		}
		// The boot ROM also wants its region's area symbol, the string at H'3700 (32 bytes a region:
		// Japan's, the USA's, Europe's, each after a 4-byte branch); a disc whose header names a region
		// but whose symbol there is blank is turned away by that region's console
		if (dc->discRead(dc->discUser, track->fad + 6, sector)) {
			const uint8_t* symbols = sector + (sector[15] == 2 ? 24 : 16) + 0x700;
			static const int slot[3] = {DC_REGION_JAPAN, DC_REGION_USA, DC_REGION_EUROPE};
			for (unsigned r = 0; r < 3; ++r) {
				const uint8_t* text = symbols + 32 * r + 4;
				unsigned blank = 0;
				while (blank < 28 && (text[blank] == ' ' || text[blank] == 0)) {
					++blank;
				}
				if (blank == 28 && regions & ~(1u << slot[r])) {
					regions &= ~(1u << slot[r]);
				}
			}
		}
		return regions;
	}
	return 0;
}

int dcAutoRegion(struct DC* dc) {
	int own = dcRegion(dc, NULL);
	unsigned disc = dcDiscRegions(dc);
	if (own != DC_REGION_UNKNOWN && (!disc || disc & 1u << own)) {
		return own;
	}
	static const int order[3] = { DC_REGION_USA, DC_REGION_JAPAN, DC_REGION_EUROPE };
	for (unsigned i = 0; i < 3; ++i) {
		if (disc & 1u << order[i]) {
			return order[i];
		}
	}
	return DC_REGION_USA;
}

void dcInsertDisc(struct DC* dc, const struct GDROMToc* toc, bool (*read)(void* user, uint32_t fad, uint8_t* sector), void* user) {
	dc->discRead = read;
	dc->discUser = user;
	gdromInsert(&dc->gdrom, toc);
}

void dcEjectDisc(struct DC* dc) {
	dc->discRead = NULL;
	dc->discUser = NULL;
	gdromEject(&dc->gdrom);
}

void dcOpenLid(struct DC* dc) {
	dc->discRead = NULL;
	dc->discUser = NULL;
	gdromOpenLid(&dc->gdrom);
}

uint32_t dcLocalTime(int64_t unixTime) {
	time_t t = (time_t) unixTime;
	struct tm local;
#ifdef _WIN32
	localtime_s(&local, &t);
#else
	localtime_r(&t, &local);
#endif
	// the local time's fields as if they were UTC's: days from 1970 by the civil calendar
	int64_t y = local.tm_year + 1900, m = local.tm_mon + 1;
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
	int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + local.tm_mday - 1;
	int64_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
	int64_t seconds = days * 86400 + local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
	// 1950 to 1970: 20 years, 5 of them leap years
	return (uint32_t) (seconds + (int64_t) (20 * 365 + 5) * 86400);
}

void dcSetClock(struct DC* dc, uint32_t seconds) {
	dc->aica.rtc = seconds;
	dc->aica.rtcSince = dc->cpu.cycles;
}

// The boot ROM's CRC of a user block's first 62 bytes: CCITT's polynomial (H'1021) from H'FFFF, MSB
// first, complemented
static uint16_t dcUserBlockCrc(const uint8_t* b) {
	uint32_t n = 0xFFFF;
	for (int i = 0; i < 62; ++i) {
		n ^= (uint32_t) b[i] << 8;
		for (int k = 0; k < 8; ++k) {
			n = n & 0x8000 ? (n << 1) ^ 0x1021 : n << 1;
		}
	}
	return (uint16_t) ~n;
}

void dcStampSettings(struct DC* dc) {
	enum { START = 0x1C000, BLOCKS = 0x4000 / 64, BITMAP = BLOCKS - 1, SETTINGS = 5 };
	uint8_t* part = dc->flash + START;
	if (memcmp(part, "KATANA_FLASH", 12)) {
		return;
	}
	// the blocks are taken in order: the first one the bitmap shows free ends the search
	uint8_t* found = NULL;
	for (unsigned b = 1; b < BITMAP && !(part[BITMAP * 64 + (b - 1) / 8] & 0x80 >> (b - 1) % 8); ++b) {
		uint8_t* block = part + b * 64;
		if ((block[0] | block[1] << 8) == SETTINGS && (block[62] | block[63] << 8) == dcUserBlockCrc(block)) {
			found = block;
		}
	}
	if (found) {
		uint32_t t = dc->aica.rtc;
		found[2] = (uint8_t) t, found[3] = (uint8_t) (t >> 8), found[4] = (uint8_t) (t >> 16), found[5] = (uint8_t) (t >> 24);
		uint16_t crc = dcUserBlockCrc(found);
		found[62] = (uint8_t) crc, found[63] = (uint8_t) (crc >> 8);
	}
}

void dcSetDevice(struct DC* dc, unsigned port, unsigned device) {
	if (port < MAPLE_PORTS && device < MAPLE_DEVICES) {
		struct MaplePort* P = &dc->maple.port[port];
		P->device = (uint8_t) device;
		P->buttons = P->directions = 0;
		// At rest: the triggers and levers at 0, the sticks and wheel centred; the racing controller's
		// pedals at 0 too, and the fishing controller's tilt sensor (A2, A5, A6) at its home, H'80
		static const uint8_t rest[MAPLE_AXES] = { 0, 0, 128, 128, 128, 128 };
		memcpy(P->axis, rest, sizeof(rest));
		if (device == MAPLE_RACING_PEDALS) {
			P->axis[MAPLE_A5] = P->axis[MAPLE_A6] = 0;
		} else if (device == MAPLE_FISHING) {
			P->axis[MAPLE_A2] = 128;
		}
		P->aimX = P->aimY = -1;
		P->shift = P->keyCount = 0;
		mapleResetDevice(P);
	}
}

void dcSetSocket(struct DC* dc, unsigned port, unsigned socket, unsigned device) {
	if (port < MAPLE_PORTS && socket < MAPLE_SOCKETS && device < MAPLE_SOCKET_DEVICES) {
		struct MapleSocket* K = &dc->maple.port[port].socket[socket];
		K->device = (uint8_t) device;
		mapleResetSocket(K);
	}
}

struct MapleVmu* dcVmu(struct DC* dc, unsigned port, unsigned socket) {
	return port < MAPLE_PORTS && socket < MAPLE_SOCKETS ? &dc->maple.port[port].socket[socket].vmu : NULL;
}

void dcFormatVmu(struct DC* dc, unsigned port, unsigned socket) {
	struct MapleVmu* V = dcVmu(dc, port, socket);
	if (V) {
		mapleVmuFormat(V, dc->aica.rtc);
	}
}

void dcSetController(struct DC* dc, unsigned port, uint16_t buttons, uint8_t rightTrigger, uint8_t leftTrigger, uint8_t x, uint8_t y) {
	if (port < MAPLE_PORTS) {
		struct MaplePort* P = &dc->maple.port[port];
		P->buttons = buttons;
		P->axis[MAPLE_A1] = rightTrigger;
		P->axis[MAPLE_A2] = leftTrigger;
		P->axis[MAPLE_A3] = x;
		P->axis[MAPLE_A4] = y;
	}
}

void dcSetButtons(struct DC* dc, unsigned port, uint16_t buttons) {
	if (port < MAPLE_PORTS) {
		dc->maple.port[port].buttons = buttons;
	}
}

void dcSetAxis(struct DC* dc, unsigned port, unsigned axis, uint8_t value) {
	if (port < MAPLE_PORTS && axis < MAPLE_AXES) {
		dc->maple.port[port].axis[axis] = value;
	}
}

void dcSetGun(struct DC* dc, unsigned port, int x, int y) {
	if (port < MAPLE_PORTS) {
		bool on = x >= 0 && y >= 0 && x < 640 && y < 480;
		dc->maple.port[port].aimX = (int16_t) (on ? x : -1);
		dc->maple.port[port].aimY = (int16_t) (on ? y : -1);
	}
}

void dcMoveMouse(struct DC* dc, unsigned port, int dx, int dy, int dz) {
	if (port < MAPLE_PORTS) {
		struct MaplePort* P = &dc->maple.port[port];
		// kept within what 10 bits can say, so a long wait between reads can't overflow the count
		P->moveX = P->moveX + dx < -1024 ? -1024 : P->moveX + dx > 1024 ? 1024 : P->moveX + dx;
		P->moveY = P->moveY + dy < -1024 ? -1024 : P->moveY + dy > 1024 ? 1024 : P->moveY + dy;
		P->moveZ = P->moveZ + dz < -1024 ? -1024 : P->moveZ + dz > 1024 ? 1024 : P->moveZ + dz;
	}
}

void dcSetKeys(struct DC* dc, unsigned port, uint8_t shift, const uint8_t* keys, unsigned count) {
	if (port < MAPLE_PORTS) {
		mapleSetKeys(&dc->maple.port[port], shift, keys, count);
	}
}

unsigned dcVibration(struct DC* dc, unsigned port) {
	return port < MAPLE_PORTS ? mapleShaking(&dc->maple.port[port], dc->cpu.cycles) : 0;
}

// What the machine has to do by the clock an instruction ended at.
static inline void dcEvents(struct DC* dc) {
	if (dc->cpu.cycles >= dc->nextEvent) {
		++dc->eventRuns;
		if (dc->cpu.cycles >= dc->holly.nextEvent) {
			hollyEvents(&dc->holly);
		}
		if (dc->cpu.cycles >= dc->aica.nextEvent) {
			aicaEvents(&dc->aica);
		}
		if (dc->cpu.cycles >= dc->gdrom.nextEvent) {
			gdromEvents(&dc->gdrom);
		}
	}
	if (dc->resetPending) {
		dcResetParts(dc);
	}
}

// An instruction (sh4Step() runs the CPU's modules' events first when they are due), then what the
// machine has to do by the clock it ends at.
static inline void dcRun(struct DC* dc) {
	if (dc->cpu.cycles >= dc->cpu.nextEvent) {
		++dc->eventRuns;
	}
	sh4Step(&dc->cpu);
	dcEvents(dc);
}

// Where the code at a PC is, as it would be fetched now (below)
bool dcJitCodeAddress(struct DC* dc, uint32_t pc, uint32_t* at, uint32_t* offset, uint32_t* data);
#include "sh4/blocks.inc"

void dcRunFrame(struct DC* dc) {
	uint64_t fields = dc->holly.fields;
	if (dc->system == DC_SYSTEM_NAOMI || dc->system == DC_SYSTEM_NAOMI2) {
		boardDriveFrame(dc);
	}
	dc->limit = dc->cpu.cycles + 2 * DC_FRAME_CLOCKS;
	dcSchedule(dc);
	if (dc->jit) {
		jitRunLoop(dc);
	} else if (dc->blocks) {
		blocksRun(dc, fields);
	} else {
		while (dc->holly.fields == fields && dc->cpu.cycles < dc->limit) {
			dcRun(dc);
		}
	}
	dc->limit = SH4_NEVER;
	dcSoundSync(dc);  // (here whether or not a state is saved now)
	dcSchedule(dc);
	++dc->frames;
	dcSkipStill(dc);
	if (dc->cart.dimm) {
		dimmFrame(dc);
	}
	if ((dc->system == DC_SYSTEM_NAOMI || dc->system == DC_SYSTEM_NAOMI2) && dc->cart.mieRom) {
		mieRun(&dc->board.mie, dc->cart.mieRom, boardInputs(dc), dc->cpu.cycles);
	}
}

double dcFieldRate(const struct DC* dc) {
	const struct Holly* H = &dc->holly;
	double lines = (double) (((HOLLY_PVR(H, PVR_SPG_LOAD) >> 16) & 0x3FF) + 1);
	if (HOLLY_PVR(H, PVR_SPG_CONTROL) & 0x10) {
		lines /= 2;  // interlaced: the frame's lines shared by its two fields
	}
	return (double) DC_CPU_HZ * 27 / ((double) hollyLineLength(H) * lines);
}

void dcSetSoundEffects(struct DC* dc, bool on) {
	AICA_SYNC(&dc->aica);
	dc->noEffects = !on;
}

void dcSetLeanFloat(struct DC* dc, bool on) {
	if (dc->leanFloat != on) {
		dc->leanFloat = on;
		if (dc->blocks) {
			blocksFlush(dc);
		}
		if (dc->jit) {
			jitFlush(dc);  // compiled code has the setting built in
		}
	}
}

bool dcSetRecompiler(struct DC* dc, bool on) {
	dcSoundSync(dc);
	if (!on) {
		jitDeinit(dc);
		return true;
	}
	dcSetBlocks(dc, false);
	return dc->jit || jitInit(dc);
}

void dcRamWritten(struct DC* dc, uint32_t address, uint32_t size) {
	if (dc->blocks) {
		blocksWritten(dc, address, size);
	} else {
		jitInvalidate(dc, address, size);
	}
}

bool dcSetBlocks(struct DC* dc, bool on) {
	if (!on) {
		blocksDeinit(dc);
		return true;
	}
	return !dc->jit && blocksInit(dc);
}

// For the recompiler (jit/jit-internal.h): the interpreter and the bus as compiled code needs them.
void dcJitStep(struct DC* dc) {
	dcRun(dc);
}

void dcJitEvents(struct DC* dc) {
	dcEvents(dc);
}

bool dcJitBoundary(struct DC* dc) {
	uint32_t runs = dc->eventRuns;
	uint64_t fields = dc->holly.fields;
	dcEvents(dc);
	// The next instruction's are left to the next frame once this one ends, as dcRunFrame() leaves
	// them.
	if (dc->holly.fields == fields && dc->cpu.cycles < dc->limit && dc->cpu.cycles >= dc->cpu.nextEvent) {
		++dc->eventRuns;
		sh4ModuleEvents(&dc->cpu);
	}
	return runs != dc->eventRuns;
}

bool dcJitExecute(struct DC* dc, uint32_t pc, uint16_t op, bool slot) {
	return sh4Execute(&dc->cpu, pc, op, slot);
}

bool dcJitExecuteId(struct DC* dc, uint32_t pc, uint16_t op, unsigned id, bool slot) {
	return sh4ExecuteId(&dc->cpu, pc, op, id, slot);
}

// The recompiler's helpers for the FPU's arithmetic, one for each instruction so that each folds to it
// and a call site always calls the same one. The compiled code has added the clocks and checked that the
// FPU is enabled; each returns ~0, or after an exception the key of the block it goes to.
uint32_t jitFaultKey(struct DC*);
#define DC_JIT_FPU(name) \
	static uint32_t dcJitFpu##name(struct DC* dc, uint32_t op, uint32_t pc) { \
		struct SH4* S = &dc->cpu; \
		S->at = pc; \
		S->regs.pc = pc + 2; \
		return sh4FpuOp(S, op, SH4_OP_##name) ? ~0u : jitFaultKey(dc); \
	}
DC_JIT_FPU(FABS)
DC_JIT_FPU(FNEG)
DC_JIT_FPU(FADD)
DC_JIT_FPU(FSUB)
DC_JIT_FPU(FMUL)
DC_JIT_FPU(FDIV)
DC_JIT_FPU(FCMPEQ)
DC_JIT_FPU(FCMPGT)
DC_JIT_FPU(FMAC)
DC_JIT_FPU(FSQRT)
DC_JIT_FPU(FLOAT)
DC_JIT_FPU(FTRC)
DC_JIT_FPU(FCNVSD)
DC_JIT_FPU(FCNVDS)
DC_JIT_FPU(FIPR)
DC_JIT_FPU(FTRV)
DC_JIT_FPU(FSCA)
DC_JIT_FPU(FSRRA)

// PREF for the recompiler: a store queue sent (the compiled code has checked the address and added the
// clocks). False if it took an exception.
bool dcJitPref(struct DC* dc, uint32_t op, uint32_t pc, bool slot) {
	struct SH4* S = &dc->cpu;
	// as sh4ExecuteId() takes it: an exception in a delayed branch's slot returns to the branch
	S->at = slot ? pc - 2 : pc;
	if (!slot) {
		S->regs.pc = pc + 2;
	}
	return sh4Pref(S, op);
}

const void* dcJitFpuHelper(unsigned id) {
	switch (id) {
	case SH4_OP_FABS: return (const void*) dcJitFpuFABS;
	case SH4_OP_FNEG: return (const void*) dcJitFpuFNEG;
	case SH4_OP_FADD: return (const void*) dcJitFpuFADD;
	case SH4_OP_FSUB: return (const void*) dcJitFpuFSUB;
	case SH4_OP_FMUL: return (const void*) dcJitFpuFMUL;
	case SH4_OP_FDIV: return (const void*) dcJitFpuFDIV;
	case SH4_OP_FCMPEQ: return (const void*) dcJitFpuFCMPEQ;
	case SH4_OP_FCMPGT: return (const void*) dcJitFpuFCMPGT;
	case SH4_OP_FMAC: return (const void*) dcJitFpuFMAC;
	case SH4_OP_FSQRT: return (const void*) dcJitFpuFSQRT;
	case SH4_OP_FLOAT: return (const void*) dcJitFpuFLOAT;
	case SH4_OP_FTRC: return (const void*) dcJitFpuFTRC;
	case SH4_OP_FCNVSD: return (const void*) dcJitFpuFCNVSD;
	case SH4_OP_FCNVDS: return (const void*) dcJitFpuFCNVDS;
	case SH4_OP_FIPR: return (const void*) dcJitFpuFIPR;
	case SH4_OP_FTRV: return (const void*) dcJitFpuFTRV;
	case SH4_OP_FSCA: return (const void*) dcJitFpuFSCA;
	case SH4_OP_FSRRA: return (const void*) dcJitFpuFSRRA;
	default: return NULL;
	}
}

// Where the code at a PC is as the CPU would fetch it now: with MMUCR.AT set, where the MMU translates,
// through the ITLB's entry or else the UTLB's (changing neither), as an address in P1, with the page's
// offset bits and the entry's data; elsewhere the PC itself (offset all ones, data 0). False where the
// fetch would take an exception. (The ITLB's copies of UTLB entries go with them, sh4UtlbReplaced(), so
// code compiled from here holds until the TLB is changed.)
bool dcJitCodeAddress(struct DC* dc, uint32_t pc, uint32_t* at, uint32_t* offset, uint32_t* data) {
	struct SH4* S = &dc->cpu;
	*data = 0;
	if (!(S->mmucr & SH4_MMUCR_AT) || !sh4Translated(pc)) {
		*at = pc;
		*offset = 0xFFFFFFFFu;
		return true;
	}
	const struct SH4Tlb* e = NULL;
	for (int i = 0; i < 4 && !e; ++i) {
		e = sh4TlbMatches(S, &S->itlb[i], pc) ? &S->itlb[i] : NULL;
	}
	if (!e) {
		int u = sh4UtlbPeek(S, pc);
		if (u < 0) {
			return false;
		}
		e = &S->utlb[u];
	}
	uint32_t d = e->data;
	uint32_t o = sh4TlbOffset(d);
	if (!(S->regs.sr & SH4_SR_MD) && !(d & 0x40)) {
		return false;
	}
	*at = 0x80000000u | (d & 0x1FFFFC00u & ~o) | (pc & o);
	*offset = o;
	*data = d;
	return true;
}

uint16_t dcJitFetch(struct DC* dc, uint32_t pc) {
	uint32_t at, offset, data;
	if ((dc->cpu.mmucr & SH4_MMUCR_AT) && dcJitCodeAddress(dc, pc, &at, &offset, &data)) {
		pc = at;
	}
	return SH4_FETCH(&dc->cpu, sh4FetchAddr(&dc->cpu, pc));
}

bool dcJitDataOk(struct DC* dc, uint32_t a, int size, bool write) {
	return !sh4DataWouldFault(&dc->cpu, a, (unsigned) size, write);
}

// An access dcJitDataOk() passed, with MMUCR.AT set: *a translated where the MMU translates (counting
// the UTLB search), and the UTLB entry's data array 1 (else 0) for the recompiler's map of pages.
uint32_t dcJitTranslate(struct DC* dc, uint32_t* a, int size, bool write) {
	struct SH4* S = &dc->cpu;
	int i = (*a >> 26) == 0x38 || sh4Translated(*a) ? sh4UtlbPeek(S, *a) : -1;
	uint32_t data = i >= 0 ? S->utlb[i].data : 0;
	sh4DataOk(S, a, (unsigned) size, write);
	return (*a >> 26) == 0x38 ? 0 : data;
}

bool dcJitTranslated(uint32_t pc) {
	return sh4Translated(pc);
}

uint32_t dcJitRead(struct DC* dc, uint32_t a, int size) {
	switch (size) {
	case 1: return sh4Rd8(&dc->cpu, a);
	case 2: return sh4Rd16(&dc->cpu, a);
	}
	return sh4Rd32(&dc->cpu, a);
}

void dcJitWrite(struct DC* dc, uint32_t a, int size, uint32_t v) {
	switch (size) {
	case 1: sh4Wr8(&dc->cpu, a, v); break;
	case 2: sh4Wr16(&dc->cpu, a, v); break;
	default: sh4Wr32(&dc->cpu, a, v); break;
	}
}

// sh4Interrupt()'s test, without taking it.
bool dcJitInterruptDue(struct DC* dc) {
	const struct SH4* S = &dc->cpu;
	unsigned level = S->interruptLevel;
	return level && !((S->regs.sr & SH4_SR_BL) && !S->sleeping) && !(level <= ((S->regs.sr >> 4) & 15) && level < 16);
}

unsigned dcJitOpId(uint16_t op) {
	sh4DecodeInit();
	return sh4OpOf[op];
}

unsigned dcJitOpClocks(unsigned id) {
	return sh4OpInfo[id].clocks;
}

unsigned dcJitOpFlags(unsigned id) {
	return sh4OpInfo[id].flags;
}

void dcStep(struct DC* dc) {
	dcRun(dc);
}

// What's on the AICA's MIDI: a NAOMI's drive board (board.inc), nothing on a Dreamcast's or an
// Atomiswave's
static void dcMidiOut(struct DC* dc, uint8_t byte) {
	if (dc->system == DC_SYSTEM_NAOMI || dc->system == DC_SYSTEM_NAOMI2) {
		boardDriveMidi(dc, byte);
	}
}

static void dcCdda(struct DC* dc, uint64_t clock, int16_t lr[2]) {
	if (dc->soundThread && dc->soundThread->busy) {
		lr[0] = lr[1] = 0;  // (the drive wasn't playing: dcSoundPost())
		return;
	}
	gdromAudio(&dc->gdrom, clock, lr);
}

size_t dcTakeAudio(struct DC* dc, int16_t* lr, size_t max) {
	return aicaTakeSamples(&dc->aica, lr, max);
}

// FB_R_CTRL: bit 0 the output on, bits 2-3 the format (0: RGB 555, 1: RGB 565, 2: RGB 888 packed in 3
// bytes, 3: RGB 888 in 4), bits 4-6 what fills a 16-bit format's low bits. FB_R_SIZE: the line's 32-bit
// words less 1 (bits 0-9), the lines less 1 (10-19), and the words from a line's end to the next one's
// start plus 1 (20-29). (KallistiOS's video.c sets them this way.)
bool dcBlanked(const struct DC* dc) {
	return HOLLY_PVR(&dc->holly, PVR_VO_CONTROL) & 8;
}

bool dcFramebuffer(struct DC* dc, uint32_t* pixels, unsigned* width, unsigned* height) {
	const struct Holly* H = &dc->holly;
	uint32_t control = HOLLY_PVR(H, PVR_FB_R_CTRL), size = HOLLY_PVR(H, PVR_FB_R_SIZE);
	unsigned format = (control >> 2) & 3, fill = (control >> 4) & 7;
	static const unsigned bytes[4] = { 2, 2, 3, 4 };
	uint32_t words = (size & 0x3FF) + 1, lines = ((size >> 10) & 0x3FF) + 1, skip = ((size >> 20) & 0x3FF);
	bool interlaced = HOLLY_PVR(H, PVR_SPG_CONTROL) & 0x10;
	unsigned w = words * 4 / bytes[format], h = lines * (interlaced ? 2 : 1);
	*width = w;
	*height = h;
	if (!(control & 1) || (uint64_t) w * h > DC_SHOT_MAX) {
		return false;
	}
	if (!pixels) {
		return true;
	}
	if (dcBlanked(dc)) {
		uint32_t border = HOLLY_PVR(H, PVR_VO_BORDER_COL) & 0xFFFFFF;
		for (size_t i = 0; i < (size_t) w * h; ++i) {
			pixels[i] = border;
		}
		return true;
	}
	uint32_t stride = (words + (skip ? skip - 1 : 0)) * 4;
	for (unsigned y = 0; y < h; ++y) {
		uint32_t start = interlaced && (y & 1) ? HOLLY_PVR(H, PVR_FB_R_SOF2) : HOLLY_PVR(H, PVR_FB_R_SOF1);
		uint32_t line = start + (interlaced ? y / 2 : y) * stride;
		if (format != 2 && !(line & 3)) {  // whole words of video RAM: one pixel of 32 bits or two of 16
			uint32_t* out = pixels + y * w;
			for (uint32_t i = 0; i < words; ++i) {
				uint32_t v;
				memcpy(&v, H->vram + hollyVram32((line + 4 * i) & H->vramMask), 4);
				if (format == 3) {
					out[i] = v & 0xFFFFFF;
				} else if (format == 1) {
					uint32_t low = fill << 16 | (fill & 3) << 8 | fill;
					out[2 * i] = (v & 0xF800) << 8 | (v & 0x07E0) << 5 | (v & 0x001F) << 3 | low;
					v >>= 16;
					out[2 * i + 1] = (v & 0xF800) << 8 | (v & 0x07E0) << 5 | (v & 0x001F) << 3 | low;
				} else {
					uint32_t low = fill << 16 | fill << 8 | fill;
					out[2 * i] = (v & 0x7C00) << 9 | (v & 0x03E0) << 6 | (v & 0x001F) << 3 | low;
					v >>= 16;
					out[2 * i + 1] = (v & 0x7C00) << 9 | (v & 0x03E0) << 6 | (v & 0x001F) << 3 | low;
				}
			}
			continue;
		}
		for (unsigned x = 0; x < w; ++x) {
			uint32_t a = line + x * bytes[format], v = 0;
			for (unsigned i = 0; i < bytes[format]; ++i) {
				v |= (uint32_t) H->vram[hollyVram32((a + i) & H->vramMask)] << (8 * i);
			}
			uint32_t r, g, b;
			switch (format) {
			case 0:
				r = ((v >> 10) & 31) << 3 | fill;
				g = ((v >> 5) & 31) << 3 | fill;
				b = (v & 31) << 3 | fill;
				break;
			case 1:
				r = ((v >> 11) & 31) << 3 | fill;
				g = ((v >> 5) & 63) << 2 | (fill & 3);
				b = (v & 31) << 3 | fill;
				break;
			default:
				r = (v >> 16) & 255;
				g = (v >> 8) & 255;
				b = v & 255;
			}
			pixels[y * w + x] = r << 16 | g << 8 | b;
		}
	}
	return true;
}

void dcFramebufferSpan(const struct DC* dc, unsigned field, uint32_t* first, uint32_t* end) {
	const struct Holly* H = &dc->holly;
	uint32_t size = HOLLY_PVR(H, PVR_FB_R_SIZE);
	uint32_t words = (size & 0x3FF) + 1, lines = ((size >> 10) & 0x3FF) + 1, skip = ((size >> 20) & 0x3FF);
	*first = HOLLY_PVR(H, field ? PVR_FB_R_SOF2 : PVR_FB_R_SOF1) & H->vramMask;
	*end = *first + ((lines - 1) * (words + (skip ? skip - 1 : 0)) + words) * 4;  // (no skip after the last)
}

// ---- A renderer of the frontend's

// A render left out is drawn after all, or can't be any more
static void dcSkipUnready(struct DC* dc, unsigned at) {
	if (dc->skip.last[at].ready) {
		dc->skip.last[at].ready = false;
		--dc->skip.ready;
		for (uint32_t page = dc->skip.last[at].address >> 11; page <= (dc->skip.last[at].end - 1) >> 11; ++page) {
			uint8_t* here = &dc->skip.here[page & (dc->holly.vramMask >> 11)];
			*here = *here == at + 1 ? 0 : *here;
		}
	}
}

// The console started again, or a state loaded: nothing of the renders before counts, and the next are drawn (all
// of them where a state is loaded every frame)
static void dcSkipForget(struct DC* dc) {
	memset(dc->skip.last, 0, sizeof(dc->skip.last));
	memset(dc->skip.here, 0, sizeof(dc->skip.here));
	dc->skip.ready = dc->skip.still = dc->skip.run = dc->skip.field = 0;
	dc->skip.keep = dc->skip.keep > 60 ? dc->skip.keep : 60;
}

// Whether the render starting now is left out (dcSetFrameSkip())
static bool dcLeaveOut(struct DC* dc) {
	const struct Holly* H = &dc->holly;
	if (HOLLY_PVR(H, PVR_FB_W_SOF1) & 0x01000000) {
		return false;  // to a texture
	}
	// An interlaced frame's two fields, each a render of its own, go together
	uint32_t const scaler = HOLLY_PVR(H, PVR_SCALER_CTL);
	unsigned const field = scaler & 0x20000 ? (scaler & 0x40000 ? 2 : 1) : 0;
	bool const second = field && dc->skip.field && dc->skip.field != field;
	bool left = second && dc->skip.last[dc->skip.at].left;
	if (!second) {
		left = dc->skip.run < dc->skip.most && !dc->skip.keep;
		dc->skip.run = left ? dc->skip.run + 1 : 0;
		dc->skip.keep -= dc->skip.keep > 0;
	}
	dc->skip.field = second ? 0 : field;
	if (!left && !dc->skip.most && !dc->skip.last[dc->skip.at].render) {
		return false;
	}
	// (one place for each frame buffer, the oldest's for a new one)
	uint32_t const address = HOLLY_PVR(H, field == 2 ? PVR_FB_W_SOF2 : PVR_FB_W_SOF1) & H->vramMask;
	unsigned at = (dc->skip.at + 1) % 8;
	for (unsigned i = 0; i < 8; ++i) {
		at = dc->skip.last[i].render && dc->skip.last[i].address == address ? i : at;
	}
	dcSkipUnready(dc, at);
	dc->skip.at = at;
	dc->skip.last[at].address = address;
	dc->skip.last[at].render = dc->core.renders;
	dc->skip.last[at].left = left;
	uint32_t const lines = ((HOLLY_PVR(H, PVR_FB_Y_CLIP) >> 16) & 0x3FF) + 1, most = field ? 240 : 480;
	dc->skip.last[at].end = address + (lines < most ? lines : most) * (HOLLY_PVR(H, PVR_FB_W_LINESTRIDE) & 0x1FF) * 8;
	if (left && dc->skip.last[at].end > address) {
		dc->skip.last[at].ready = true;
		++dc->skip.ready;
		memcpy(dc->skip.last[at].pvr, H->pvr, sizeof(H->pvr));
		for (uint32_t page = address >> 11; page <= (dc->skip.last[at].end - 1) >> 11; ++page) {
			dc->skip.here[page & (H->vramMask >> 11)] = (uint8_t) (at + 1);
		}
	}
	return left;
}

// STARTRENDER: the frontend's renderer if it takes the render, else the CPU's
static void dcRender(struct DC* dc) {
	++dc->core.renders;
	if (dcLeaveOut(dc)) {
		return;
	}
	if (dc->renderer && dc->rendererLate && dcTaLate(dc)) {
		bool given = dc->renderer(dc->rendererUser, dc);
		dc->late.on = false;
		if (given) {
			return;
		}
	}
	dcTaSync(dc);
	if (dc->renderer) {
		hollyScene(&dc->holly, &dc->core, &dc->scene);
		if (dc->renderer(dc->rendererUser, dc)) {
			return;
		}
	}
	if (!dcRenderTiles(dc)) {
		hollyRender(&dc->holly, &dc->core);
	}
	if (dc->skip.most) {
		// What it wrote isn't over a frame buffer left out, which may share its pages from the other bank: and
		// what the console writes after it gets a number of its own
		for (uint32_t page = 0; page <= dc->holly.vramMask >> 12; ++page) {
			if (dc->core.written[page] == dc->core.renders) {
				dc->drawnBack[page] = dc->core.renders;
			}
		}
		++dc->core.renders;
	}
}

// A strobe of the tile accelerator: new lists may go over those of a render left out
static void dcSkipOver(struct DC* dc, uint32_t r) {
	for (unsigned i = 0; r == PVR_TA_LIST_INIT && dc->skip.ready && i < 8; ++i) {
		if (!((HOLLY_PVR(&dc->holly, PVR_TA_ISP_BASE) ^ dc->skip.last[i].pvr[PVR_PARAM_BASE >> 2]) & 0xF00000)) {
			dcSkipUnready(dc, i);
		}
	}
}

// Draws the render left out at this place in skip.last[], if it's ready
static __attribute__((noinline, cold)) void dcRenderLeft(struct DC* dc, unsigned at) {
	if (!dc->skip.last[at].ready) {
		return;
	}
	bool const late = dc->rendererLate;
	unsigned const run = dc->skip.run, field = dc->skip.field, newest = dc->skip.at;
	uint32_t now[0x800];
	dcTaSync(dc);
	memcpy(now, dc->holly.pvr, sizeof(now));
	memcpy(dc->holly.pvr, dc->skip.last[at].pvr, sizeof(now));
	dc->rendererLate = false;
	dc->skip.run = dc->skip.most;  // (not left out again)
	dc->skip.field = 0;
	dcRender(dc);
	dc->skip.run = run;
	dc->skip.field = field;
	dc->skip.at = newest;
	dc->rendererLate = late;
	memcpy(dc->holly.pvr, now, sizeof(now));
}

// The place in skip.last[] of the newest render to a field's frame buffer that the video output reads, or -1
static int dcSkipShown(const struct DC* dc, unsigned field) {
	uint32_t first, end;
	dcFramebufferSpan(dc, field, &first, &end);
	for (int i = 0; i < 8; ++i) {
		if (dc->skip.last[i].render && dc->skip.last[i].address == first) {
			return i;
		}
	}
	return -1;
}

// After a frame: one left out that would have been shown for a while now isn't followed by another
static void dcSkipStill(struct DC* dc) {
	if (!dc->skip.ready) {
		return;
	}
	int const at[2] = { dcSkipShown(dc, 1), dcSkipShown(dc, 0) };
	int const shown = at[1] >= 0 ? at[1] : at[0];
	if (shown < 0) {
		return;
	}
	dc->skip.still = dc->skip.shown == dc->skip.last[shown].render ? dc->skip.still + 1 : 0;
	dc->skip.shown = dc->skip.last[shown].render;
	for (unsigned i = 0; i < 2 && dc->skip.still >= 5; ++i) {
		if (at[i] >= 0 && (i || HOLLY_PVR(&dc->holly, PVR_SPG_CONTROL) & 0x10)) {
			dcRenderLeft(dc, (unsigned) at[i]);
		}
	}
}

void dcSetFrameSkip(struct DC* dc, unsigned most) {
	dc->skip.most = most;
}

bool dcFrameLeftOut(const struct DC* dc) {
	// (as gpuShow() finds the picture: in an interlaced mode either field's, the later one)
	int at = dcSkipShown(dc, 0), other = HOLLY_PVR(&dc->holly, PVR_SPG_CONTROL) & 0x10 ? dcSkipShown(dc, 1) : -1;
	if (at < 0 || (other >= 0 && (int32_t) (dc->skip.last[other].render - dc->skip.last[at].render) > 0)) {
		at = other;
	}
	return at >= 0 && dc->skip.last[at].left && !dcBlanked(dc) && !dcFramebufferWrittenSince(dc, dc->skip.last[at].render);
}

void dcSetRenderer(struct DC* dc, bool (*draw)(void* user, struct DC* dc), void* user) {
	dc->renderer = draw;
	dc->rendererUser = user;
	dc->rendererFetch = NULL;
	memset(dc->drawn, 0, sizeof(dc->drawn));
	memset(dc->drawnCopyAt, 0, sizeof(dc->drawnCopyAt));
}

void dcSetRendererFetch(struct DC* dc, void (*fetch)(void* user, struct DC* dc)) {
	dc->rendererFetch = fetch;
}

void dcDrawn(struct DC* dc, uint32_t first, uint32_t end) {
	for (uint32_t page = first >> 11; page <= (end - 1) >> 11; ++page) {
		uint32_t i = page & (dc->holly.vramMask >> 11);
		dc->drawn[i] = 1;
		dc->drawnAt[i] = dc->cpu.cycles;
	}
}

bool dcDrawnHere(const struct DC* dc, uint32_t first, uint32_t end) {
	for (uint32_t page = first >> 11; page <= (end - 1) >> 11; ++page) {
		if (dc->drawn[page & (dc->holly.vramMask >> 11)] == 1) {
			return true;
		}
	}
	return false;
}

void dcWriteDrawn(struct DC* dc, const uint32_t* pixels, unsigned width, unsigned height, const uint32_t* registers, uint32_t first, uint32_t end) {
	uint32_t* at = &HOLLY_PVR(&dc->holly, PVR_FB_W_CTRL);
	uint32_t now[DC_DRAWN_REGS], written[HOLLY_VRAM_MAX >> 12];
	dcTaSync(dc);  // (what its thread has still to write there comes before the picture)
	memcpy(now, at, sizeof(now));
	memcpy(written, dc->core.written, sizeof(written));
	memcpy(at, registers, sizeof(now));
	hollyWriteRender(&dc->holly, &dc->core, pixels, width, height);
	memcpy(at, now, sizeof(now));
	memcpy(dc->core.written, written, sizeof(written));
	for (uint32_t page = first >> 11; page <= (end - 1) >> 11; ++page) {
		uint32_t i = page & (dc->holly.vramMask >> 11);
		dc->drawn[i] = 2;
		dc->fetchedAt[i] = dc->cpu.cycles;
	}
}

void dcSetRendererLate(struct DC* dc, bool on) {
	dc->rendererLate = on;
}

void dcTextureLevel(const struct DC* dc, uint32_t tcw, uint32_t tsp, unsigned level, uint32_t* out, unsigned pitch) {
	hollyTextureLevel(&dc->holly, tcw, tsp, level, out, pitch);
}

void dcTextureSpan(const struct DC* dc, uint32_t tcw, uint32_t tsp, uint32_t* first, uint32_t* end) {
	hollyTextureSpan(&dc->holly, tcw, tsp, first, end);
}

static bool dcWrittenSince(const struct DC* dc, uint32_t first, uint32_t end, uint32_t render, const uint32_t* but) {
	uint32_t size = dc->holly.vramMask + 1;
	if (end - first >= size) {
		end = first + size;
	}
	for (uint32_t page = first >> 12; page <= (end - 1) >> 12; ++page) {
		uint32_t at = page & (dc->holly.vramMask >> 12), written = dc->core.written[at];
		if ((int32_t) (written - render) >= 0 && !(but && but[at] == written)) {
			return true;
		}
	}
	return false;
}

bool dcVramWrittenSince(const struct DC* dc, uint32_t first, uint32_t end, uint32_t render) {
	return dcWrittenSince(dc, first, end, render, NULL);
}

// Where a 32-bit path offset's word is by the 64-bit path, near enough to say which pages a span takes:
// in each 8 MB, the offsets below 4 MB are the even words, twice as far, and those above the odd ones
// (a NAOMI's 16 MB are two such)
static uint32_t path64(uint32_t a) {
	return (a & 0xFF800000u) | ((a & 0x3FFFFFu) << 1);
}

// Only the 4 KB pages that are all the picture's count: the ones it begins and ends in are shared, and
// KallistiOS's first texture begins in the last, so a render to it would lose the screen's picture
bool dcDrawnOverSince(const struct DC* dc, uint32_t first, uint32_t end, uint32_t render) {
	uint32_t from = path64(first), to = path64(end - 1) + 8;
	uint32_t whole = (from + 0xFFF) & ~0xFFFu, wholeEnd = to & ~0xFFFu;
	if (whole < wholeEnd) {  // (else too short to have a page of its own)
		from = whole;
		to = wholeEnd;
	}
	if (dcWrittenSince(dc, from, to, render, dc->drawnBack)) {
		return true;
	}
	whole = (first + 0x7FF) >> 11;
	wholeEnd = end >> 11;
	for (uint32_t i = whole < wholeEnd ? whole : first >> 11, last = whole < wholeEnd ? wholeEnd : ((end - 1) >> 11) + 1; i < last; ++i) {
		if ((int32_t) (dc->drawnLost[i & (dc->holly.vramMask >> 11)] - render) >= 0) {
			return true;
		}
	}
	return false;
}

bool dcFramebufferWrittenSince(const struct DC* dc, uint32_t render) {
	bool interlaced = HOLLY_PVR(&dc->holly, PVR_SPG_CONTROL) & 0x10;
	for (unsigned field = 0; field <= (interlaced ? 1u : 0u); ++field) {
		uint32_t first, end;
		dcFramebufferSpan(dc, field, &first, &end);
		if (dcDrawnOverSince(dc, first, end, render)) {
			return true;
		}
	}
	return false;
}

void dcPalette(const struct DC* dc, uint32_t* out) {
	for (uint32_t i = 0; i < 1024; ++i) {
		out[i] = corePalette(&dc->holly, i);
	}
}

void dcWriteRender(struct DC* dc, const uint32_t* pixels, unsigned width, unsigned height) {
	hollyWriteRender(&dc->holly, &dc->core, pixels, width, height);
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
