/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The NAOMI's parts beyond a Dreamcast's: its controls and settings, which reach the CPU through the
// MIE (Sega's 315-6146, a Z80 with a Maple interface and a serial port, on Maple port A) and the JVS
// I/O board on that serial port; its two serial EEPROMs (93C46s: the main board's on the CPU's port A,
// the MIE's on the MIE's port 3); its cartridge board's registers (board.inc). MAME's notes on them
// (mie.cpp, jvshost.cpp, jvsdev.cpp, jvs13551.cpp and naomi.cpp, BSD-3-Clause, Olivier Galibert and
// others) are the source; the EEPROM is the 93C46's datasheet's.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "z80.h"

// A 93C46: 1 Kbit, read and written a bit at a time on a clock's rising edge (CS high), in 16-bit words
// (the main board's, 6-bit addresses) or bytes (the MIE's, 7-bit addresses)
struct Eeprom93 {
	uint8_t data[128];
	uint8_t wide;      // 16-bit words
	uint8_t cs, clk, di, out;
	uint8_t writable;  // after EWEN, until EWDS
	uint8_t reading;   // shifting a word out
	uint8_t bits;      // bits taken in since CS rose
	uint8_t spare;
	uint32_t shift;    // what came in
	uint32_t outWord;  // what goes out, its top bit next
	uint8_t outBits;
	uint8_t changed;   // for the frontend to save (cleared in states)
	uint8_t spare2[2];
};

// The controls as the frontend sets them (not state): each player's switches as JVS sends them (bit 15
// start, 14 service, 13 up, 12 down, 11 left, 10 right, 9 button 1, 8 button 2, 7 button 3 and on), the
// system byte (bit 7 the test switch), analog inputs (H'8000 centred), the coins (bit 0 coin 1, 1 while
// it goes in), and the board's own test and service buttons
struct ArcadeInputs {
	uint16_t players[4];
	uint8_t system;
	uint8_t coins;
	uint8_t test, service;
	uint16_t analog[8];
	// The rotary encoders' counts (a cabinet with an 837-13938 board), as the frontend turns them
	int16_t rotary[4];
};

enum { MIE_TBUF = 8, MIE_RAM = 0x8800, JVS_BUFFER = 512, MIE_REPLY = 256 };

// The encoder boards a cabinet can have: rotary encoders, or two of them on turntables that a motor
// turns while the I/O board's output 3 (H'10) is on
enum { MIE_ENCODERS = 1, MIE_TURNTABLES = 2 };

struct Mie {
	struct Z80 z80;
	// its RAM: H'7800-H'7FFF, then H'8000-H'FFFF
	uint8_t ram[MIE_RAM];
	// The Maple side: the control register, the length register, the transfer buffer (a frame in, a
	// reply out), and when the reply or the frame's arrival is taken up (Z80 clocks from now, 0 for none)
	uint32_t control;
	uint8_t lreg;
	uint8_t replyPartial;
	uint8_t replyWords;
	uint8_t replyDone;
	uint32_t tbuf[MIE_TBUF];
	uint32_t replyTbuf[MIE_TBUF];
	int32_t timer;
	// The reply so far, as the Maple DMA takes it
	uint32_t reply[MIE_REPLY];
	uint16_t replyCount;
	// The ports
	uint8_t gpio[8], gpioDir;
	uint8_t irqEnable, irqPending, mapleIrqLevel;
	uint8_t jvsControl, jvsLcr, jvsDest;
	uint16_t jvsReadAt;
	// The JVS line: what the MIE sent, the reply (encoded once it's read as the line carries it)
	uint8_t jvsSend[JVS_BUFFER], jvsRecv[JVS_BUFFER];
	uint16_t jvsSendSize, jvsRecvSize;
	uint8_t jvsRecvEncoded;
	// The I/O board (837-13551): its address, the resets in a row, coin counters, outputs, coins seen
	uint8_t ioAddress, ioResets, ioOutputs, coinsBefore;
	uint16_t ioCoins[2];
	// The encoder board (837-13938) some cabinets have at the line's far end, before the 837-13551 (kept
	// through resets): there or not (MIE_ENCODERS, MIE_TURNTABLES), its address, the resets in a row,
	// its outputs
	uint8_t encoderBoard, encAddress, encResets, encOutputs;
	// The turntables' turning by their motor, and what the player's turning was when last read
	int16_t platter[2], platterHeld[2];
	// A card dispenser on the I/O board's switches (kept through resets), and whether the test switch
	// was seen held at the last read; a floor mat on them (kept too)
	uint8_t dispenser, dispenserTest, floorMat;
	// Clocks owed and run, and the CPU's clock it has been run up to
	int64_t owed;
	uint64_t synced;
	struct Eeprom93 eeprom;
};

void eeprom93Reset(struct Eeprom93* E);
// The chip's lines as set: chip select, clock, data in
void eeprom93Lines(struct Eeprom93* E, bool cs, bool clk, bool di);

// The MIE, with its boot ROM (2 KB)
void mieReset(struct Mie* M);
// A Maple frame for it: its reply (words, as they go into RAM), up to max words; 0 for none
unsigned mieFrame(struct Mie* M, const uint8_t* rom, const struct ArcadeInputs* in, const uint32_t* frame, unsigned words, uint32_t* reply, unsigned max);
// The Maple line's reset pattern
void mieMapleReset(struct Mie* M);
// The MIE run up to the CPU's clock (16 MHz against its 200)
void mieRun(struct Mie* M, const uint8_t* rom, const struct ArcadeInputs* in, uint64_t cpuNow);
// After a state is loaded
void mieLoaded(struct Mie* M);
