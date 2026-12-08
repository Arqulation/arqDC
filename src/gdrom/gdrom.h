/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The GD-ROM drive: an ATA device on Holly's G1 bus (its registers at H'005F7000-H'005F70FF) that takes
// Sega's packet commands (SPI) and reads GD-ROMs and CDs. Its state is here; gdrom.inc is the code.
//
// Written from Sega's "GD-ROM Protocol SPI (Sega Packet Interface) Specifications" (Ver. 1.30/1.31,
// January 1999): its registers, its ATA and packet commands, their flows, the drive's states and the
// sense codes. The system architecture manual adds the registers' place on the G1 bus and the GD-DMA
// (holly.inc). The drive's security check (commands 70h and 71h) isn't in either: docs/OPEN.md 13.

#pragma once

#include <stdbool.h>
#include <stdint.h>

// The drive's status (REQ_STAT's first byte, and the sector number register's bits 0-3)
enum {
	GDROM_UNIT_BUSY,
	GDROM_UNIT_PAUSE,
	GDROM_UNIT_STANDBY,
	GDROM_UNIT_PLAY,
	GDROM_UNIT_SEEK,
	GDROM_UNIT_SCAN,
	GDROM_UNIT_OPEN,
	GDROM_UNIT_NODISC,
	GDROM_UNIT_RETRY,
	GDROM_UNIT_ERROR,
};

// The disc's format (REQ_STAT's, and the sector number register's bits 4-7)
enum { GDROM_FORMAT_CDDA = 0, GDROM_FORMAT_CDROM = 1, GDROM_FORMAT_XA = 2, GDROM_FORMAT_CDI = 3, GDROM_FORMAT_GDROM = 8 };

// Frame addresses (FAD): a sector's absolute time in frames, LBA + 150. A GD-ROM's single-density area
// starts at 150 and its high-density area at 45150.
enum { GDROM_FAD_START = 150, GDROM_FAD_HIGH_DENSITY = 45150 };

// The disc's table of contents, as an image gives it: tracks 1-99 by the frame address of their INDEX
// 01 (0 for a track the disc hasn't), each in a session. A GD-ROM's single-density area is its first
// session and its high-density area its second; a CD has as many as it was written in.
enum { GDROM_SESSIONS = 8 };
struct GDROMTrack {
	uint32_t fad;
	uint8_t control;  // subchannel Q's control: 4 for data, 0 for audio (bit 0 pre-emphasis, 1 copy allowed)
	uint8_t session;  // from 1
};
struct GDROMToc {
	uint8_t format;  // GDROM_FORMAT_*
	uint8_t first, last;
	uint8_t sessions;
	uint8_t sessionFirst[GDROM_SESSIONS];  // each session's first track
	uint32_t leadOut[GDROM_SESSIONS];      // and where it ends
	struct GDROMTrack track[100];
};

// What the drive does at a time of its own: the command it took (a packet's reply, or a read's next
// sector, or a seek's end), and CD-DA play reaching its end
enum { GDROM_EVENT_COMMAND, GDROM_EVENT_PLAY, GDROM_EVENT_COUNT };

// What the command event is for: a packet taken, a read's next sector, a seek's end
enum { GDROM_TASK_NONE, GDROM_TASK_PACKET, GDROM_TASK_READ, GDROM_TASK_SEEK };

enum { GDROM_BUFFER_SIZE = 0x20000, GDROM_BLOCKS = 64 };  // the drive's 128 KB

struct GDROM {
	// The ATA registers: status (BSY DRDY DF DSC DRQ CORR - CHECK), error (the sense key in bits 4-7,
	// ABRT in bit 2), features (bit 0: the command's data by DMA), the interrupt reason (CoD bit 0, IO bit
	// 1), drive select, device control (nIEN in bit 1), the byte count. intrq: an interrupt is held
	// (the line is asserted while nIEN lets it).
	uint8_t status, error, features, sectorCount, reason, driveSelect, control;
	uint16_t byteCount;
	bool intrq;
	// What it is doing: waiting for a command, taking a packet's 12 bytes, sending data to the host,
	// taking data from it; the packet; how SET_MODE's data is taken.
	uint8_t phase;
	uint8_t packet[12];
	uint8_t packetWords;
	uint8_t after;
	// The sense of the last error: key, additional code and qualifier (REQ_ERROR)
	uint8_t senseKey, senseCode, senseQualifier;
	// REQ_MODE's and SET_MODE's block: the first 10 bytes settable, then the drive's names
	uint8_t mode[32];
	// The disc: whether one is in, its table of contents; the drive's status (GDROM_UNIT_*) and where the
	// head is (a frame address)
	bool disc;
	struct GDROMToc toc;
	uint8_t unit;
	uint32_t head;
	// What its next command event is for (GDROM_TASK_*)
	uint8_t task;
	// A read: CD_READ's packet byte 1 (what of each sector, which kind), the next sector to read (or a
	// seek's end) and how many are left; by DMA or PIO; for PIO, the bytes left of the block the host is
	// reading, and the lengths of the blocks in the buffer (a sector's each, or a reply's), a ring
	uint8_t readSelect;
	bool readDma;
	uint32_t readFad, readLeft;
	uint32_t block;
	uint16_t blocks[GDROM_BLOCKS];
	uint8_t blockFirst, blockCount;
	// CD-DA play: from the frame it was at when playClock came, to playEnd; its start, for a repeat, and
	// the repeats left (15: for ever); REQ_STAT's and GET_SCD's audio status
	uint32_t playFad, playEnd, playStart;
	uint64_t playClock;
	uint8_t playRepeat, audioStatus;
	// The sector CD-DA's samples come from: its frame address + 1 (0 for none), and its bytes
	uint32_t audioSector;
	uint8_t audio[2352];
	// When each event comes (GDROM_NEVER for none), the earliest
	uint64_t eventAt[GDROM_EVENT_COUNT];
	uint64_t nextEvent;
	// Data for the host, from bufferStart to bufferEnd: a reply, or the sectors read
	uint32_t bufferStart, bufferEnd;
	uint8_t buffer[GDROM_BUFFER_SIZE];
};
