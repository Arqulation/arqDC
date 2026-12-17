/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The arcade boards' cartridges as the CPU sees them on the G1 bus, where a Dreamcast has its GD-ROM
// drive: their registers at H'005F7000 and the G1 DMA's data from them (board.inc). The Atomiswave's
// board reads its ROM through a scrambler keyed per game (awboard.cpp in MAME is the source: its
// register list and its tables); the NAOMI's boards come with NAOMI.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "board/naomi.h"

// The systems: the Dreamcast, and the arcade boards built on it (dcSetSystem())
enum { DC_SYSTEM_DREAMCAST, DC_SYSTEM_ATOMISWAVE, DC_SYSTEM_NAOMI, DC_SYSTEM_NAOMI2 };

// The NAOMI M2 board's 315-5881: it decrypts (and may decompress) a stream of the ROM's 16-bit words,
// read back two bytes at a time. Where in the ROM (words) and the program's subkey; the last word
// decrypted; the stream's header; a decrypted word waiting; the compressed bits' word and the bit in it;
// the lines being decompressed (the current one and the one before), how far through, and the block
// (its size and lines, how far through, and whether it's done)
struct M2Crypt {
	uint32_t address, header;
	uint16_t subkey, last, bitsWord;
	uint8_t ready, lineSel, word[2], bits[2];
	int32_t wordAt, bitsAt, bit, bit2;
	int32_t lineAt, lineSize, blockSize, blockAt, blockLines, done;
	uint8_t lines[2][512];
	uint8_t out[2];
	uint8_t spare[2];
};

// The NAOMI M1 board's decompression and the M4's decryption, each a stream of bytes from the ROM: where
// it reads next, whether it's on; the M1's bits waiting, its dictionary, whether its stream has ended,
// and the two bytes it made last (its deltas are from them); the M4's chained word and words since the
// chain began, a word made and not yet read, and whether its flash answers its CFI queries
struct M1M4 {
	uint64_t bits;
	uint32_t address, made;
	int32_t bitsHave;
	uint8_t on, ended, cfi, haveWord;
	uint8_t dict[112];
	uint8_t last[2];
	uint16_t iv, counter, word;
	uint8_t spare[2];
};

// The NAOMI 2's Elan: its registers (H'10, H'30, H'74's interrupts), the 32 bytes of command the CPU is
// writing, and what its transform and lighting have been given: where in its RAM the model's matrix,
// the global model parameters, the light model and each light are (ELAN_NONE for none), the projection
// (its scales and offsets, x and y), and the model being drawn's parameters, TSP word and PCW
#define ELAN_NONE 0xFFFFFFFFu
struct Elan {
	uint32_t reg10, reg30, reg74;
	uint32_t cmd[8];
	uint32_t instance, gmp, lightModel, lights[16];
	float projection[4];
	uint32_t modelParam, modelTsp, modelPcw;
	uint8_t inModel;
	uint8_t dma;  // the command being run started a texture DMA
	uint8_t userClip;  // the last model's user clip (PCW bits 16-17)
	uint8_t spare[1];
};

// The NAOMI cartridge's X76F100 (a serial EEPROM behind two 64-bit passwords): what it holds (its answer
// to reset, 4 bytes; the write password, the read password, 8 each; 112 bytes of data), its lines (CS,
// RST and SCL as last written, SDA written and read), where its protocol is (X76_*), the bits coming
// in or going out, the byte, the command, the password's tries and whether it was right, the 8 bytes
// being written, and whether data[] changed (for the frontend)
struct X76f100 {
	uint8_t data[132];
	uint8_t cs, rst, scl, sdaw, sdar, state, shift, bit, byte, command, tries, accepted, changed;
	uint8_t buffer[8];
	uint8_t spare[3];
};

// A NAOMI driving game's drive board (its wheel's motor), on the AICA's MIDI: the packet coming in,
// whether it's finding the wheel's range (from a reset until the motor's turned off), the torque asked
// for and the wheel's position as it reports it (0-16383)
struct DriveBoard {
	uint8_t packet[4];
	uint8_t at;
	uint8_t calibrating;
	uint8_t spare[2];
	int32_t torque;
	int32_t position;
};

// What a device on the CPU's serial port (the SCIF) has sent and the CPU hasn't received yet: count
// bytes from head, round the queue, the first reaching the CPU at clock at and the rest following at
// the line's rate
enum { BOARD_SERIAL_QUEUE = 2048 };
struct BoardSerial {
	uint64_t at;
	uint16_t head, count;
	uint8_t queue[BOARD_SERIAL_QUEUE];
};

// A NAOMI medal cabinet's hopper board (hopper.inc), on the CPU's serial port: which board it is (0
// none), whether the game has powered it on, the coin input as it was, its settings and its counts
// (kept by the board, as its battery-backed RAM keeps them), and the message coming in
struct Hopper {
	uint8_t kind, started, coinsBefore, currency;
	uint8_t freePlay, autoPayOut, twoWay, rate, autoExchange, discrimination, betButton, spare;
	uint32_t credit[2], totalCredit, premium, gameNumber, base;
	uint32_t maxPay, maxCredit, size, maxBet, minBet, addBet, paid, won;
	uint16_t length, expected;
	uint8_t message[512];
};

// A magnetic card reader/writer on the CPU's serial port (kartcards.inc): which the cabinet has (0 none,
// KART_CR1231R the kart cabinet's, KART_CRP1231BR the driving cabinets' with its dispenser), whether a
// card is in, whether the frontend has the player's card (and whether the game wrote it since asked),
// whether the shutter is open, the command coming in and the one waiting for its answer, and the card
// (one track of KART_TRACK bytes on the first, three on the second)
enum { KART_TRACK = 69, KART_CR1231R = 1, KART_CRP1231BR = 2 };
struct KartCards {
	uint8_t present, inserted, saved, changed;
	uint8_t open, spare;
	uint16_t length, waiting;
	uint8_t in[256];
	uint8_t command[256];
	uint8_t data[3 * KART_TRACK];
};

// A NAOMI cabinet's card reader/writers (cards.inc), one on each of Maple ports B and C: whether the
// cabinet has them, and for each its card's 128 bytes, whether one is in and locked, and whether the
// next read gives the whole card (a D4 came since the last D0) or its serial number alone
struct CardRw {
	uint8_t present;
	uint8_t in[2], locked[2], whole[2];
	uint8_t changed;
	uint8_t data[2][128];
};

// The GD-ROM board's DIMM board, as the main board sees it: its four 16-bit communication registers (a
// command with the top of its address, the rest of the address, and a 32-bit parameter), whether it has
// started up, and the frames to its next look at the main board's test request
struct Dimm {
	uint16_t command, offset, parameterLow, parameterHigh;
	uint8_t started, spare;
	uint16_t frames;
};

struct Board {
	// The Atomiswave's board: the EPR offset (16-bit words, the program's area), the MPR file system's
	// record index, first file's index and the file's offset (16-bit words), the mask ROM bank, and where
	// the DMA reads next and up to (bytes in the ROM)
	uint32_t eprOffset;
	uint32_t mprRecord;
	uint32_t mprFirstFile;
	uint32_t mprFileOffset;
	uint32_t mprBank;
	uint32_t dmaOffset;
	uint32_t dmaLimit;
	// The Atomiswave's I/O at H'00600280: the controls' type written to H'00600284 (its EX ID), read back
	uint32_t awExId;
	// The NAOMI's cartridge board: the PIO's offset (its top bits the mode: bit 31 counts on as it's
	// read), the DMA's, the DMA's count (32-byte units), where each reads next, and whether that's set
	uint32_t romOffset, naomiDmaOffset, dmaCount;
	uint32_t pioAt, dmaAt;
	uint8_t pioReady, dmaReady;
	uint8_t spare8[2];
	uint32_t spare[8];
	// The NAOMI M1 and M4 boards' streams
	struct M1M4 m14;
	// The NAOMI M2 board's decryption and its 64 KB of RAM (a program's own data to decrypt)
	struct M2Crypt m2;
	uint8_t m2Ram[1 << 16];
	// The NAOMI 2's Elan
	struct Elan elan;
	// The NAOMI cartridge's X76F100
	struct X76f100 x76;
	// The NAOMI's drive board
	struct DriveBoard drive;
	// The NAOMI's MIE (with its EEPROM and the I/O board), and the main board's EEPROM
	struct Mie mie;
	struct Eeprom93 mainEeprom;
	// The NAOMI's card reader/writers
	struct CardRw cards;
	// What the CPU's serial port has yet to receive, and the hopper board on it
	struct BoardSerial serial;
	struct Hopper hopper;
	// or the kart cabinet's card reader on it
	struct KartCards kart;
	// The GD-ROM (DIMM) board's link to the main board
	struct Dimm dimm;
};

// The cartridge as loaded: not part of the machine's state
struct BoardCart {
	const uint8_t* rom;
	uint32_t size;
	uint32_t key;
	int type;  // BOARD_* (romset.h), -1 for none
	// The Atomiswave's MPR area's start (from the ROM's header)
	uint32_t mprOffset;
	// The NAOMI's MIE's boot ROM (2 KB), NULL for none
	const uint8_t* mieRom;
	// The M1 and M4 boards' ID (read from the board)
	uint32_t id;
	// Whether the ROM is a GD-ROM board's (its DIMM board's memory, loaded from its disc)
	uint8_t dimm;
};
