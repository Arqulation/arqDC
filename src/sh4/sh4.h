/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The SH-4: the Hitachi SH7091 of the Dreamcast, the NAOMI boards and the Atomiswave, an SH7750 with
// two more FPU instructions (FSCA and FSRRA). Its registers and state are here; the interpreter is
// sh4.inc, which the machine includes with its bus defined as macros (see the top of sh4.inc).
//
// Written from Renesas's SH-4 Software Manual (REJ09B0318-0600) and SH7750, SH7750S, SH7750R Group
// User's Manual: Hardware (R01UH0456EJ0702, once REJ09B0366); section numbers below are the software
// manual's.

#pragma once

#include <stdbool.h>
#include <stdint.h>

// SR (2.2.4). Bits outside SH4_SR_MASK read as 0 and can't be set.
enum {
	SH4_SR_T = 1u << 0,
	SH4_SR_S = 1u << 1,
	SH4_SR_IMASK = 0xFu << 4,
	SH4_SR_Q = 1u << 8,
	SH4_SR_M = 1u << 9,
	SH4_SR_FD = 1u << 15,
	SH4_SR_BL = 1u << 28,
	SH4_SR_RB = 1u << 29,
	SH4_SR_MD = 1u << 30,
	SH4_SR_MASK = 0x700083F3,
};

// FPSCR (6.3.2). The flag, enable and cause fields each hold the exceptions in the order of SH4_FPE_*.
enum {
	SH4_FPSCR_RM = 3u,  // 0: round to nearest, 1: round to zero (2 and 3 are reserved)
	SH4_FPSCR_FLAG_SHIFT = 2,
	SH4_FPSCR_ENABLE_SHIFT = 7,
	SH4_FPSCR_CAUSE_SHIFT = 12,
	SH4_FPSCR_DN = 1u << 18,  // denormalized numbers read and written as zero
	SH4_FPSCR_PR = 1u << 19,  // double precision
	SH4_FPSCR_SZ = 1u << 20,  // FMOV moves register pairs
	SH4_FPSCR_FR = 1u << 21,  // the register banks swapped
	SH4_FPSCR_MASK = 0x003FFFFF,
};
enum { SH4_FPE_I = 1, SH4_FPE_U = 2, SH4_FPE_O = 4, SH4_FPE_Z = 8, SH4_FPE_V = 16, SH4_FPE_E = 32 };

// Exception codes (EXPEVT and INTEVT, table 5.3) and where each goes from VBR.
enum {
	SH4_EXC_POWER_ON = 0x000,
	SH4_EXC_MANUAL_RESET = 0x020,
	SH4_EXC_TLB_MISS_READ = 0x040,
	SH4_EXC_TLB_MISS_WRITE = 0x060,
	SH4_EXC_INITIAL_PAGE_WRITE = 0x080,
	SH4_EXC_TLB_PROTECT_READ = 0x0A0,
	SH4_EXC_TLB_PROTECT_WRITE = 0x0C0,
	SH4_EXC_ADDRESS_READ = 0x0E0,
	SH4_EXC_ADDRESS_WRITE = 0x100,
	SH4_EXC_FPU = 0x120,
	SH4_EXC_TLB_MULTIPLE = 0x140,
	SH4_EXC_TRAPA = 0x160,
	SH4_EXC_ILLEGAL = 0x180,
	SH4_EXC_SLOT_ILLEGAL = 0x1A0,
	SH4_EXC_NMI = 0x1C0,
	SH4_EXC_USER_BREAK = 0x1E0,
	SH4_EXC_FPU_DISABLE = 0x800,
	SH4_EXC_SLOT_FPU_DISABLE = 0x820,
};
enum { SH4_VECTOR_GENERAL = 0x100, SH4_VECTOR_TLB_MISS = 0x400, SH4_VECTOR_INTERRUPT = 0x600 };

// The registers a program sees. R0-R7 are the bank SR selects (bank 1 when both MD and RB are set,
// bank 0 otherwise), and rbank the other one; FR0-FR15 are the bank FPSCR.FR selects, and xf the
// other. A change of SR or FPSCR swaps them, so the instructions always find their registers in
// the same place. A double DRn is fr[n] (its upper half) and fr[n + 1].
struct SH4Regs {
	uint32_t r[16];
	uint32_t rbank[8];
	uint32_t sr, gbr, vbr, ssr, spc, sgr, dbr;
	uint32_t mach, macl, pr, pc;
	uint32_t fpscr, fpul;
	uint32_t fr[16];
	uint32_t xf[16];
};

// One channel of the timer unit (TMU): TCNT as it was at the clock `since`, which is the last count
// while it runs.
struct SH4Timer {
	uint32_t tcor, tcnt;
	uint16_t tcr;
	uint64_t since;
};

// What the searches of the TLBs found, for the next ones in the same page (sh4TlbKey()'s): for the UTLB the entry,
// by the address's bits 17-10; for instruction fetches the last page alone, with its physical address and the
// offset's bits. It's not part of the CPU's state: a machine keeps it beside it, and clears it when the TLBs,
// PTEH or MMUCR may have changed.
enum { SH4_TLB_KEPT_PAGES = 256 };
struct SH4TlbKept {
	struct {
		uint32_t key, entry;
	} utlb[SH4_TLB_KEPT_PAGES];
	struct {
		uint32_t key, page, offset;
	} fetch;
};

// The CPU's state: one flat struct, saved and loaded as it stands.
struct SH4 {
	struct SH4Regs regs;
	// The exception registers of the cache and TLB controller (CCN): what the last exception or
	// interrupt was, TRAPA's number, the address that faulted.
	uint32_t expevt, intevt, tra, tea;
	// The CCN's control registers.
	uint32_t pteh, ptel, ptea, ttb, mmucr, ccr, qacr[2];
	// The store queues (SQ0 and SQ1, 8 longwords each), written at 0xE0000000-0xE3FFFFFF and sent out by PREF.
	uint32_t sq[2][8];
	// The MMU's TLBs (section 3): the unified TLB's 64 entries and the instruction TLB's 4, each with its
	// address array (VPN in bits 31-10, ASID in 7-0), data array 1 (PTEL's layout: PPN, V, SZ, PR, C, D,
	// SH, WT; the ITLB's PR is the one bit 6, without D or WT) and data array 2 (PTEA's: TC, SA). utlbLast
	// is the UTLB entry that matched last, looked at first.
	struct SH4Tlb {
		uint32_t address, data, assist;
	} utlb[64], itlb[4];
	uint32_t utlbLast;
	// The half of the operand cache that is RAM when CCR.ORA is set (the hardware manual's 4.3.6): RAM
	// areas 1 and 2, 4 KB each, at H'7C000000-H'7FFFFFFF
	uint8_t ocram[8192];
	uint64_t cycles;  // clocks of the CPU core (Iφ) spent so far
	uint32_t at;      // where an exception taken now returns to: the instruction, or for its delay slot the branch
	bool sleeping;    // SLEEP ran; an interrupt wakes it

	// The on-chip modules (sh4mod.inc). The bus state controller (BSC), with the refresh timer's RTCNT
	// and RFCR as they were at the clock refreshSince, the last count while it runs.
	uint32_t bcr1, wcr1, wcr2, wcr3, mcr, pctra, pctrb;
	uint16_t bcr2, pcr, rtcsr, rtcnt, rtcor, rfcr, pdtra, pdtrb, gpioic;
	uint64_t refreshSince;
	// The clock pulse generator (CPG) and the watchdog timer, and the core clocks (Iφ) in a clock of
	// the bus (Bφ, CKIO) and of the peripheral modules (Pφ), from FRQCR.
	uint16_t frqcr;
	uint8_t stbcr, stbcr2, wtcnt, wtcsr;
	uint32_t busClocks, peripheralClocks;
	// The real-time clock's registers (R64CNT to RCR2, by address), not counting yet.
	uint16_t rtc[16];
	// The interrupt controller (INTC): ICR, IPRA-IPRC; the level on the IRL pins (0-15, decoded); and
	// the request it would take now, if any (level 0 for none).
	uint16_t icr, ipr[3];
	uint8_t irl;
	uint8_t interruptLevel;
	uint16_t interruptCode;
	// The timer unit (TMU)
	uint8_t tocr, tstr;
	struct SH4Timer tmu[3];
	uint32_t tcpr2;
	// The DMA controller's registers (DMAC), channels 0-3; it doesn't transfer yet.
	uint32_t sar[4], dar[4], dmatcr[4], chcr[4], dmaor;
	// The serial interface (SCI) and the one with FIFOs (SCIF).
	uint8_t scsmr1, scbrr1, scscr1, sctdr1, scssr1, scrdr1, scscmr1, scsptr1;
	uint16_t scsmr2, scscr2, scfsr2, scfcr2, scsptr2, sclsr2;
	uint8_t scbrr2;
	// The user break controller (UBC) and the debug interface (H-UDI): registers only.
	uint32_t bara, barb, bdrb, bdmrb, sddr;
	uint16_t bbra, bbrb, brcr, sdir;
	uint8_t bamra, bamrb;
	// The next clock a module needs looking at (a timer's underflow with its interrupt enabled), and
	// the latest the machine has asked to be called back by (sh4StopBy()).
	uint64_t nextEvent, deadline;
};
