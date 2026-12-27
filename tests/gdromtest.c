/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// gdromtest: the GD-ROM drive's ATA registers and packet commands against Sega's SPI specification
// (its flows: a packet taken, data to the host by PIO a block at a time or by DMA, data from the host,
// the final status and the interrupt; its replies' layouts and sense codes), with a made-up disc, and
// the timing docs/OPEN.md 21 chooses.

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gdrom/gdrom.h"

static uint64_t now;
static bool intrq;
static unsigned dmas;
#define HZ 200000000u
#define GDROM_NOW(G) now
#define GDROM_HZ HZ
#define GDROM_SCHEDULE(G) ((void) 0)
#define GDROM_INTRQ(G, asserted) (intrq = (asserted))
static bool fakeRead(uint32_t fad, uint8_t* sector);
#define GDROM_READ(G, fad, sector) fakeRead(fad, sector)
#define GDROM_EXPECT(G, fad) (void) 0
#define GDROM_DMA(G) (++dmas)
#include "gdrom/gdrom.inc"

static int checks, failures;

static void check(int line, const char* what, uint64_t got, uint64_t want) {
	++checks;
	if (got != want) {
		++failures;
		printf("line %d: %s: %llX, should be %llX\n", line, what, (unsigned long long) got, (unsigned long long) want);
	}
}
#define CHECK(what, got, want) check(__LINE__, what, got, want)

// The disc: a GD-ROM's single-density area (a data track at 150, an audio track at 750, its lead-out at
// 1500) and its high-density area (a data track at 45150 to 549300)
static const struct GDROMToc gdToc = {
	.format = GDROM_FORMAT_GDROM,
	.first = 1,
	.last = 3,
	.sessions = 2,
	.sessionFirst = { 1, 3 },
	.leadOut = { 1500, 549300 },
	.track = { [1] = { 150, 4, 1 }, [2] = { 750, 0, 1 }, [3] = { 45150, 4, 2 } },
};

// A data sector: Mode 1, its header, its 2048 bytes counting up from its address; an audio one's 2352
// bytes another count
static uint8_t userByte(uint32_t fad, unsigned i) {
	return (uint8_t) (fad + i * 7);
}

static bool fakeRead(uint32_t fad, uint8_t* sector) {
	bool audio = fad >= 750 && fad < 1500;
	if (fad < 150 || (fad >= 1500 && fad < 45150) || fad >= 549300) {
		return false;
	}
	if (audio) {
		for (unsigned i = 0; i < 2352; ++i) {
			sector[i] = (uint8_t) (fad * 3 + i);
		}
		return true;
	}
	memset(sector, 0, 2352);
	memset(sector + 1, 0xFF, 10);
	sector[12] = gdromBcd(fad / 4500);
	sector[13] = gdromBcd(fad / 75 % 60);
	sector[14] = gdromBcd(fad % 75);
	sector[15] = 1;
	for (unsigned i = 0; i < 2048; ++i) {
		sector[16 + i] = userByte(fad, i);
	}
	return true;
}

// The drive's events up to a clock; until it is no longer busy
static void runTo(struct GDROM* G, uint64_t t) {
	while (G->nextEvent <= t) {
		now = G->nextEvent;
		gdromEvents(G);
	}
	now = t;
}

static void runWhileBusy(struct GDROM* G) {
	while ((G->status & GDROM_BSY) && G->nextEvent != GDROM_NEVER) {
		now = G->nextEvent;
		gdromEvents(G);
	}
}

// A packet sent: the PACKET command, its 12 bytes through the data register; by DMA when dma is set
static void sendPacket(int line, struct GDROM* G, const uint8_t* p, bool dma) {
	gdromWrite(G, GDROM_ERROR, dma ? 1 : 0);
	gdromWrite(G, GDROM_COUNT_LOW, 0x00);
	gdromWrite(G, GDROM_COUNT_HIGH, 0x80);
	gdromWrite(G, GDROM_STATUS, 0xA0);
	check(line, "PACKET: DRQ for the packet", gdromRead(G, GDROM_ALTSTATUS) & (GDROM_BSY | GDROM_DRQ), GDROM_DRQ);
	check(line, "PACKET: CoD set, IO clear", gdromRead(G, GDROM_REASON), GDROM_COD);
	for (unsigned i = 0; i < 12; i += 2) {
		gdromWrite(G, GDROM_DATA, (uint32_t) (p[i] | p[i + 1] << 8));
	}
	check(line, "the packet taken: busy", gdromRead(G, GDROM_ALTSTATUS), GDROM_BSY);
}

// A command's data read by PIO, block by block as the drive offers them: how many bytes in all
static uint32_t readPio(int line, struct GDROM* G, uint8_t* out, uint32_t max) {
	uint32_t total = 0;
	for (;;) {
		runWhileBusy(G);
		uint8_t status = (uint8_t) gdromRead(G, GDROM_ALTSTATUS);
		if (!(status & GDROM_DRQ)) {
			return total;
		}
		check(line, "a block: IO set, CoD clear", gdromRead(G, GDROM_REASON), GDROM_IO);
		check(line, "a block: the interrupt", intrq, 1);
		gdromRead(G, GDROM_STATUS);
		check(line, "the status read: the interrupt ends", intrq, 0);
		uint32_t n = gdromRead(G, GDROM_COUNT_LOW) | gdromRead(G, GDROM_COUNT_HIGH) << 8;
		for (uint32_t i = 0; i < n; i += 2) {
			uint32_t v = gdromRead(G, GDROM_DATA);
			if (total + i + 1 < max) {
				out[total + i] = (uint8_t) v;
				out[total + i + 1] = (uint8_t) (v >> 8);
			}
		}
		total += n;
	}
}

// The command's end: DRDY and DSC (CHECK when it failed), CoD and IO set, the interrupt
static void checkDone(int line, struct GDROM* G, bool failed) {
	runWhileBusy(G);
	check(line, "the end: its status", gdromRead(G, GDROM_ALTSTATUS), GDROM_DRDY | GDROM_DSC | (failed ? GDROM_CHECK : 0));
	check(line, "the end: CoD and IO", gdromRead(G, GDROM_REASON), GDROM_COD | GDROM_IO);
	check(line, "the end: the interrupt", intrq, 1);
	gdromRead(G, GDROM_STATUS);
}

static void command(int line, struct GDROM* G, const uint8_t* p, uint8_t* reply, uint32_t max, uint32_t want) {
	sendPacket(line, G, p, false);
	check(line, "the reply's length", readPio(line, G, reply, max), want);
	checkDone(line, G, false);
}

// The sense REQ_ERROR gives: key << 8 | code
static unsigned sense(struct GDROM* G) {
	static const uint8_t p[12] = { 0x13, 0, 0, 0, 10 };
	uint8_t reply[10] = { 0 };
	command(__LINE__, G, p, reply, sizeof(reply), 10);
	return (unsigned) (reply[2] & 15) << 8 | reply[8];
}

static void testRegisters(struct GDROM* G) {
	CHECK("power-on: DRDY and DSC", gdromRead(G, GDROM_ALTSTATUS), 0x50);
	CHECK("power-on: the format and the unit's status", gdromRead(G, GDROM_SECTOR), GDROM_FORMAT_GDROM << 4 | GDROM_UNIT_PAUSE);
	CHECK("power-on: the signature, low", gdromRead(G, GDROM_COUNT_LOW), 0x14);
	CHECK("power-on: high", gdromRead(G, GDROM_COUNT_HIGH), 0xEB);
	gdromWrite(G, GDROM_STATUS, 0xEF);
	CHECK("SET FEATURES: done", gdromRead(G, GDROM_ALTSTATUS), 0x50);
	CHECK("SET FEATURES: the interrupt", intrq, 1);
	gdromWrite(G, GDROM_ALTSTATUS, GDROM_NIEN);
	CHECK("nIEN keeps it off the line", intrq, 0);
	gdromWrite(G, GDROM_ALTSTATUS, 0);
	CHECK("and lets it back", intrq, 1);
	gdromRead(G, GDROM_STATUS);
	CHECK("the status read ends it", intrq, 0);
	gdromWrite(G, GDROM_STATUS, 0x50);
	CHECK("an unknown ATA command: aborted", gdromRead(G, GDROM_ALTSTATUS), GDROM_DRDY | GDROM_CHECK);
	CHECK("ABRT", gdromRead(G, GDROM_ERROR) & GDROM_ABRT, GDROM_ABRT);
	gdromRead(G, GDROM_STATUS);
	gdromWrite(G, GDROM_STATUS, 0xA1);
	uint8_t identify[80];
	CHECK("IDENTIFY DEVICE: 80 bytes", readPio(__LINE__, G, identify, sizeof(identify)), 80);
	CHECK("the maker's name", memcmp(identify + 16, "SE", 2), 0);
	checkDone(__LINE__, G, false);
}

static void testStatus(struct GDROM* G) {
	static const uint8_t reqStat[12] = { 0x10, 0, 0, 0, 10 };
	uint8_t reply[32] = { 0 };
	command(__LINE__, G, reqStat, reply, sizeof(reply), 10);
	CHECK("REQ_STAT: paused", reply[0], GDROM_UNIT_PAUSE);
	CHECK("REQ_STAT: a GD-ROM", reply[1] >> 4, GDROM_FORMAT_GDROM);
	CHECK("REQ_STAT: data, ADR 1", reply[2], 0x41);
	CHECK("REQ_STAT: track 3", reply[3], 3);
	CHECK("REQ_STAT: at the high-density area", (unsigned) (reply[5] << 16 | reply[6] << 8 | reply[7]), 45150);
	static const uint8_t part[12] = { 0x10, 0, 3, 0, 2 };
	command(__LINE__, G, part, reply, sizeof(reply), 2);
	CHECK("REQ_STAT: from byte 3", reply[0], 3);

	static const uint8_t testUnit[12] = { 0 };
	gdromEject(G);
	sendPacket(__LINE__, G, testUnit, false);
	checkDone(__LINE__, G, true);
	CHECK("no disc: the sense key in the error register", gdromRead(G, GDROM_ERROR) >> 4, GDROM_SENSE_NOT_READY);
	CHECK("no disc: REQ_ERROR", sense(G), GDROM_SENSE_NOT_READY << 8 | GDROM_ASC_NO_MEDIUM);
	CHECK("REQ_ERROR cleared it", sense(G), 0);
	gdromInsert(G, &gdToc);
	sendPacket(__LINE__, G, testUnit, false);
	checkDone(__LINE__, G, false);

	static const uint8_t security[12] = { 0x71 };
	sendPacket(__LINE__, G, security, false);
	checkDone(__LINE__, G, true);
	CHECK("71h: an invalid command (docs/OPEN.md 13)", sense(G), GDROM_SENSE_ILLEGAL_REQUEST << 8 | GDROM_ASC_INVALID_COMMAND);
}

static void testMode(struct GDROM* G) {
	static const uint8_t setMode[12] = { 0x12, 0, 0, 0, 10 };
	sendPacket(__LINE__, G, setMode, false);
	runWhileBusy(G);
	CHECK("SET_MODE: DRQ for its data", gdromRead(G, GDROM_ALTSTATUS) & GDROM_DRQ, GDROM_DRQ);
	CHECK("SET_MODE: IO and CoD clear", gdromRead(G, GDROM_REASON), 0);
	CHECK("SET_MODE: 10 bytes", gdromRead(G, GDROM_COUNT_LOW), 10);
	gdromRead(G, GDROM_STATUS);
	for (unsigned i = 0; i < 10; i += 2) {
		gdromWrite(G, GDROM_DATA, (uint32_t) ((0x30 + i) | (0x31 + i) << 8));
	}
	checkDone(__LINE__, G, false);
	static const uint8_t reqMode[12] = { 0x11, 0, 0, 0, 32 };
	uint8_t reply[32];
	command(__LINE__, G, reqMode, reply, sizeof(reply), 32);
	CHECK("REQ_MODE: what SET_MODE set", reply[9], 0x39);
	CHECK("REQ_MODE: the drive's name after", reply[10], 'S');
}

static void testToc(struct GDROM* G) {
	static const uint8_t high[12] = { 0x14, 1, 0, 0x01, 0x98 };
	static uint8_t toc[408];
	command(__LINE__, G, high, toc, sizeof(toc), 408);
	CHECK("high-density: track 3", (unsigned) (toc[8] << 24 | toc[9] << 16 | toc[10] << 8 | toc[11]), 0x4100B05E);
	CHECK("high-density: not track 1", toc[0], 0xFF);
	CHECK("high-density: its first track", (unsigned) (toc[396] << 8 | toc[397]), 0x4103);
	CHECK("high-density: its last", (unsigned) (toc[400] << 8 | toc[401]), 0x4103);
	CHECK("high-density: its lead-out", (unsigned) (toc[405] << 16 | toc[406] << 8 | toc[407]), 549300);
	static const uint8_t single[12] = { 0x14, 0, 0, 0x01, 0x98 };
	command(__LINE__, G, single, toc, sizeof(toc), 408);
	CHECK("single-density: track 1", (unsigned) (toc[0] << 24 | toc[1] << 16 | toc[2] << 8 | toc[3]), 0x41000096);
	CHECK("single-density: track 2, audio", (unsigned) (toc[4] << 24 | toc[5] << 16 | toc[6] << 8 | toc[7]), 0x010002EE);
	CHECK("single-density: not track 3", toc[8], 0xFF);
	CHECK("single-density: tracks 1 to 2", (unsigned) (toc[397] << 8 | toc[401]), 0x0102);
	CHECK("single-density: its lead-out", (unsigned) (toc[405] << 16 | toc[406] << 8 | toc[407]), 1500);
	static const uint8_t shortToc[12] = { 0x14, 0, 0, 0, 8 };
	command(__LINE__, G, shortToc, toc, sizeof(toc), 8);

	static const uint8_t sessions[12] = { 0x15, 0, 0, 0, 6 };
	uint8_t reply[6];
	command(__LINE__, G, sessions, reply, sizeof(reply), 6);
	CHECK("REQ_SES 0: two sessions", reply[2], 2);
	CHECK("REQ_SES 0: the disc's end", (unsigned) (reply[3] << 16 | reply[4] << 8 | reply[5]), 549300);
	static const uint8_t second[12] = { 0x15, 0, 2, 0, 6 };
	command(__LINE__, G, second, reply, sizeof(reply), 6);
	CHECK("REQ_SES 2: from track 3", reply[2], 3);
	CHECK("REQ_SES 2: at 45150", (unsigned) (reply[3] << 16 | reply[4] << 8 | reply[5]), 45150);

	// a CD has no high-density area
	struct GDROMToc cd = { .format = GDROM_FORMAT_CDROM, .first = 1, .last = 1, .sessions = 1, .sessionFirst = { 1 }, .leadOut = { 3000 },
	                       .track = { [1] = { 150, 4, 1 } } };
	gdromInsert(G, &cd);
	sendPacket(__LINE__, G, high, false);
	checkDone(__LINE__, G, true);
	CHECK("a CD's high-density area: not this medium", sense(G), GDROM_SENSE_ILLEGAL_REQUEST << 8 | GDROM_ASC_NOT_THIS_MEDIA);
	gdromInsert(G, &gdToc);
}

static void testPioRead(struct GDROM* G) {
	static uint8_t data[3 * 2352];
	// CD_READ: data only of Mode 1 sectors, 2 from FAD 45150
	static const uint8_t read[12] = { 0x30, 0x24, 0x00, 0xB0, 0x5E, 0, 0, 0, 0x00, 0x00, 0x02 };
	uint64_t start = now;
	sendPacket(__LINE__, G, read, false);
	runWhileBusy(G);
	CHECK("the first sector after the packet and its time (no seek)", now - start, GDROM_COMMAND_TIME + HZ / 450);
	CHECK("PIO: two blocks of 2048", readPio(__LINE__, G, data, sizeof(data)), 4096);
	unsigned wrong = 0;
	for (unsigned i = 0; i < 2048; ++i) {
		wrong += data[i] != userByte(45150, i);
		wrong += data[2048 + i] != userByte(45151, i);
	}
	CHECK("PIO: the sectors' data", wrong, 0);
	checkDone(__LINE__, G, false);
	CHECK("the head after them", G->head, 45152);

	// the header and the data (select 0xA) of a sector in the single-density area: a seek first
	static const uint8_t header[12] = { 0x30, 0xA4, 0x00, 0x00, 0x96, 0, 0, 0, 0x00, 0x00, 0x01 };
	start = now;
	sendPacket(__LINE__, G, header, false);
	runWhileBusy(G);
	CHECK("a seek's time", now - start, GDROM_COMMAND_TIME + gdromSeekTime(45152, 150) + HZ / 300);
	CHECK("header and data: 2052 bytes", readPio(__LINE__, G, data, sizeof(data)), 2052);
	CHECK("its header", (unsigned) (data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3]), 0x00020001);
	checkDone(__LINE__, G, false);

	// all of an audio sector (select 1, "other": its 2352 bytes)
	static const uint8_t raw[12] = { 0x30, 0x10, 0x00, 0x02, 0xEE, 0, 0, 0, 0x00, 0x00, 0x01 };
	sendPacket(__LINE__, G, raw, false);
	CHECK("an audio sector: 2352 bytes", readPio(__LINE__, G, data, sizeof(data)), 2352);
	CHECK("its samples", data[100], (uint8_t) (750 * 3 + 100));
	checkDone(__LINE__, G, false);

	// Mode 1 asked of an audio sector, and an address before the program area
	static const uint8_t wrongType[12] = { 0x30, 0x24, 0x00, 0x02, 0xEE, 0, 0, 0, 0x00, 0x00, 0x01 };
	sendPacket(__LINE__, G, wrongType, false);
	CHECK("not the type asked for: no data", readPio(__LINE__, G, data, sizeof(data)), 0);
	checkDone(__LINE__, G, true);
	CHECK("not the type asked for: its sense", sense(G), GDROM_SENSE_ILLEGAL_REQUEST << 8 | GDROM_ASC_WRONG_MODE);
	static const uint8_t before[12] = { 0x30, 0x24, 0x00, 0x00, 0x64, 0, 0, 0, 0x00, 0x00, 0x01 };
	sendPacket(__LINE__, G, before, false);
	checkDone(__LINE__, G, true);
	CHECK("an address before the program area", sense(G), GDROM_SENSE_ILLEGAL_REQUEST << 8 | GDROM_ASC_INVALID_ADDRESS);
}

static void testDmaRead(struct GDROM* G) {
	static uint8_t data[3 * 2352];
	static const uint8_t read[12] = { 0x30, 0x24, 0x00, 0xB0, 0x5E, 0, 0, 0, 0x00, 0x00, 0x03 };
	dmas = 0;
	sendPacket(__LINE__, G, read, true);
	CHECK("DMA: nothing to take yet", gdromDmaTake(G, data, sizeof(data)), 0);
	runTo(G, G->nextEvent);  // the packet
	runTo(G, G->nextEvent);  // the first sector
	CHECK("DMA: the machine told of the first sector", dmas, 1);
	CHECK("DMA: a part of it", gdromDmaTake(G, data, 1000), 1000);
	CHECK("DMA: the rest", gdromDmaTake(G, data + 1000, sizeof(data)), 1048);
	CHECK("DMA: still busy", gdromRead(G, GDROM_ALTSTATUS), GDROM_BSY);
	CHECK("DMA: no interrupt yet", intrq, 0);
	runTo(G, G->nextEvent);
	runTo(G, G->nextEvent);
	CHECK("DMA: two more", dmas, 3);
	CHECK("DMA: the second and third sectors", gdromDmaTake(G, data + 2048, sizeof(data)), 4096);
	unsigned wrong = 0;
	for (unsigned i = 0; i < 2048; ++i) {
		wrong += data[i] != userByte(45150, i);
		wrong += data[4096 + i] != userByte(45152, i);
	}
	CHECK("DMA: the sectors' data", wrong, 0);
	checkDone(__LINE__, G, false);

	// none of the sectors' parts (select 0): nothing to move, the read still ends
	static const uint8_t nothing[12] = { 0x30, 0x04, 0x00, 0xB0, 0x5E, 0, 0, 0, 0x00, 0x00, 0x02 };
	sendPacket(__LINE__, G, nothing, true);
	checkDone(__LINE__, G, false);
}

static void testPlay(struct GDROM* G) {
	// CD_PLAY from 750 to 800, then GET_SCD's subchannel Q as it plays
	static const uint8_t play[12] = { 0x20, 0x01, 0x00, 0x02, 0xEE, 0, 0, 0, 0x00, 0x03, 0x20 };
	sendPacket(__LINE__, G, play, false);
	checkDone(__LINE__, G, false);
	CHECK("playing", G->unit, GDROM_UNIT_PLAY);
	uint64_t at = G->playClock;
	runTo(G, at + 10 * GDROM_FRAME_TIME);
	static const uint8_t subcode[12] = { 0x40, 0x01, 0, 0, 14 };
	uint8_t q[14];
	command(__LINE__, G, subcode, q, sizeof(q), 14);
	CHECK("GET_SCD: playing", q[1], GDROM_AUDIO_PLAYING);
	CHECK("GET_SCD: audio, ADR 1", q[4], 0x01);
	CHECK("GET_SCD: track 2", q[5], 2);
	CHECK("GET_SCD: 10 frames on", (unsigned) (q[11] << 16 | q[12] << 8 | q[13]), 760);
	CHECK("GET_SCD: 10 frames into the track", q[9], 10);
	runTo(G, at + 60 * GDROM_FRAME_TIME);
	command(__LINE__, G, subcode, q, sizeof(q), 14);
	CHECK("play's end: said once", q[1], GDROM_AUDIO_ENDED);
	CHECK("play's end: paused at its end", (unsigned) (q[11] << 16 | q[12] << 8 | q[13]), 800);
	command(__LINE__, G, subcode, q, sizeof(q), 14);
	CHECK("then no status", q[1], GDROM_AUDIO_NONE);

	// CD_SEEK: busy until the head is there
	static const uint8_t seek[12] = { 0x21, 0x01, 0x00, 0xB0, 0x5E };
	uint64_t start = now;
	sendPacket(__LINE__, G, seek, false);
	checkDone(__LINE__, G, false);
	CHECK("CD_SEEK: its time", now - start, GDROM_COMMAND_TIME + gdromSeekTime(800, 45150));
	CHECK("CD_SEEK: there", G->head, 45150);
	CHECK("CD_SEEK: paused", G->unit, GDROM_UNIT_PAUSE);
}

// The lid: open, the drive's status OPEN and no disc; through a reset; a read under way when it opens;
// closed on a disc again
static void testLid(struct GDROM* G) {
	gdromOpenLid(G);
	CHECK("open: the unit's status", gdromRead(G, GDROM_SECTOR) & 15, GDROM_UNIT_OPEN);
	static const uint8_t testUnit[12] = { 0 };
	sendPacket(__LINE__, G, testUnit, false);
	checkDone(__LINE__, G, true);
	CHECK("open: not ready", sense(G), GDROM_SENSE_NOT_READY << 8 | GDROM_ASC_NO_MEDIUM);
	gdromReset(G);
	CHECK("open through a reset", gdromRead(G, GDROM_SECTOR) & 15, GDROM_UNIT_OPEN);
	gdromInsert(G, &gdToc);
	CHECK("closed on a disc: paused", gdromRead(G, GDROM_SECTOR) & 15, GDROM_UNIT_PAUSE);
	static const uint8_t read[12] = { 0x30, 0x24, 0x00, 0xB0, 0x5E, 0, 0, 0, 0x00, 0x00, 0x08 };
	sendPacket(__LINE__, G, read, true);
	runTo(G, G->nextEvent);
	runTo(G, G->nextEvent);
	gdromOpenLid(G);
	CHECK("a read when it opens: ended", G->phase, GDROM_PHASE_COMMAND);
	checkDone(__LINE__, G, true);
	CHECK("a read when it opens: not ready", sense(G), GDROM_SENSE_NOT_READY << 8 | GDROM_ASC_NO_MEDIUM);
	CHECK("nothing left for the DMA", gdromDmaTake(G, (uint8_t[16]) { 0 }, 16), 0);
	gdromEject(G);
	CHECK("closed empty", gdromRead(G, GDROM_SECTOR) & 15, GDROM_UNIT_NODISC);
	gdromInsert(G, &gdToc);
}

static void testTiming(struct GDROM* G) {
	CHECK("a CD's start: 4x", gdromSectorTime(G, 150), HZ / 300);
	CHECK("the high-density area's start: 6x", gdromSectorTime(G, 45150), HZ / 450);
	CHECK("its end: 12x", gdromSectorTime(G, 45150 + 3 * 168050), HZ / 900);
	CHECK("a sector just ahead: no seek", gdromSeekTime(150, 166), 0);
	CHECK("a third of the stroke: 250 ms", gdromSeekTime(45150, 45150 + 183050), HZ / 4);
}

// The parts of a CD-ROM XA's sectors a read takes: Form 1's 2048 bytes by a Form 1 read, by "any" and
// by a Mode 1 read (docs/OPEN.md 13); a Form 2 sector by a Form 2 read, not by a Mode 1 one
static void testXaSectors(void) {
	static uint8_t raw[2352], out[2352];
	memset(raw + 1, 0xFF, 10);
	raw[15] = 2;
	for (unsigned i = 0; i < 2048; ++i) {
		raw[24 + i] = userByte(11976, i);
	}
	CHECK("Form 1 read as Form 1: its data", gdromSectorPart(0x28, false, raw, out), 2048);
	CHECK("from after the subheader", out[0], userByte(11976, 0));
	CHECK("read as any type", gdromSectorPart(0x20, false, raw, out), 2048);
	CHECK("read as Mode 1", gdromSectorPart(0x24, false, raw, out), 2048);
	CHECK("its data from after the subheader", out[2047], userByte(11976, 2047));
	CHECK("as Form 2: not that type", gdromSectorPart(0x2A, false, raw, out), (uint64_t) -1);
	CHECK("as Mode 2: subheader and all", gdromSectorPart(0x26, false, raw, out), 2336);
	raw[18] = raw[22] = 0x20;
	CHECK("Form 2 read as Form 2", gdromSectorPart(0x2A, false, raw, out), 2324);
	CHECK("as Mode 1: not that type", gdromSectorPart(0x24, false, raw, out), (uint64_t) -1);
}

// A state loaded: one the drive saved stays as it was; one crafted is brought into range, so the
// registers that follow can't take the drive past its tables
static void testLoaded(struct GDROM* G) {
	struct GDROM* S = malloc(sizeof(*S));
	if (!S) {
		return;
	}
	// saved in the middle of a reply, the host taking it by PIO
	static const uint8_t mode[12] = { 0x11, 0, 0, 0, 32 };
	sendPacket(__LINE__, G, mode, false);
	runWhileBusy(G);
	gdromRead(G, GDROM_DATA);
	memcpy(S, G, sizeof(*S));
	gdromLoaded(S);
	CHECK("a state saved mid-reply: as it was", memcmp(S, G, sizeof(*S)), 0);
	uint8_t rest[32];
	readPio(__LINE__, G, rest, sizeof(rest));
	memcpy(S, G, sizeof(*S));
	gdromLoaded(S);
	CHECK("a state saved between commands: as it was", memcmp(S, G, sizeof(*S)), 0);
	// a reply's data past the buffer
	memcpy(S, G, sizeof(*S));
	S->phase = GDROM_PHASE_DATA_IN;
	S->bufferStart = 0x7FFFFF00;
	S->bufferEnd = 0x7FFFFFFF;
	S->block = 0x1000;
	S->blockFirst = 200;
	S->blockCount = 255;
	gdromLoaded(S);
	for (unsigned i = 0; i < 8; ++i) {
		gdromRead(S, GDROM_DATA);
	}
	CHECK("crafted: the buffer's end inside it", S->bufferEnd <= GDROM_BUFFER_SIZE, 1);
	CHECK("crafted: the blocks", S->blockFirst < GDROM_BLOCKS && S->blockCount <= GDROM_BLOCKS, 1);
	// a packet's words past its 12 bytes, data from the host past SET_MODE's 10
	memcpy(S, G, sizeof(*S));
	S->phase = GDROM_PHASE_PACKET;
	S->packetWords = 200;
	gdromLoaded(S);
	gdromWrite(S, GDROM_DATA, 0x1234);
	CHECK("crafted: the packet's words", S->packetWords <= 6, 1);
	memcpy(S, G, sizeof(*S));
	S->phase = GDROM_PHASE_DATA_OUT;
	S->after = GDROM_AFTER_SET_MODE;
	S->packet[2] = 250;
	S->bufferStart = 0;
	S->bufferEnd = 0x20000;
	gdromLoaded(S);
	for (unsigned i = 0; i < 8; ++i) {
		gdromWrite(S, GDROM_DATA, 0xFFFF);
	}
	CHECK("crafted: SET_MODE's data", S->bufferEnd <= 10, 1);
	// a GD-ROM's table of contents without its second session, and flags that aren't 0 or 1
	memcpy(S, G, sizeof(*S));
	S->toc.sessionFirst[1] = 0;
	S->toc.last = 250;
	memset(&S->intrq, 7, 1);
	memset(&S->disc, 9, 1);
	gdromLoaded(S);
	static const uint8_t single[12] = { 0x14, 0, 0, 0x01, 0x98 };
	sendPacket(__LINE__, S, single, false);
	runWhileBusy(S);
	CHECK("crafted: the table of contents gone", S->toc.last, 0);
	uint8_t b;
	memcpy(&b, &S->disc, 1);
	CHECK("crafted: a flag", b, 1);
	free(S);
}

int main(void) {
	struct GDROM* G = calloc(1, sizeof(*G));
	if (!G) {
		return 1;
	}
	gdromInsert(G, &gdToc);
	gdromReset(G);
	testRegisters(G);
	testStatus(G);
	testMode(G);
	testToc(G);
	testPioRead(G);
	testDmaRead(G);
	testPlay(G);
	testLid(G);
	testTiming(G);
	testXaSectors();
	testLoaded(G);
	printf("gdromtest: %d checks, %d failed\n", checks, failures);
	free(G);
	return failures != 0;
}
