/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The GD-ROM drive: an ATAPI device on Holly's G1 bus (its registers at H'005F7000-H'005F70FF), which
// takes Sega's own packet commands (SPI). Its state is here; gdrom.inc is the code. There is no disc
// yet: the drive answers that its tray is closed and empty.
//
// The register protocol is ATA/ATAPI's (the ATA-4 standard and SFF-8020i are public); Sega's command
// set isn't public, so the commands follow the community's notes, with Flycast's and MAME's drives
// read as places to look (docs/notes/flycast.md; docs/OPEN.md where they disagree).

#pragma once

#include <stdbool.h>
#include <stdint.h>

// The drive's status in the sector number register's lower 4 bits (and REQ_STAT's first byte)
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

enum { GDROM_BUFFER_SIZE = 0x10000 };

struct GDROM {
	// The ATA registers: status (BSY DRDY DF DSC DRQ CORR - CHECK), error (the sense key in bits 4-7,
	// ABRT in bit 2), features, sector count, interrupt reason (CoD bit 0, IO bit 1), sector number (the
	// disc's format in bits 4-7, the unit's status in 0-3), the byte count, drive select, device control.
	uint8_t status, error, features, sectorCount, reason, sectorNumber, driveSelect, control;
	uint16_t byteCount;
	bool intrq;
	// What it is doing: waiting for a command, taking a packet's 12 bytes, sending data to the host,
	// taking data from it; the packet; the data and how far it has gone; what is done when it ends.
	uint8_t phase;
	uint8_t packet[12];
	uint8_t packetWords;
	uint8_t after;
	uint32_t length, position;
	// The sense of the last error: key, additional code and qualifier (REQ_ERROR)
	uint8_t senseKey, senseCode, senseQualifier;
	// REQ_MODE's and SET_MODE's block: the first 10 bytes settable, then the drive's names
	uint8_t mode[32];
	uint8_t buffer[GDROM_BUFFER_SIZE];
};
