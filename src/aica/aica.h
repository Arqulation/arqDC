/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The AICA, Yamaha's sound chip: its registers (H'00700000-H'00707FFF on the CPU's side), its real-time
// clock (H'00710000), its sound RAM (H'00800000), its ARM7DI with the timers and the interrupts it
// takes, and its sound: 64 slots (channels) with their envelopes, LFOs and filters, the DSP, and the
// mixer, which takes the drive's CD-DA too. The MIDI ports and the AICA's own DMA aren't here: their
// registers keep what is written. aica.inc and sound.inc are the code.
//
// Written from Sega's "AICA (FQ8005) Sound-block User's Manual" Ver. 1.00 (a transcription is on Sega
// Retro) and KallistiOS's sound drivers (BSD-3-Clause: hardware/spu.c, sound/arm/crt0.s and aica.c),
// with MAME and Flycast read as places to look; docs/OPEN.md says where they disagree.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "arm.h"

enum { AICA_RAM_MAX = 8 << 20, AICA_REGS_SIZE = 0x8000, AICA_DECODE_SLOTS = 4096 };
// The slots; the DSP's steps; the stereo samples kept for the frontend (more than a frame's 882 at 50 Hz)
enum { AICA_SLOTS = 64, AICA_DSP_STEPS = 128, AICA_OUT_MAX = 4096 };

// A slot as it plays (what it plays is in its registers)
struct AicaSlot {
	// keyed: on, as KYONEX last left it (KYONB); sounding: making a sound, from key on until its
	// release has run out or its data has ended. The envelopes' phases (attack, decay 1, decay 2,
	// release: SGC's numbers). looped: LP, the loop's end passed since it was read.
	bool keyed, sounding, looped;
	uint8_t aegPhase, fegPhase;
	// The AEG's attenuation (0: 0 dB, H'3FF: silence) with 20 bits of fraction; the FEG's cutoff
	// (FLV's 13 bits) with 16
	uint32_t aeg, feg;
	// The sample it is at, from SA, and the way to the next, in 1/2^18 of a sample
	uint32_t position, fraction;
	// ADPCM: the decoder's last sample (decoded, from SA; UINT32_MAX before the first), the one
	// before it, and its quantized width
	uint32_t decoded;
	int32_t adpcm, adpcmPrevious, adpcmStep;
	// The LFO's phase (its upper 8 bits the wave's step) and its noise; the filter's two stages
	uint32_t lfo;
	uint8_t lfoNoise;
	int32_t filter[2];
};

// A DSP step's fields, from its 64 bits (docs/OPEN.md 23)
struct AicaDspStep {
	uint8_t tra, twt, twa, xsel, ysel, ira, iwt, iwa;
	uint8_t table, mwt, mrd, ewt, ewa, adrl, frcl, shift, yrl, negb, zero, bsel;
	uint8_t nofl, masa, adreb, nxadr;
};

struct AicaDsp {
	// TEMP, MEMS (24 bits), MIXS (20 bits: what the slots sent the sample before, and what they are
	// sending now), EFREG and EXTS (16)
	int32_t temp[128], mems[32], mixs[16], mixsNext[16];
	int16_t efreg[16], exts[2];
	// The ring buffers' counter (MDEC_CT), the accumulator a step behind, Y_REG, FRC_REG, ADRS_REG
	uint32_t mdec;
	int32_t acc, yReg;
	uint16_t frcReg, adrsReg;
	// A sound memory read: its data, and what MEMS's writes see (two steps on)
	int32_t readNext, readData;
	uint8_t readAt;
	// TEMP's and MEMS's lower byte as written, for the upper half's write to take
	uint8_t lowByte;
	// The program decoded (again after MPRO is written); the steps up to the last that does anything
	bool changed;
	uint8_t steps;
	struct AicaDspStep step[AICA_DSP_STEPS];
};

// The ARM7DI's registers, as Arqulators' ARM core keeps them (arqulators/cpu/arm/arm.h).
struct AicaArm {
	uint32_t r[16], cpsr, spsr;
	uint32_t bank[6][7];
	uint32_t bankSpsr[6];
	uint32_t prefetch[2];
	uint32_t mode;
	bool irqMasked;
	bool fetchSeq;
};

#define AICA_MIDI_IN 16  // the MIDI input's FIFO, bytes

struct AICA {
	// The registers as written, a 16-bit register in each 32-bit word's lower half; the timers' counts
	// and the interrupts' pending bits are kept here too.
	uint8_t regs[AICA_REGS_SIZE];
	// The real-time clock: seconds since 1 January 1950, as at the clock rtcSince (the machine's), and
	// whether its write enable is set.
	uint32_t rtc;
	uint64_t rtcSince;
	bool rtcWritable;
	// MIDI in: the bytes come (aicaMidiIn()) and not yet read, from midiIn[midiInAt] on
	uint8_t midiIn[AICA_MIDI_IN];
	uint8_t midiInCount, midiInAt;
	bool midi;  // something's on MIDI (an arcade board's): set by the machine

	// The sound side's time, in the ARM's clocks (64 a sample of 44.1 kHz), and the samples whose end
	// it has passed; the machine's clock is turned into it by ratio[0] / ratio[1]. nextEvent is the
	// machine's clock by which it next catches up.
	uint64_t armClock;
	uint64_t samples;
	uint32_t ratio[2];
	uint64_t nextEvent;
	// The samples each timer has counted toward its next step (TxCTL's period).
	uint8_t timerSteps[3];
	// The interrupt level the ARM is being given (the L register; 0 for none, when FIQ is off).
	uint8_t level;
	// The main CPU may only read the sound RAM (the M register's RP bit).
	bool readOnly;
	// The ARM's accesses to addresses with nothing there: how many, and the last.
	uint32_t armStrays;
	uint32_t armStrayAddress;
	struct AicaArm arm;
	struct AicaSlot slot[AICA_SLOTS];
	struct AicaDsp dsp;
	// The noise (SSCTL, the LFOs' fourth wave): a 32-bit generator's state
	uint32_t noise;
	// The slots keyed on since power-on, and a register write's trace (for the runner to show)
	uint32_t keyOns;
	void (*regTrace)(void* user, uint32_t r, unsigned size, uint32_t v, bool arm);
	void* regTraceUser;
	// The samples made, left and right, until the frontend takes them
	int16_t out[AICA_OUT_MAX][2];
	uint32_t outCount;
	struct Inst armDecoded[AICA_DECODE_SLOTS];
	// The sound RAM's size less 1: 2 MB on a Dreamcast, 8 MB on the arcade boards (aicaSetRamSize());
	// only that much of ram[] is used, and saved. It stays last.
	uint32_t ramMask;
	uint8_t ram[AICA_RAM_MAX];
};
