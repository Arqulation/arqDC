/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The SH7750's on-chip modules other than the cache and TLB controller, from its hardware manual
// (R01UH0456EJ0702; section numbers below are its own): the bus state controller with the refresh timer
// and port A (13, 18), the clock pulse generator and the watchdog's registers (10), the interrupt
// controller (19), the timer unit (12), and the registers of the real-time clock (11), the DMA controller
// (14), the serial interfaces (15, 16), the user break controller (20) and the debug interface (21).
// Part of sh4.inc; the machine sees them through:
//   SH4_PORT_A(S)            the levels the board puts on port A's 16 pins (default: none, all high)
//   SH4_PORT_A_WRITTEN(S)    port A's data or control written (default: nothing)
//   SH4_SERIAL_OUT(S, byte)  a byte the SCIF sends (default: dropped)
//   SH4_SERIAL_WAITING(S)    how many bytes have reached the SCIF and wait for it to receive them
//                            (default: none)
//   SH4_SERIAL_IN(S)         the first of them, taken (default: 0)
//   SH4_SERIAL_IDLE(S)       whether the line has been quiet 15 bit times since the last byte reached
//                            the SCIF (default: yes)
//   SH4_SERIAL_NEXT(S)       the clock the next byte reaches the SCIF, or the line turns quiet
//                            (default: UINT64_MAX, never)
//   sh4SerialArrived(S)      the bytes on their way changed: the receive interrupt and the clock the
//                            next one arrives looked at again
//   sh4SetIrl(S, level)      the interrupt level on the IRL pins, 0 (none) to 15
//   sh4StopBy(S, clock)      the latest clock the CPU may run to before sh4Step() comes back to it
//
// Not here yet: the watchdog and the real-time clock counting, DMA transfers, the SCI's receiving and
// its interrupts, the SCIF's errors and break, sending taking time, ICR.IRLM (the IRL pins as four separate interrupts), NMI, the user
// break, the GPIO interrupt. A timer counts from its start, not from the prescaler's phase.

#ifndef SH4_PORT_A
#define SH4_PORT_A(S) 0xFFFFu
#endif
#ifndef SH4_PORT_A_WRITTEN
#define SH4_PORT_A_WRITTEN(S) ((void) 0)
#endif
#ifndef SH4_SERIAL_OUT
#define SH4_SERIAL_OUT(S, byte) ((void) 0)
#endif
#ifndef SH4_SERIAL_WAITING
#define SH4_SERIAL_WAITING(S) 0u
#endif
#ifndef SH4_SERIAL_IN
#define SH4_SERIAL_IN(S) 0u
#endif
#ifndef SH4_SERIAL_IDLE
#define SH4_SERIAL_IDLE(S) 1
#endif
#ifndef SH4_SERIAL_NEXT
#define SH4_SERIAL_NEXT(S) UINT64_MAX
#endif

// SCSCR2's bits and SCFSR2's (16.2.5, 16.2.7)
enum { SH4_SCIF_TIE = 1u << 7, SH4_SCIF_RIE = 1u << 6, SH4_SCIF_RE = 1u << 4 };
enum { SH4_SCIF_TEND = 1u << 6, SH4_SCIF_TDFE = 1u << 5, SH4_SCIF_RDF = 1u << 1, SH4_SCIF_DR = 1u << 0 };

// TCR's bits (12.2.6), and RTCSR's (13.2.11)
enum { SH4_TCR_UNIE = 1u << 5, SH4_TCR_UNF = 1u << 8, SH4_TCR_ICPF = 1u << 9 };
enum { SH4_RTCSR_LMTS = 1u << 0, SH4_RTCSR_OVIE = 1u << 1, SH4_RTCSR_OVF = 1u << 2, SH4_RTCSR_CMIE = 1u << 6, SH4_RTCSR_CMF = 1u << 7 };
#define SH4_NEVER UINT64_MAX

// ---- The clocks (10.4.1)

// FRQCR's divisors: IFC and BFC from 1 (1, 2, 3, 4, 6, 8), PFC from 2 (2, 3, 4, 6, 8); 0 for a setting
// the manual prohibits.
static inline uint32_t sh4ClockDivisor(unsigned field, bool peripheral) {
	static const uint8_t divisors[2][8] = { { 1, 2, 3, 4, 6, 8, 0, 0 }, { 2, 3, 4, 6, 8, 0, 0, 0 } };
	return divisors[peripheral][field & 7];
}

// The core clocks in a bus clock and in a peripheral clock: the divisors of table 10.4 all make whole
// numbers. A prohibited setting keeps the clocks as they were.
static void sh4SetClocks(struct SH4* S) {
	uint32_t i = sh4ClockDivisor(S->frqcr >> 6, false), b = sh4ClockDivisor(S->frqcr >> 3, false);
	uint32_t p = sh4ClockDivisor(S->frqcr, true);
	if (i && b && p && b % i == 0 && p % i == 0) {
		S->busClocks = b / i;
		S->peripheralClocks = p / i;
	}
}

// ---- The refresh timer (13.2.11-13.2.14)

// RTCNT counts up on CKIO / 4 to CKIO / 4096 (RTCSR.CKS); when it reaches RTCOR's lower 8 bits it is
// cleared on the same count (13.3.6: RTCNT one below RTCOR refreshes at once), CMF is set and RFCR
// counts one refresh. RFCR past its limit (1024, or 512 with LMTS) is cleared and sets OVF.
static uint64_t sh4RefreshPeriod(struct SH4* S) {
	static const uint16_t dividers[8] = { 0, 4, 16, 64, 256, 1024, 2048, 4096 };
	return (uint64_t) dividers[(S->rtcsr >> 3) & 7] * S->busClocks;
}

// Brings RTCNT, RFCR and the flags up to the current clock.
static void sh4RefreshSync(struct SH4* S) {
	uint64_t period = sh4RefreshPeriod(S);
	if (!period) {
		S->refreshSince = S->cycles;
		return;
	}
	uint64_t counts = (S->cycles - S->refreshSince) / period;
	if (!counts) {
		return;
	}
	S->refreshSince += counts * period;
	uint32_t compare = S->rtcor & 0xFF, cycle = compare ? compare : 256;
	uint32_t toMatch = (compare - S->rtcnt) & 0xFF;
	if (!toMatch) {
		toMatch = 256;
	}
	if (counts < toMatch) {
		S->rtcnt = (uint16_t) ((S->rtcnt + counts) & 0xFF);
		return;
	}
	counts -= toMatch;
	uint64_t matches = 1 + counts / cycle;
	S->rtcnt = (uint16_t) (counts % cycle);
	uint32_t limit = S->rtcsr & SH4_RTCSR_LMTS ? 512 : 1024;
	uint64_t total = S->rfcr + matches;
	S->rtcsr |= SH4_RTCSR_CMF;
	if (total >= limit) {
		S->rtcsr |= SH4_RTCSR_OVF;
	}
	S->rfcr = (uint16_t) (total % limit);
}

// The clock of the next compare match (or overflow, when that is the interrupt enabled).
static uint64_t sh4RefreshNext(struct SH4* S) {
	uint64_t period = sh4RefreshPeriod(S);
	bool cm = (S->rtcsr & SH4_RTCSR_CMIE) && !(S->rtcsr & SH4_RTCSR_CMF);
	bool ov = (S->rtcsr & SH4_RTCSR_OVIE) && !(S->rtcsr & SH4_RTCSR_OVF);
	if (!period || (!cm && !ov)) {
		return SH4_NEVER;
	}
	uint32_t compare = S->rtcor & 0xFF, cycle = compare ? compare : 256;
	uint64_t toMatch = (compare - S->rtcnt) & 0xFF;
	if (!toMatch) {
		toMatch = 256;
	}
	if (!cm) {
		uint32_t limit = S->rtcsr & SH4_RTCSR_LMTS ? 512 : 1024;
		toMatch += (uint64_t) (limit - 1 - S->rfcr % limit) * cycle;
	}
	return S->refreshSince + toMatch * period;
}

// ---- The timer unit (12)

// A channel's count clock in core clocks: Pφ / 4 to Pφ / 1024 (TPSC); 0 for the RTC's clock and the
// external one, which don't count here.
static uint64_t sh4TimerPeriod(struct SH4* S, unsigned n) {
	unsigned tpsc = S->tmu[n].tcr & 7;
	return tpsc <= 4 ? (uint64_t) S->peripheralClocks << (2 + 2 * tpsc) : 0;
}

static inline bool sh4TimerCounting(struct SH4* S, unsigned n) {
	return ((S->tstr >> n) & 1) && sh4TimerPeriod(S, n);
}

// Brings TCNTn up to the current clock: down by one a count; past 0 it takes TCOR again and sets UNF.
static void sh4TimerSync(struct SH4* S, unsigned n) {
	struct SH4Timer* t = &S->tmu[n];
	if (!sh4TimerCounting(S, n)) {
		t->since = S->cycles;
		return;
	}
	uint64_t period = sh4TimerPeriod(S, n), counts = (S->cycles - t->since) / period;
	if (!counts) {
		return;
	}
	t->since += counts * period;
	if (counts <= t->tcnt) {
		t->tcnt -= (uint32_t) counts;
		return;
	}
	counts -= (uint64_t) t->tcnt + 1;
	t->tcr |= SH4_TCR_UNF;
	t->tcnt = t->tcor - (uint32_t) (counts % ((uint64_t) t->tcor + 1));
}

// The clock of a channel's next underflow, if it would interrupt.
static uint64_t sh4TimerNext(struct SH4* S, unsigned n) {
	const struct SH4Timer* t = &S->tmu[n];
	if (!sh4TimerCounting(S, n) || !(t->tcr & SH4_TCR_UNIE) || (t->tcr & SH4_TCR_UNF)) {
		return SH4_NEVER;
	}
	return t->since + ((uint64_t) t->tcnt + 1) * sh4TimerPeriod(S, n);
}

// ---- The SCIF's receiving (16)
//
// What waits to be received is in the receive FIFO, 16 bytes of it, while the receiver's on (SCSCR2.RE):
// SCFDR2's low bits count it, and SCFSR2 has RDF once it holds as many as SCFCR2.RTRG asks for (1, 4, 8
// or 14), DR while it holds fewer and the line has been quiet 15 bit times since the last byte came
// (the end of what was sent, for a CPU waiting on a FIFO that doesn't fill up). Both follow the FIFO
// rather than being kept: what the CPU clears comes back while the bytes are still there. So do TDFE
// and TEND, as sending takes no time: the transmit FIFO's always empty, and the last byte sent.

static unsigned sh4ScifReceived(struct SH4* S) {
	if (!(S->scscr2 & SH4_SCIF_RE)) {
		return 0;
	}
	unsigned n = SH4_SERIAL_WAITING(S);
	return n < 16 ? n : 16;
}

static uint16_t sh4ScifStatus(struct SH4* S) {
	static const uint8_t trigger[4] = { 1, 4, 8, 14 };
	unsigned n = sh4ScifReceived(S);
	return (uint16_t) ((S->scfsr2 & ~(SH4_SCIF_RDF | SH4_SCIF_DR)) | SH4_SCIF_TEND | SH4_SCIF_TDFE | (n >= trigger[(S->scfcr2 >> 6) & 3] ? SH4_SCIF_RDF : n && SH4_SERIAL_IDLE(S) ? SH4_SCIF_DR : 0));
}

// ---- The interrupt controller (19)

// The request to take: the highest level, and among equal levels the first in table 19.5's order (IRL,
// then the modules). Kept in interruptLevel and interruptCode, which sh4Step() checks.
static void sh4UpdateInterrupts(struct SH4* S) {
	unsigned level = 0;
	uint32_t code = 0;
#define SH4_REQUEST(on, lvl, c)            \
	do {                                   \
		unsigned l_ = (lvl);               \
		if ((on) && l_ > level) {          \
			level = l_;                    \
			code = (c);                    \
		}                                  \
	} while (0)
	SH4_REQUEST(S->irl, S->irl, 0x200 + (15 - S->irl) * 0x20);
	for (unsigned n = 0; n < 3; ++n) {
		uint16_t tcr = S->tmu[n].tcr;
		SH4_REQUEST((tcr & SH4_TCR_UNF) && (tcr & SH4_TCR_UNIE), (S->ipr[0] >> (12 - 4 * n)) & 15, 0x400 + 0x20 * n);
	}
	SH4_REQUEST((S->tmu[2].tcr & SH4_TCR_ICPF) && (S->tmu[2].tcr & 0xC0) == 0xC0, (S->ipr[0] >> 4) & 15, 0x460);
	SH4_REQUEST((S->rtcsr & SH4_RTCSR_CMF) && (S->rtcsr & SH4_RTCSR_CMIE), (S->ipr[1] >> 8) & 15, 0x580);
	SH4_REQUEST((S->rtcsr & SH4_RTCSR_OVF) && (S->rtcsr & SH4_RTCSR_OVIE), (S->ipr[1] >> 8) & 15, 0x5A0);
	// the DMA controller's channels at their transfers' ends (CHCR's TE with its IE)
	for (unsigned n = 0; n < 4; ++n) {
		SH4_REQUEST((S->chcr[n] & 6) == 6, (S->ipr[2] >> 12) & 15, 0x640 + 0x20 * n);
	}
	if (S->scscr2 & (SH4_SCIF_RIE | SH4_SCIF_TIE)) {
		uint16_t status = sh4ScifStatus(S);
		SH4_REQUEST((S->scscr2 & SH4_SCIF_RIE) && (status & (SH4_SCIF_RDF | SH4_SCIF_DR)), (S->ipr[2] >> 4) & 15, 0x720);
		SH4_REQUEST((S->scscr2 & SH4_SCIF_TIE) && (status & SH4_SCIF_TDFE), (S->ipr[2] >> 4) & 15, 0x760);
	}
#undef SH4_REQUEST
	S->interruptLevel = (uint8_t) level;
	S->interruptCode = (uint16_t) code;
}

// Works out the next clock any module needs: an underflow or a compare match that interrupts, or the
// machine's deadline.
static void sh4ScheduleModules(struct SH4* S) {
	uint64_t next = S->deadline;
	for (unsigned n = 0; n < 3; ++n) {
		uint64_t t = sh4TimerNext(S, n);
		next = t < next ? t : next;
	}
	uint64_t r = sh4RefreshNext(S);
	next = r < next ? r : next;
	uint64_t serial = SH4_SERIAL_NEXT(S);
	S->nextEvent = serial < next ? serial : next;
}

// The bytes on their way to the SCIF changed (the machine's SH4_SERIAL_WAITING() and SH4_SERIAL_NEXT())
static inline void sh4SerialArrived(struct SH4* S) {
	sh4UpdateInterrupts(S);
	sh4ScheduleModules(S);
}

// At nextEvent: the counters brought up to date, the requests and the next event worked out again.
static void sh4ModuleEvents(struct SH4* S) {
	for (unsigned n = 0; n < 3; ++n) {
		sh4TimerSync(S, n);
	}
	sh4RefreshSync(S);
	sh4UpdateInterrupts(S);
	sh4ScheduleModules(S);
}

// For the machine: the level its interrupt lines put on the IRL pins (0 for none).
static inline void sh4SetIrl(struct SH4* S, unsigned level) {
	S->irl = (uint8_t) (level & 15);
	sh4UpdateInterrupts(S);
}

// For the machine: sh4Step() comes back by this clock, so whatever the machine times happens on time
// (a sleeping CPU skips ahead to the next event, no further).
static inline void sh4StopBy(struct SH4* S, uint64_t clock) {
	S->deadline = clock;
	sh4ScheduleModules(S);
}

// ---- Resets

// The modules' values after a reset (appendix A); the undefined ones are 0. A manual reset sets the
// interrupt controller, the timers, the serial interfaces and the DMA controller's control registers;
// a power-on reset sets the rest too. FRQCR's power-on value is the Dreamcast's clock mode: H'0E0A, the
// CPU at 6 times the input clock, the bus at 3 and the peripherals at 3/2 (200, 100 and 50 MHz from
// 33.3; table 10.3).
static void sh4ModulesReset(struct SH4* S, bool powerOn) {
	if (powerOn) {
		S->bcr2 = 0x3FFC;
		S->wcr1 = 0x77777777;
		S->wcr2 = 0xFFFEEFFF;
		S->wcr3 = 0x07777777;
		S->frqcr = 0x0E0A;
		S->busClocks = 2;
		S->peripheralClocks = 4;
		S->sdir = 0xFFFF;
		S->deadline = SH4_NEVER;
		S->refreshSince = S->cycles;
	}
	S->icr = 0;
	memset(S->ipr, 0, sizeof(S->ipr));
	S->tocr = S->tstr = 0;
	for (unsigned n = 0; n < 3; ++n) {
		S->tmu[n] = (struct SH4Timer) { 0xFFFFFFFF, 0xFFFFFFFF, 0, S->cycles };
	}
	for (unsigned n = 0; n < 4; ++n) {
		S->chcr[n] = 0;
	}
	S->dmaor = 0;
	S->scsmr1 = 0, S->scbrr1 = 0xFF, S->scscr1 = 0, S->sctdr1 = 0xFF, S->scssr1 = 0x84, S->scrdr1 = 0;
	S->scscmr1 = 0, S->scsptr1 = 0;
	S->scsmr2 = 0, S->scbrr2 = 0xFF, S->scscr2 = 0, S->scfsr2 = 0x0060, S->scfcr2 = 0, S->scsptr2 = 0;
	S->sclsr2 = 0;
	S->rtc[0x38 >> 2] = 0;                  // RCR1
	S->rtc[0x3C >> 2] = powerOn ? 0x09 : 0;  // RCR2
	sh4UpdateInterrupts(S);
	sh4ScheduleModules(S);
}

// ---- The registers

// A flag bit that software can only clear: writing 0 clears it, writing 1 leaves it.
static inline uint32_t sh4ClearOnly(uint32_t old, uint32_t v, uint32_t flags) {
	return (old & ~flags) | (old & v & flags);
}

// A read of the modules' registers; *known false for an address none of them has.
static uint32_t sh4ModuleRead(struct SH4* S, uint32_t a, unsigned size, bool* known) {
	*known = true;
	switch (a) {
	// UBC (20.2)
	case 0xFF200000: return S->bara;
	case 0xFF200004: return S->bamra;
	case 0xFF200008: return S->bbra;
	case 0xFF20000C: return S->barb;
	case 0xFF200010: return S->bamrb;
	case 0xFF200014: return S->bbrb;
	case 0xFF200018: return S->bdrb;
	case 0xFF20001C: return S->bdmrb;
	case 0xFF200020: return S->brcr;
	// BSC (13.2)
	case 0xFF800000: return S->bcr1;
	case 0xFF800004: return S->bcr2;
	case 0xFF800008: return S->wcr1;
	case 0xFF80000C: return S->wcr2;
	case 0xFF800010: return S->wcr3;
	case 0xFF800014: return S->mcr;
	case 0xFF800018: return S->pcr;
	case 0xFF80001C: sh4RefreshSync(S); return S->rtcsr;
	case 0xFF800020: sh4RefreshSync(S); return S->rtcnt;
	case 0xFF800024: return S->rtcor;
	case 0xFF800028: sh4RefreshSync(S); return S->rfcr;
	case 0xFF80002C: return S->pctra;
	case 0xFF800030: {
		// an output pin reads what was written, an input the board's level (18.2.2)
		uint16_t out = 0;
		for (unsigned i = 0; i < 16; ++i) {
			out |= (uint16_t) (((S->pctra >> (2 * i)) & 1) << i);
		}
		return (S->pdtra & out) | ((uint16_t) SH4_PORT_A(S) & ~out);
	}
	case 0xFF800040: return S->pctrb;
	case 0xFF800044: return S->pdtrb;
	case 0xFF800048: return S->gpioic;
	// DMAC (14.2)
	case 0xFFA00040: return S->dmaor;
	// CPG (10.4)
	case 0xFFC00000: return S->frqcr;
	case 0xFFC00004: return S->stbcr;
	case 0xFFC00008: return S->wtcnt;
	case 0xFFC0000C: return S->wtcsr;
	case 0xFFC00010: return S->stbcr2;
	// INTC (19.3)
	case 0xFFD00000: return S->icr;
	case 0xFFD00004: return S->ipr[0];
	case 0xFFD00008: return S->ipr[1];
	case 0xFFD0000C: return S->ipr[2];
	// TMU (12.2)
	case 0xFFD80000: return S->tocr;
	case 0xFFD80004: return S->tstr;
	case 0xFFD8002C: return S->tcpr2;
	// SCI (15.2)
	case 0xFFE00000: return S->scsmr1;
	case 0xFFE00004: return S->scbrr1;
	case 0xFFE00008: return S->scscr1;
	case 0xFFE0000C: return S->sctdr1;
	case 0xFFE00010: return S->scssr1;
	case 0xFFE00014: return S->scrdr1;
	case 0xFFE00018: return S->scscmr1;
	case 0xFFE0001C: return S->scsptr1;
	// SCIF (16.2): sending takes no time (the transmit FIFO's always empty)
	case 0xFFE80000: return S->scsmr2;
	case 0xFFE80004: return S->scbrr2;
	case 0xFFE80008: return S->scscr2;
	case 0xFFE80010: return sh4ScifStatus(S);
	case 0xFFE80014: {
		// SCFRDR2: the receive FIFO's first byte (when it's empty, what's there is undefined: 0)
		uint32_t v = sh4ScifReceived(S) ? SH4_SERIAL_IN(S) & 0xFF : 0;
		sh4SerialArrived(S);
		return v;
	}
	case 0xFFE80018: return S->scfcr2;
	case 0xFFE8001C: return sh4ScifReceived(S);  // SCFDR2: the receive FIFO's count
	case 0xFFE80020: return S->scsptr2;
	case 0xFFE80024: return S->sclsr2;
	// H-UDI (21.2)
	case 0xFFF00000: return S->sdir;
	case 0xFFF00008: return S->sddr;
	}
	if (a >= 0xFFA00000 && a < 0xFFA00040) {
		unsigned n = (a >> 4) & 3;
		switch (a & 15) {
		case 0x0: return S->sar[n];
		case 0x4: return S->dar[n];
		case 0x8: return S->dmatcr[n];
		case 0xC: return S->chcr[n];
		}
	}
	if (a >= 0xFFC80000 && a < 0xFFC80040 && !(a & 3)) {
		return S->rtc[(a >> 2) & 15];
	}
	if (a >= 0xFFD80008 && a < 0xFFD8002C) {
		unsigned n = (a - 0xFFD80008) / 12;
		sh4TimerSync(S, n);
		switch ((a - 0xFFD80008) % 12) {
		case 0: return S->tmu[n].tcor;
		case 4: return S->tmu[n].tcnt;
		case 8: return S->tmu[n].tcr;
		}
	}
	(void) size;
	*known = false;
	return 0;
}

// A write to the modules' registers; false for an address none of them has. The refresh timer's
// registers take a word with B'10100101 in the upper byte (B'101001 in the upper 6 bits for RFCR), and
// the watchdog's H'5A (WTCNT) or H'A5 (WTCSR): other writes are ignored (13.2.15, 10.5).
static bool sh4ModuleWrite(struct SH4* S, uint32_t a, unsigned size, uint32_t v) {
	if ((a & 0xFFFB0000) == 0xFF900000) {
		return true;  // SDMR2 and SDMR3 (13.2.10): the address sets the SDRAM's mode, which isn't modelled
	}
	switch (a) {
	case 0xFF200000: S->bara = v; return true;
	case 0xFF200004: S->bamra = (uint8_t) v; return true;
	case 0xFF200008: S->bbra = (uint16_t) (v & 0x7F); return true;
	case 0xFF20000C: S->barb = v; return true;
	case 0xFF200010: S->bamrb = (uint8_t) v; return true;
	case 0xFF200014: S->bbrb = (uint16_t) (v & 0x7F); return true;
	case 0xFF200018: S->bdrb = v; return true;
	case 0xFF20001C: S->bdmrb = v; return true;
	case 0xFF200020: S->brcr = (uint16_t) v; return true;
	case 0xFF800000: S->bcr1 = v; return true;
	case 0xFF800004: S->bcr2 = (uint16_t) v; return true;
	case 0xFF800008: S->wcr1 = v; return true;
	case 0xFF80000C: S->wcr2 = v; return true;
	case 0xFF800010: S->wcr3 = v; return true;
	case 0xFF800014: S->mcr = v; return true;
	case 0xFF800018: S->pcr = (uint16_t) v; return true;
	case 0xFF80001C:
	case 0xFF800020:
	case 0xFF800024:
		if (size == 2 && (v & 0xFF00) == 0xA500) {
			sh4RefreshSync(S);
			if (a == 0xFF80001C) {
				uint16_t flags = SH4_RTCSR_CMF | SH4_RTCSR_OVF;
				S->rtcsr = (uint16_t) (sh4ClearOnly(S->rtcsr & flags, v, flags) | (v & 0xFF & ~flags));
			} else if (a == 0xFF800020) {
				S->rtcnt = (uint16_t) (v & 0xFF);
			} else {
				S->rtcor = (uint16_t) (v & 0xFF);
			}
			S->refreshSince = S->cycles;
			sh4UpdateInterrupts(S);
			sh4ScheduleModules(S);
		}
		return true;
	case 0xFF800028:
		if (size == 2 && (v & 0xFC00) == 0xA400) {
			sh4RefreshSync(S);
			S->rfcr = (uint16_t) (v & 0x3FF);
			sh4ScheduleModules(S);
		}
		return true;
	case 0xFF80002C: S->pctra = v; SH4_PORT_A_WRITTEN(S); return true;
	case 0xFF800030: S->pdtra = (uint16_t) v; SH4_PORT_A_WRITTEN(S); return true;
	case 0xFF800040: S->pctrb = v; return true;
	case 0xFF800044: S->pdtrb = (uint16_t) v; return true;
	case 0xFF800048: S->gpioic = (uint16_t) v; return true;
	case 0xFFA00040: S->dmaor = v & 0x8307; return true;
	case 0xFFC00000:
		for (unsigned n = 0; n < 3; ++n) {
			sh4TimerSync(S, n);
		}
		sh4RefreshSync(S);
		S->frqcr = (uint16_t) (v & 0x0FFF);
		sh4SetClocks(S);
		sh4ScheduleModules(S);
		return true;
	case 0xFFC00004: S->stbcr = (uint8_t) v; return true;
	case 0xFFC00008:
		if (size == 2 && (v & 0xFF00) == 0x5A00) {
			S->wtcnt = (uint8_t) v;
		}
		return true;
	case 0xFFC0000C:
		if (size == 2 && (v & 0xFF00) == 0xA500) {
			S->wtcsr = (uint8_t) v;
		}
		return true;
	case 0xFFC00010: S->stbcr2 = (uint8_t) v; return true;
	case 0xFFD00000: S->icr = (uint16_t) ((S->icr & 0x8000) | (v & 0x4380)); return true;  // NMIL reads the pin
	case 0xFFD00004:
	case 0xFFD00008:
	case 0xFFD0000C:
		S->ipr[((a >> 2) & 3) - 1] = (uint16_t) v;
		sh4UpdateInterrupts(S);
		return true;
	case 0xFFD80000: S->tocr = (uint8_t) (v & 1); return true;
	case 0xFFD80004:
		for (unsigned n = 0; n < 3; ++n) {
			sh4TimerSync(S, n);
			if ((v >> n) & 1 & ~(S->tstr >> n)) {
				S->tmu[n].since = S->cycles;  // a channel started counts from here
			}
		}
		S->tstr = (uint8_t) (v & 7);
		sh4ScheduleModules(S);
		return true;
	case 0xFFD8002C: return true;  // TCPR2 is read-only
	case 0xFFE00000: S->scsmr1 = (uint8_t) v; return true;
	case 0xFFE00004: S->scbrr1 = (uint8_t) v; return true;
	case 0xFFE00008: S->scscr1 = (uint8_t) v; return true;
	case 0xFFE0000C: S->sctdr1 = (uint8_t) v; return true;
	case 0xFFE00010: S->scssr1 = (uint8_t) ((S->scssr1 & 0x06) | (S->scssr1 & v & 0xF8) | (v & 1)); return true;
	case 0xFFE00018: S->scscmr1 = (uint8_t) v; return true;
	case 0xFFE0001C: S->scsptr1 = (uint8_t) v; return true;
	case 0xFFE80000: S->scsmr2 = (uint16_t) (v & 0x7B); return true;
	case 0xFFE80004: S->scbrr2 = (uint8_t) v; return true;
	case 0xFFE80008:
		S->scscr2 = (uint16_t) (v & 0xFA);
		sh4UpdateInterrupts(S);
		return true;
	case 0xFFE8000C:
		// sent at once: the FIFO is empty again, and the end of sending flagged
		SH4_SERIAL_OUT(S, (uint8_t) v);
		S->scfsr2 |= 0x60;
		sh4SerialArrived(S);  // (what's sent may be answered)
		return true;
	case 0xFFE80010:
		S->scfsr2 = (uint16_t) sh4ClearOnly(S->scfsr2, v, 0xF3);
		sh4UpdateInterrupts(S);
		return true;
	case 0xFFE80018: S->scfcr2 = (uint16_t) (v & 0x07FF & ~6); return true;  // RFRST and TFRST read as 0
	case 0xFFE80020: S->scsptr2 = (uint16_t) (v & 0xF3); return true;
	case 0xFFE80024: S->sclsr2 = (uint16_t) sh4ClearOnly(S->sclsr2, v, 1); return true;
	case 0xFFF00000: return true;  // SDIR is written from the debug interface only
	case 0xFFF00008: S->sddr = v; return true;
	}
	if (a >= 0xFFA00000 && a < 0xFFA00040) {
		unsigned n = (a >> 4) & 3;
		switch (a & 15) {
		case 0x0: S->sar[n] = v; return true;
		case 0x4: S->dar[n] = v; return true;
		case 0x8: S->dmatcr[n] = v & 0xFFFFFF; return true;
		case 0xC:
			S->chcr[n] = sh4ClearOnly(S->chcr[n] & 2, v, 2) | (v & ~2u);  // TE can only be cleared
			sh4UpdateInterrupts(S);
			return true;
		}
	}
	if (a >= 0xFFC80000 && a < 0xFFC80040 && !(a & 3)) {
		S->rtc[(a >> 2) & 15] = (uint16_t) v;
		return true;
	}
	if (a >= 0xFFD80008 && a < 0xFFD8002C) {
		unsigned n = (a - 0xFFD80008) / 12;
		struct SH4Timer* t = &S->tmu[n];
		sh4TimerSync(S, n);
		switch ((a - 0xFFD80008) % 12) {
		case 0: t->tcor = v; break;
		case 4:
			t->tcnt = v;
			t->since = S->cycles;
			break;
		case 8: {
			// UNIE, CKEG and TPSC; and channel 2's ICPE
			uint16_t flags = SH4_TCR_UNF | (n == 2 ? SH4_TCR_ICPF : 0), bits = n == 2 ? 0xFF : 0x3F;
			uint16_t old = t->tcr;
			t->tcr = (uint16_t) (sh4ClearOnly(old & flags, v, flags) | (v & bits));
			if ((old ^ t->tcr) & 7) {
				t->since = S->cycles;  // a new count clock counts from here
			}
			break;
		}
		}
		sh4UpdateInterrupts(S);
		sh4ScheduleModules(S);
		return true;
	}
	return false;
}
