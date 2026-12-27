/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The GD-ROM drive (gdrom.h). The machine includes this file with these defined:
//   GDROM_NOW(G)                the machine's clock now
//   GDROM_HZ                    its clocks a second
//   GDROM_SCHEDULE(G)           G->nextEvent changed: the machine calls gdromEvents() at that clock
//   GDROM_INTRQ(G, asserted)    the drive's interrupt line (Holly's SB_ISTEXT bit 0)
//   GDROM_READ(G, fad, sector)  the disc's sector at a frame address, its 2352 bytes; false where it has none
//   GDROM_EXPECT(G, fad)        a read from a frame address has been asked for, and starts after the seek
//   GDROM_DMA(G)                data for a DMA read is in the buffer: the GD-DMA takes what it can with
//                               gdromDmaTake()
//   GDROM_PACKET(G)             (optional) a packet taken, in G->packet: for a trace
// and calls gdromReset() at power-on, gdromInsert() and gdromEject() for the disc (with the lid closed)
// and gdromAudio() for CD-DA's samples,
// and gdromOpenLid() for the lid opened, gdromEvents() when
// its clock reaches G->nextEvent, and gdromRead()/gdromWrite() for H'005F7000-H'005F70FF (the offset
// from there; registers 8 bits wide on 4-byte steps, the data register 16). It uses sqrt (math.h).

#ifndef GDROM_NEVER
#define GDROM_NEVER UINT64_MAX
#endif
#ifndef GDROM_PACKET
#define GDROM_PACKET(G) ((void) 0)
#endif

enum {
	GDROM_BSY = 0x80, GDROM_DRDY = 0x40, GDROM_DF = 0x20, GDROM_DSC = 0x10, GDROM_DRQ = 0x08, GDROM_CHECK = 0x01,
	GDROM_ABRT = 0x04,
	GDROM_COD = 1, GDROM_IO = 2,
	GDROM_NIEN = 2,
};
// Waiting for a command, taking a packet, busy with one, sending data to the host, taking it from it
enum { GDROM_PHASE_COMMAND, GDROM_PHASE_PACKET, GDROM_PHASE_BUSY, GDROM_PHASE_DATA_IN, GDROM_PHASE_DATA_OUT };
// What a data-out phase's data is for
enum { GDROM_AFTER_STATUS, GDROM_AFTER_SET_MODE };
// The registers, by offset from H'005F7000
enum {
	GDROM_ALTSTATUS = 0x18,  // read: alternate status; write: device control
	GDROM_DATA = 0x80,
	GDROM_ERROR = 0x84,      // write: features
	GDROM_REASON = 0x88,     // read: interrupt reason; write: sector count
	GDROM_SECTOR = 0x8C,
	GDROM_COUNT_LOW = 0x90,
	GDROM_COUNT_HIGH = 0x94,
	GDROM_SELECT = 0x98,
	GDROM_STATUS = 0x9C,     // write: command
};
// The sense keys and additional sense codes the drive reports (the SPI's Table 3.2 and Appendix I)
enum { GDROM_SENSE_NOT_READY = 2, GDROM_SENSE_ILLEGAL_REQUEST = 5 };
enum {
	GDROM_ASC_INVALID_COMMAND = 0x20, GDROM_ASC_INVALID_ADDRESS = 0x21, GDROM_ASC_INVALID_FIELD = 0x24,
	GDROM_ASC_NOT_THIS_MEDIA = 0x2C, GDROM_ASC_NO_MEDIUM = 0x3A, GDROM_ASC_WRONG_MODE = 0x64,
};
// GET_SCD's audio status
enum { GDROM_AUDIO_PLAYING = 0x11, GDROM_AUDIO_PAUSED = 0x12, GDROM_AUDIO_ENDED = 0x13, GDROM_AUDIO_NONE = 0x15 };

// ---- Timing (docs/OPEN.md 21)

// A packet taken to its reply, or to its work starting: 0.1 ms
#define GDROM_COMMAND_TIME (GDROM_HZ / 10000)
// A frame of CD-DA played: 1/75 of a second
#define GDROM_FRAME_TIME (GDROM_HZ / 75)

// The time a sector takes to pass the head. The disc turns at a constant 2000 rpm, so a sector passes
// faster the further out it is: the SPI gives 4x for a CD (and a GD-ROM's single-density area) and
// 6x to 12x across a GD-ROM's high-density area (1x: 75 sectors a second). Taken as 4x at a CD's
// start, 6x at the high-density area's and 12x at its end, the speed growing as the radius, whose
// square grows with the frames (a CD's 74 minutes ending near 9x).
static uint64_t gdromSectorTime(const struct GDROM* G, uint32_t fad) {
	double speed;
	if (G->toc.format == GDROM_FORMAT_GDROM && fad >= GDROM_FAD_HIGH_DENSITY) {
		speed = 6 * sqrt(1 + (fad - GDROM_FAD_HIGH_DENSITY) / 168050.0);
	} else {
		speed = 4 * sqrt(1 + (fad > GDROM_FAD_START ? fad - GDROM_FAD_START : 0) / 76000.0);
	}
	return (uint64_t) (GDROM_HZ / (75 * speed));
}

// A seek: the SPI's access time for a third of the disc's stroke is 250 ms at most. Taken as 30 ms (a
// turn and the settling) and the rest of the 250 ms in proportion to the frames crossed, a third of a
// GD-ROM's (183050) for the whole; nothing for a sector just ahead (the next one, or a few on).
static uint64_t gdromSeekTime(uint32_t from, uint32_t to) {
	if (to >= from && to - from <= 16) {
		return 0;
	}
	uint32_t distance = from > to ? from - to : to - from;
	return GDROM_HZ * 3 / 100 + (uint64_t) GDROM_HZ * 22 / 100 * (distance < 549300 ? distance : 549300) / 183050;
}

// ---- Events and the interrupt

static void gdromSchedule(struct GDROM* G) {
	uint64_t next = GDROM_NEVER;
	for (unsigned i = 0; i < GDROM_EVENT_COUNT; ++i) {
		next = G->eventAt[i] < next ? G->eventAt[i] : next;
	}
	G->nextEvent = next;
	GDROM_SCHEDULE(G);
}

static void gdromAt(struct GDROM* G, unsigned event, uint64_t clock) {
	G->eventAt[event] = clock;
	gdromSchedule(G);
}

// The command event, for a task
static void gdromTask(struct GDROM* G, uint8_t task, uint64_t clock) {
	G->task = task;
	gdromAt(G, GDROM_EVENT_COMMAND, clock);
}

// The line: the interrupt held, unless nIEN keeps it off the bus
static void gdromLine(struct GDROM* G) {
	GDROM_INTRQ(G, G->intrq && !(G->control & GDROM_NIEN));
}

static void gdromInterrupt(struct GDROM* G) {
	G->intrq = true;
	gdromLine(G);
}

// ---- The disc

// Where the head is: during CD-DA play it moves on a frame each 1/75 second
static uint32_t gdromHead(const struct GDROM* G) {
	if (G->unit == GDROM_UNIT_PLAY && GDROM_NOW(G) > G->playClock) {
		uint64_t played = (GDROM_NOW(G) - G->playClock) / GDROM_FRAME_TIME;
		return played < G->playEnd - G->playFad ? G->playFad + (uint32_t) played : G->playEnd;
	}
	return G->head;
}

// The track a frame address is in (the last one starting at or before it), 0 before the first
static unsigned gdromTrackAt(const struct GDROM* G, uint32_t fad) {
	unsigned found = 0;
	for (unsigned i = G->toc.first; i && i <= G->toc.last; ++i) {
		if (G->toc.track[i].fad && G->toc.track[i].fad <= fad) {
			found = i;
		}
	}
	return found;
}

// Where the disc's program area ends: its last session's lead-out
static uint32_t gdromDiscEnd(const struct GDROM* G) {
	return G->toc.sessions ? G->toc.leadOut[G->toc.sessions - 1] : 0;
}

// A packet's address: a frame address in its 3 bytes, or minutes, seconds and frames (binary) when
// msf is set
static uint32_t gdromAddress(const uint8_t* p, bool msf) {
	return msf ? ((uint32_t) p[0] * 60 + p[1]) * 75 + p[2] : (uint32_t) p[0] << 16 | (uint32_t) p[1] << 8 | p[2];
}

// A disc put in with the lid closed: the drive reads its table of contents and pauses at the start of
// its program area (a GD-ROM's high-density area)
static void gdromInsert(struct GDROM* G, const struct GDROMToc* toc) {
	G->disc = true;
	G->toc = *toc;
	G->audioSector = 0;
	G->unit = GDROM_UNIT_PAUSE;
	G->head = toc->format == GDROM_FORMAT_GDROM ? GDROM_FAD_HIGH_DENSITY : GDROM_FAD_START;
}

// No disc, the lid closed
static void gdromEject(struct GDROM* G) {
	G->disc = false;
	memset(&G->toc, 0, sizeof(G->toc));
	G->audioSector = 0;
	G->unit = GDROM_UNIT_NODISC;
	G->head = GDROM_FAD_START;
}

// ---- Commands' ends, and data to and from the host

// The command is done: the final status, CoD and IO set, and the interrupt. CHECK says the sense has
// an error in it.
static void gdromDone(struct GDROM* G) {
	G->phase = GDROM_PHASE_COMMAND;
	G->readLeft = 0;
	G->blockCount = 0;
	G->task = GDROM_TASK_NONE;
	G->eventAt[GDROM_EVENT_COMMAND] = GDROM_NEVER;
	gdromSchedule(G);
	G->status = GDROM_DRDY | GDROM_DSC | (G->senseKey ? GDROM_CHECK : 0);
	G->reason = GDROM_COD | GDROM_IO;
	gdromInterrupt(G);
}

static void gdromFail(struct GDROM* G, uint8_t key, uint8_t code) {
	G->senseKey = key;
	G->senseCode = code;
	G->senseQualifier = 0;
	gdromDone(G);
}

// The next block in the buffer offered to the host: DRQ with its length in the byte count, IO set and
// CoD clear, and the interrupt.
static void gdromOffer(struct GDROM* G) {
	G->block = G->blocks[G->blockFirst];
	G->phase = GDROM_PHASE_DATA_IN;
	G->byteCount = (uint16_t) G->block;
	G->reason = GDROM_IO;
	G->status = GDROM_DRDY | GDROM_DSC | GDROM_DRQ;
	gdromInterrupt(G);
}

// A reply for the host to read. Nothing to send ends the command at once.
static void gdromSend(struct GDROM* G, const uint8_t* data, uint32_t length) {
	G->readLeft = 0;
	G->bufferStart = 0;
	G->bufferEnd = length;
	if (!length) {
		gdromDone(G);
		return;
	}
	memcpy(G->buffer, data, length);
	G->blocks[0] = (uint16_t) length;
	G->blockFirst = 0;
	G->blockCount = 1;
	gdromOffer(G);
}

// Part of a block, from the packet's starting address (byte 2) for its allocation length (byte 4), as
// REQ_STAT and REQ_MODE take them
static void gdromSendPart(struct GDROM* G, const uint8_t* block, uint32_t size) {
	uint32_t offset = G->packet[2], length = G->packet[4];
	offset = offset < size ? offset : size;
	gdromSend(G, block + offset, length < size - offset ? length : size - offset);
}

// The first length bytes of a reply at most, length its allocation length
static void gdromSendUpTo(struct GDROM* G, const uint8_t* block, uint32_t size, uint32_t length) {
	gdromSend(G, block, length < size ? length : size);
}

// Data from the host: IO and CoD clear, DRQ, and the interrupt.
static void gdromReceive(struct GDROM* G, uint32_t length, uint8_t after) {
	if (!length) {
		gdromDone(G);
		return;
	}
	G->bufferStart = 0;
	G->bufferEnd = length;
	G->after = after;
	G->phase = GDROM_PHASE_DATA_OUT;
	G->byteCount = (uint16_t) length;
	G->reason = 0;
	G->status = GDROM_DRDY | GDROM_DSC | GDROM_DRQ;
	gdromInterrupt(G);
}

// ---- Reading

// The part of a sector a read asked for (CD_READ's byte 1: the data select in bits 4-7, header, subheader,
// data and "other" (all 2352 bytes), and the expected data type in bits 1-3) into out: its length, or -1
// when the sector isn't of the type asked for. An audio sector is always all of it. A Mode 2 read (type
// 3, or 6 for a disc that isn't XA) has the 2336 bytes after the header, the subheader at their start;
// Form 1 and Form 2 reads have the user data after the subheader, and so does a Mode 1 read of a Form 1
// sector. docs/OPEN.md 13.
static int gdromSectorPart(uint8_t select, bool audio, const uint8_t* raw, uint8_t* out) {
	unsigned type = (select >> 1) & 7, parts = select >> 4;
	if (audio || (parts & 1)) {
		if (audio ? type > 1 : type == 1) {
			return -1;
		}
		memcpy(out, raw, 2352);
		return 2352;
	}
	unsigned mode = raw[15];
	bool form2 = mode == 2 && (raw[18] & 0x20);
	unsigned start, length;
	switch (type) {
	case 0:  // any
		if (mode == 2) {
			start = 24;
			length = form2 ? 2324 : 2048;
		} else {
			start = 16;
			length = 2048;
		}
		break;
	case 2:  // Mode 1, or Mode 2 Form 1's 2048 bytes (the BIOS reads a CD-ROM XA's IP.BIN so)
		if (mode != 1 && (mode != 2 || form2)) {
			return -1;
		}
		start = mode == 1 ? 16 : 24;
		length = 2048;
		break;
	case 3:  // Mode 2
	case 6:  // Mode 2 of a disc that isn't XA
		if (mode != 2) {
			return -1;
		}
		start = 16;
		length = 2336;
		break;
	case 4:  // Mode 2 Form 1
	case 5:  // Form 2
		if (mode != 2 || form2 != (type == 5)) {
			return -1;
		}
		start = 24;
		length = form2 ? 2324 : 2048;
		break;
	default: return -1;  // CD-DA asked for, or a type that isn't one
	}
	unsigned from = parts & 8 ? 12 : (parts & 4) && mode == 2 ? 16 : start;
	unsigned to = parts & 2 ? start + length : (parts & 4) && mode == 2 ? 24 : 16;
	if (to <= from) {
		return 0;
	}
	memcpy(out, raw + from, to - from);
	return (int) (to - from);
}

// The next sector of a read, into the buffer when there is room for it (the data still there moved to
// the buffer's start first): then the GD-DMA takes it, or for PIO it waits its turn as a block of its
// own; the one after comes a sector's time later. Without room, reading stops until the host has
// taken some (gdromTaken()).
static void gdromReadSector(struct GDROM* G) {
	if (G->bufferStart && G->bufferEnd + 2352 > GDROM_BUFFER_SIZE) {
		memmove(G->buffer, G->buffer + G->bufferStart, G->bufferEnd - G->bufferStart);
		G->bufferEnd -= G->bufferStart;
		G->bufferStart = 0;
	}
	if (G->bufferEnd + 2352 > GDROM_BUFFER_SIZE || G->blockCount == GDROM_BLOCKS) {
		return;
	}
	uint8_t raw[2352];
	uint32_t fad = G->readFad;
	unsigned track = gdromTrackAt(G, fad);
	bool audio = track && !(G->toc.track[track].control & 4);
	if (!GDROM_READ(G, fad, raw)) {
		memset(raw, 0, sizeof(raw));
	}
	int length = gdromSectorPart(G->readSelect, audio, raw, G->buffer + G->bufferEnd);
	if (length < 0) {
		gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_WRONG_MODE);
		return;
	}
	G->bufferEnd += (uint32_t) length;
	G->head = ++G->readFad;
	if (--G->readLeft) {
		gdromTask(G, GDROM_TASK_READ, GDROM_NOW(G) + gdromSectorTime(G, G->readFad));
	}
	if (G->readDma) {
		GDROM_DMA(G);
		// the last sector had nothing for the host (a select of none of its parts): the read ends here
		if (G->phase == GDROM_PHASE_BUSY && !G->readLeft && G->bufferStart == G->bufferEnd) {
			gdromDone(G);
		}
		return;
	}
	if (length) {
		G->blocks[(G->blockFirst + G->blockCount++) % GDROM_BLOCKS] = (uint16_t) length;
		if (G->phase != GDROM_PHASE_DATA_IN) {
			gdromOffer(G);
		}
	} else if (!G->readLeft && G->phase != GDROM_PHASE_DATA_IN && !G->blockCount) {
		gdromDone(G);
	}
}

// The host has taken data (a PIO block, or what the GD-DMA could): the read goes on if it had stopped
// for room, the next block is offered, and the command ends when the last of its data is gone.
static void gdromTaken(struct GDROM* G) {
	if (G->readLeft && G->eventAt[GDROM_EVENT_COMMAND] == GDROM_NEVER) {
		gdromTask(G, GDROM_TASK_READ, GDROM_NOW(G) + gdromSectorTime(G, G->readFad));
	}
	if (!G->readDma && G->blockCount) {
		gdromOffer(G);
		return;
	}
	if (G->bufferStart == G->bufferEnd && !G->readLeft) {
		gdromDone(G);
		return;
	}
	G->phase = GDROM_PHASE_BUSY;
	G->status = GDROM_BSY;
}

// The GD-DMA takes up to length bytes of a DMA read's data: how many it got
static uint32_t gdromDmaTake(struct GDROM* G, uint8_t* out, uint32_t length) {
	if (!G->readDma || G->phase != GDROM_PHASE_BUSY) {
		return 0;
	}
	uint32_t n = G->bufferEnd - G->bufferStart;
	n = n < length ? n : length;
	memcpy(out, G->buffer + G->bufferStart, n);
	G->bufferStart += n;
	if (n) {
		gdromTaken(G);
	}
	return n;
}

// ---- Sega's packet commands (the SPI's chapter 8)

// Where the head is, as REQ_STAT and GET_SCD's subchannel Q give it: the track (0 before the first)
// and its control, the index (1 in a track, 0 before), the frames into the track
static unsigned gdromPosition(const struct GDROM* G, uint32_t fad, uint8_t* control, uint8_t* index, uint32_t* relative) {
	unsigned track = gdromTrackAt(G, fad);
	*control = track ? G->toc.track[track].control : 4;
	*index = track ? 1 : 0;
	*relative = track ? fad - G->toc.track[track].fad : 0;
	return track;
}

static uint8_t gdromBcd(unsigned n) {
	return (uint8_t) ((n / 10) << 4 | n % 10);
}

// GET_SCD's reply in the format asked for (byte 1: 0 the raw subchannel, 1 Q, 2 the catalogue number,
// 3 the track's ISRC); the audio status that says play ended is reported once.
static void gdromSubcode(struct GDROM* G) {
	uint8_t reply[100] = { 0 };
	unsigned format = G->packet[1] & 15, length;
	uint32_t fad = gdromHead(G), relative;
	uint8_t control, index;
	unsigned track = gdromPosition(G, fad, &control, &index, &relative);
	reply[1] = G->audioStatus;
	switch (format) {
	case 0: {
		// P set in the pause before a track; Q as on the disc (BCD times, a CRC), its bits in bit 6 of
		// each of the 96 bytes
		length = 100;
		reply[3] = 100;
		uint8_t q[12] = { (uint8_t) (control << 4 | 1), gdromBcd(track), gdromBcd(index), gdromBcd(relative / 4500), gdromBcd(relative / 75 % 60),
		                  gdromBcd(relative % 75), 0, gdromBcd(fad / 4500), gdromBcd(fad / 75 % 60), gdromBcd(fad % 75) };
		uint16_t crc = 0;
		for (unsigned i = 0; i < 10; ++i) {
			crc ^= (uint16_t) (q[i] << 8);
			for (unsigned b = 0; b < 8; ++b) {
				crc = crc & 0x8000 ? (uint16_t) (crc << 1 ^ 0x1021) : (uint16_t) (crc << 1);
			}
		}
		crc = (uint16_t) ~crc;
		q[10] = (uint8_t) (crc >> 8);
		q[11] = (uint8_t) crc;
		for (unsigned i = 0; i < 96; ++i) {
			reply[4 + i] = (uint8_t) ((index ? 0 : 0x80) | ((q[i / 8] >> (7 - i % 8)) & 1) << 6);
		}
		break;
	}
	case 1:
		length = 14;
		reply[3] = 14;
		reply[4] = (uint8_t) (control << 4 | 1);
		reply[5] = (uint8_t) track;
		reply[6] = index;
		reply[7] = (uint8_t) (relative >> 16);
		reply[8] = (uint8_t) (relative >> 8);
		reply[9] = (uint8_t) relative;
		reply[11] = (uint8_t) (fad >> 16);
		reply[12] = (uint8_t) (fad >> 8);
		reply[13] = (uint8_t) fad;
		break;
	case 2:
	case 3:
		// no catalogue number, no ISRC
		length = 24;
		reply[3] = 24;
		reply[4] = (uint8_t) format;
		break;
	default: gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_FIELD); return;
	}
	if (G->audioStatus == GDROM_AUDIO_ENDED) {
		G->audioStatus = GDROM_AUDIO_NONE;
	}
	gdromSendUpTo(G, reply, length, (uint32_t) G->packet[3] << 8 | G->packet[4]);
}

// GET_TOC: the table of contents of an area (byte 1 bit 0: the high-density area's), 102 entries of 4
// bytes: each track's control and ADR, then its frame address (FFFFFFFFh for one the area hasn't); the
// first track, the last track and the lead-out.
static void gdromToc(struct GDROM* G) {
	uint8_t toc[408];
	memset(toc, 0xFF, sizeof(toc));
	bool high = G->packet[1] & 1, gd = G->toc.format == GDROM_FORMAT_GDROM;
	if (high && !gd) {
		gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_NOT_THIS_MEDIA);
		return;
	}
	unsigned first = G->toc.first, last = G->toc.last;
	uint32_t leadOut = gdromDiscEnd(G);
	if (gd) {
		// the single-density area is the first session, the high-density area the rest
		first = high ? G->toc.sessionFirst[1] : G->toc.first;
		last = high ? G->toc.last : G->toc.sessionFirst[1] - 1u;
		leadOut = high ? leadOut : G->toc.leadOut[0];
	}
	for (unsigned i = first; i && i <= last; ++i) {
		const struct GDROMTrack* t = &G->toc.track[i];
		if (t->fad) {
			uint8_t* e = toc + 4 * (i - 1);
			e[0] = (uint8_t) (t->control << 4 | 1);
			e[1] = (uint8_t) (t->fad >> 16);
			e[2] = (uint8_t) (t->fad >> 8);
			e[3] = (uint8_t) t->fad;
		}
	}
	uint8_t firstControl = (uint8_t) (G->toc.track[first].control << 4 | 1), lastControl = (uint8_t) (G->toc.track[last].control << 4 | 1);
	uint8_t tail[12] = { firstControl, (uint8_t) first, 0, 0, lastControl, (uint8_t) last, 0, 0,
	                     lastControl, (uint8_t) (leadOut >> 16), (uint8_t) (leadOut >> 8), (uint8_t) leadOut };
	memcpy(toc + 396, tail, sizeof(tail));
	gdromSendUpTo(G, toc, sizeof(toc), (uint32_t) G->packet[3] << 8 | G->packet[4]);
}

// REQ_SES: session 0 gives how many there are and where the disc's lead-out is; another, its first
// track and where that starts
static void gdromSession(struct GDROM* G) {
	uint8_t reply[6] = { G->unit };
	unsigned session = G->packet[2];
	if (G->disc) {
		uint32_t fad;
		if (!session) {
			reply[2] = G->toc.sessions;
			fad = gdromDiscEnd(G);
		} else if (session <= G->toc.sessions) {
			reply[2] = G->toc.sessionFirst[session - 1];
			fad = G->toc.track[reply[2]].fad;
		} else {
			gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_FIELD);
			return;
		}
		reply[3] = (uint8_t) (fad >> 16);
		reply[4] = (uint8_t) (fad >> 8);
		reply[5] = (uint8_t) fad;
	}
	gdromSendUpTo(G, reply, sizeof(reply), G->packet[4]);
}

// CD_READ and CD_READ2: sectors from a frame address (or a time), by DMA when the features register
// said so at the packet, a sector a block by PIO otherwise
static void gdromStartRead(struct GDROM* G) {
	const uint8_t* p = G->packet;
	uint32_t start = gdromAddress(p + 2, p[1] & 1);
	uint32_t count = p[0] == 0x30 ? (uint32_t) p[8] << 16 | (uint32_t) p[9] << 8 | p[10] : (uint32_t) p[6] << 8 | p[7];
	if (start < GDROM_FAD_START || start >= gdromDiscEnd(G)) {
		gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_ADDRESS);
		return;
	}
	G->unit = GDROM_UNIT_PAUSE;
	G->audioStatus = GDROM_AUDIO_NONE;
	if (!count) {
		G->head = start;
		gdromDone(G);
		return;
	}
	G->readSelect = p[1];
	G->readDma = G->features & 1;
	G->readFad = start;
	G->readLeft = count;
	G->bufferStart = G->bufferEnd = 0;
	G->blockCount = 0;
	G->phase = GDROM_PHASE_BUSY;
	GDROM_EXPECT(G, start);
	gdromTask(G, GDROM_TASK_READ, GDROM_NOW(G) + gdromSeekTime(G->head, start) + gdromSectorTime(G, start));
}

// Leaving play (or scan) for another state: the head stays where play had got to
static void gdromStopPlay(struct GDROM* G) {
	G->head = gdromHead(G);
	G->eventAt[GDROM_EVENT_PLAY] = GDROM_NEVER;
	gdromSchedule(G);
}

// CD_PLAY: CD-DA from a frame address or a time to another (0, or past the lead-out: to the lead-out),
// repeated as asked; parameter type 7 goes on from where it paused
static void gdromPlay(struct GDROM* G) {
	const uint8_t* p = G->packet;
	unsigned type = p[1] & 7;
	uint32_t end = gdromDiscEnd(G);
	if (type == 7) {
		if (G->unit != GDROM_UNIT_PAUSE && G->unit != GDROM_UNIT_PLAY && G->unit != GDROM_UNIT_SCAN) {
			gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_FIELD);
			return;
		}
		gdromStopPlay(G);
		G->playFad = G->head;
	} else if (type == 1 || type == 2) {
		uint32_t from = gdromAddress(p + 2, type == 2), to = gdromAddress(p + 8, type == 2);
		if (from < GDROM_FAD_START || from >= end) {
			gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_ADDRESS);
			return;
		}
		gdromStopPlay(G);
		G->playStart = G->playFad = from;
		G->playEnd = to && to < end ? to : end;
		G->playRepeat = p[6] & 15;
	} else {
		gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_FIELD);
		return;
	}
	G->playClock = GDROM_NOW(G) + gdromSeekTime(G->head, G->playFad);
	G->head = G->playFad;
	G->unit = GDROM_UNIT_PLAY;
	G->audioStatus = GDROM_AUDIO_PLAYING;
	gdromAt(G, GDROM_EVENT_PLAY, G->playClock + (uint64_t) (G->playEnd > G->playFad ? G->playEnd - G->playFad : 0) * GDROM_FRAME_TIME);
	gdromDone(G);
}

// Play reaches its end: again from its start while repeats are left, then a pause there
static void gdromPlayEnd(struct GDROM* G) {
	if (G->unit != GDROM_UNIT_PLAY) {
		return;
	}
	if (G->playRepeat) {
		if (G->playRepeat != 15) {
			--G->playRepeat;
		}
		G->playFad = G->head = G->playStart;
		G->playClock = GDROM_NOW(G);
		gdromAt(G, GDROM_EVENT_PLAY, G->playClock + (uint64_t) (G->playEnd - G->playFad) * GDROM_FRAME_TIME);
		return;
	}
	G->head = G->playEnd;
	G->unit = GDROM_UNIT_PAUSE;
	G->audioStatus = GDROM_AUDIO_ENDED;
}

// CD_SEEK: to a frame address or a time, then a pause there (the command ends when the head gets
// there); or stop (to the home position, the drive standing by), or pause where it is
static void gdromSeek(struct GDROM* G) {
	const uint8_t* p = G->packet;
	unsigned type = p[1] & 15;
	if (type == 1 || type == 2) {
		uint32_t to = gdromAddress(p + 2, type == 2);
		if (to < GDROM_FAD_START || to >= gdromDiscEnd(G)) {
			gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_ADDRESS);
			return;
		}
		gdromStopPlay(G);
		G->unit = GDROM_UNIT_SEEK;
		G->audioStatus = GDROM_AUDIO_NONE;
		G->readFad = to;
		G->phase = GDROM_PHASE_BUSY;
		gdromTask(G, GDROM_TASK_SEEK, GDROM_NOW(G) + gdromSeekTime(G->head, to));
		return;
	}
	if (type == 3) {
		gdromStopPlay(G);
		G->unit = GDROM_UNIT_STANDBY;
		G->head = GDROM_FAD_START;
		G->audioStatus = GDROM_AUDIO_NONE;
	} else if (type == 4) {
		if (G->unit == GDROM_UNIT_PLAY || G->unit == GDROM_UNIT_SCAN) {
			gdromStopPlay(G);
			G->audioStatus = GDROM_AUDIO_PAUSED;
		}
		G->unit = GDROM_UNIT_PAUSE;
	} else {
		gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_FIELD);
		return;
	}
	gdromDone(G);
}

// Whether a command needs a disc in the drive
static bool gdromNeedsDisc(uint8_t command) {
	switch (command) {
	case 0x14:
	case 0x20:
	case 0x21:
	case 0x22:
	case 0x30:
	case 0x31:
	case 0x40:
	case 0x70:
	case 0x71: return true;
	}
	return false;
}

// A packet, once the drive has taken it
static void gdromPacket(struct GDROM* G) {
	const uint8_t* p = G->packet;
	GDROM_PACKET(G);
	if (p[0] != 0x13) {
		// another command clears the sense REQ_ERROR would give
		G->senseKey = G->senseCode = G->senseQualifier = 0;
	}
	if (!G->disc && gdromNeedsDisc(p[0])) {
		gdromFail(G, GDROM_SENSE_NOT_READY, GDROM_ASC_NO_MEDIUM);
		return;
	}
	switch (p[0]) {
	case 0x00:  // TEST_UNIT
		if (!G->disc) {
			gdromFail(G, GDROM_SENSE_NOT_READY, GDROM_ASC_NO_MEDIUM);
		} else {
			gdromDone(G);
		}
		return;
	case 0x10: {  // REQ_STAT: the drive's status, the disc's format, where the head is
		uint32_t fad = G->disc ? gdromHead(G) : GDROM_FAD_START, relative;
		uint8_t control, index;
		unsigned track = gdromPosition(G, fad, &control, &index, &relative);
		uint8_t stat[10] = { G->unit, (uint8_t) (G->toc.format << 4 | (G->playRepeat & 15)), (uint8_t) (control << 4 | 1), (uint8_t) track, index,
		                     (uint8_t) (fad >> 16), (uint8_t) (fad >> 8), (uint8_t) fad };
		gdromSendPart(G, stat, sizeof(stat));
		return;
	}
	case 0x11:  // REQ_MODE
		gdromSendPart(G, G->mode, sizeof(G->mode));
		return;
	case 0x12: {  // SET_MODE: only the first 10 bytes can be set
		uint32_t offset = p[2] < 10 ? p[2] : 10, length = p[4];
		G->packet[2] = (uint8_t) offset;
		gdromReceive(G, length < 10 - offset ? length : 10 - offset, GDROM_AFTER_SET_MODE);
		return;
	}
	case 0x13: {  // REQ_ERROR: the sense, which it then clears; bytes 4-7 where the head was
		uint32_t fad = gdromHead(G);
		uint8_t sense[10] = { 0xF0, 0, G->senseKey, 0, (uint8_t) (fad >> 24), (uint8_t) (fad >> 16), (uint8_t) (fad >> 8), (uint8_t) fad, G->senseCode, G->senseQualifier };
		G->senseKey = G->senseCode = G->senseQualifier = 0;
		gdromSendUpTo(G, sense, sizeof(sense), p[4]);
		return;
	}
	case 0x14:  // GET_TOC
		gdromToc(G);
		return;
	case 0x15:  // REQ_SES
		gdromSession(G);
		return;
	case 0x16:  // CD_OPEN: the Dreamcast's lid is opened by hand, so nothing changes
		gdromDone(G);
		return;
	case 0x20:  // CD_PLAY
		gdromPlay(G);
		return;
	case 0x21:  // CD_SEEK
		gdromSeek(G);
		return;
	case 0x22:  // CD_SCAN: the head stays where it is (the scan's movement isn't kept)
		if (G->unit != GDROM_UNIT_PLAY && G->unit != GDROM_UNIT_PAUSE && G->unit != GDROM_UNIT_SCAN) {
			gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_FIELD);
			return;
		}
		gdromStopPlay(G);
		G->unit = GDROM_UNIT_SCAN;
		gdromDone(G);
		return;
	case 0x30:  // CD_READ
	case 0x31:  // CD_READ2 (its pre-read address isn't used)
		gdromStartRead(G);
		return;
	case 0x40:  // GET_SCD
		gdromSubcode(G);
		return;
	case 0x70:  // with 71h, the security check (docs/OPEN.md 13)
		gdromDone(G);
		return;
	}
	gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_COMMAND);
}

// The drive's own time: a packet taken, a read's next sector, a seek's end; play's end
static void gdromEvents(struct GDROM* G) {
	uint64_t at = GDROM_NOW(G);
	if (G->eventAt[GDROM_EVENT_PLAY] <= at) {
		G->eventAt[GDROM_EVENT_PLAY] = GDROM_NEVER;
		gdromPlayEnd(G);
	}
	if (G->eventAt[GDROM_EVENT_COMMAND] <= at) {
		G->eventAt[GDROM_EVENT_COMMAND] = GDROM_NEVER;
		uint8_t task = G->task;
		G->task = GDROM_TASK_NONE;
		switch (task) {
		case GDROM_TASK_PACKET: gdromPacket(G); break;
		case GDROM_TASK_READ: gdromReadSector(G); break;
		case GDROM_TASK_SEEK:
			G->head = G->readFad;
			G->unit = GDROM_UNIT_PAUSE;
			gdromDone(G);
			break;
		}
	}
	gdromSchedule(G);
}

// ---- Reset

// CD-DA's sample at a clock: while playing, the frame the head is on then and the sample in it (588 a
// frame, left then right, 16 bits each, the less significant byte first: docs/OPEN.md 20); silence
// otherwise, and on a data track.
static void gdromAudio(struct GDROM* G, uint64_t clock, int16_t lr[2]) {
	lr[0] = lr[1] = 0;
	if (G->unit != GDROM_UNIT_PLAY || clock < G->playClock) {
		return;
	}
	uint64_t t = clock - G->playClock, frames = t / GDROM_FRAME_TIME;
	if (frames >= G->playEnd - G->playFad) {
		return;
	}
	uint32_t fad = G->playFad + (uint32_t) frames;
	if (G->audioSector != fad + 1) {
		unsigned track = gdromTrackAt(G, fad);
		if (!track || (G->toc.track[track].control & 4) || !GDROM_READ(G, fad, G->audio)) {
			memset(G->audio, 0, sizeof(G->audio));
		}
		G->audioSector = fad + 1;
	}
	const uint8_t* p = &G->audio[4 * (unsigned) (t % GDROM_FRAME_TIME * 588 / GDROM_FRAME_TIME)];
	lr[0] = (int16_t) (p[0] | p[1] << 8);
	lr[1] = (int16_t) (p[2] | p[3] << 8);
}

static void gdromReset(struct GDROM* G) {
	bool disc = G->disc, open = G->unit == GDROM_UNIT_OPEN;
	struct GDROMToc toc = G->toc;
	memset(G, 0, offsetof(struct GDROM, buffer));
	G->status = GDROM_DRDY | GDROM_DSC;
	G->error = 1;
	G->byteCount = 0xEB14;  // ATAPI's signature
	G->audioStatus = GDROM_AUDIO_NONE;
	// REQ_MODE's block: standby time 180 seconds, the read flags and retries, and the drive's names
	static const uint8_t mode[32] = { 0, 0, 0, 0, 0x00, 0xB4, 0x19, 0, 0, 0x08, 'S', 'E', ' ', ' ', ' ', ' ', ' ', ' ', 'R', 'e', 'v', ' ', '6', '.', '4', '3', '9', '9', '0', '4', '0', '8' };
	memcpy(G->mode, mode, sizeof(mode));
	for (unsigned i = 0; i < GDROM_EVENT_COUNT; ++i) {
		G->eventAt[i] = GDROM_NEVER;
	}
	if (disc) {
		gdromInsert(G, &toc);
	} else {
		gdromEject(G);
		G->unit = open ? GDROM_UNIT_OPEN : G->unit;
	}
	gdromSchedule(G);
}

// ---- ATA commands

// Stops whatever command is under way (soft reset, NOP)
static void gdromAbort(struct GDROM* G) {
	G->phase = GDROM_PHASE_COMMAND;
	G->readLeft = 0;
	G->blockCount = 0;
	G->bufferStart = G->bufferEnd = 0;
	if (G->unit == GDROM_UNIT_SEEK) {
		G->unit = GDROM_UNIT_PAUSE;
	}
	G->task = GDROM_TASK_NONE;
	G->eventAt[GDROM_EVENT_COMMAND] = GDROM_NEVER;
	gdromSchedule(G);
}

// The lid opened: the disc out of reach, the drive's status OPEN until a disc is put in (or none, the
// lid closed). Play stops; a read or a seek under way ends with "not ready, no medium".
static void gdromOpenLid(struct GDROM* G) {
	bool working = G->readLeft || G->task == GDROM_TASK_SEEK;
	if (working) {
		gdromAbort(G);
	}
	gdromStopPlay(G);
	gdromEject(G);
	G->unit = GDROM_UNIT_OPEN;
	G->audioStatus = GDROM_AUDIO_NONE;
	if (working) {
		gdromFail(G, GDROM_SENSE_NOT_READY, GDROM_ASC_NO_MEDIUM);
	}
}

static void gdromCommand(struct GDROM* G, uint8_t command) {
	if ((G->status & GDROM_BSY) && command != 0x08 && command != 0x00) {
		return;  // only soft reset and NOP are taken while busy
	}
	switch (command) {
	case 0x08:  // soft reset: the signature back, no interrupt; a stopped disc starts turning again
		gdromAbort(G);
		G->error = 1;
		G->reason = 1;
		G->byteCount = 0xEB14;
		if (G->unit == GDROM_UNIT_STANDBY) {
			G->unit = GDROM_UNIT_PAUSE;
		}
		G->status = GDROM_DRDY | GDROM_DSC;
		return;
	case 0x90:  // EXECUTE DEVICE DIAGNOSTIC: passed (code 01h)
		G->error = 1;
		G->status = GDROM_DRDY | GDROM_DSC;
		gdromInterrupt(G);
		return;
	case 0xA0:  // PACKET: the 12 bytes come through the data register, CoD set, no interrupt
		G->phase = GDROM_PHASE_PACKET;
		G->packetWords = 0;
		G->reason = GDROM_COD;
		G->status = GDROM_DSC | GDROM_DRQ;
		return;
	case 0xA1: {  // IDENTIFY DEVICE: the maker, the model and the firmware's version, 80 bytes, by PIO
		static const uint8_t identify[80] = {
			0x20, 0x20, 0x20, 0x00, [16] = 'S', 'E', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			'C', 'D', '-', 'R', 'O', 'M', ' ', 'D', 'R', 'I', 'V', 'E', ' ', ' ', ' ', ' ', '6', '.', '4', '3' };
		G->error = 0;
		gdromSend(G, identify, sizeof(identify));
		return;
	}
	case 0xEF:  // SET FEATURES: feature 3 takes the transfer mode from the sector count
		G->error = 0;
		G->status = GDROM_DRDY | GDROM_DSC;
		gdromInterrupt(G);
		return;
	case 0x00:  // NOP: ends the command under way, and is itself aborted
		gdromAbort(G);
		break;
	}
	// anything else is aborted
	G->error = GDROM_ABRT | (uint8_t) (G->senseKey << 4);
	G->status = GDROM_DRDY | GDROM_CHECK;
	gdromInterrupt(G);
}

// ---- The registers

static uint32_t gdromRead(struct GDROM* G, uint32_t r) {
	switch (r) {
	case GDROM_ALTSTATUS: return G->status;
	case GDROM_STATUS:
		// reading the status ends the interrupt
		if (G->intrq) {
			G->intrq = false;
			gdromLine(G);
		}
		return G->status;
	case GDROM_DATA: {
		if (G->phase != GDROM_PHASE_DATA_IN) {
			return 0;
		}
		uint32_t at = G->bufferStart, n = G->block > 1 ? 2 : 1;
		uint16_t v = (uint16_t) (G->buffer[at] | (n == 2 ? G->buffer[at + 1] << 8 : 0));
		G->bufferStart += n;
		G->block -= n;
		if (!G->block) {
			G->blockFirst = (uint8_t) ((G->blockFirst + 1) % GDROM_BLOCKS);
			--G->blockCount;
			G->phase = GDROM_PHASE_BUSY;
			gdromTaken(G);
		}
		return v;
	}
	case GDROM_ERROR: return (G->error & 0x0F) | (uint8_t) (G->senseKey << 4);
	case GDROM_REASON: return G->reason;
	case GDROM_SECTOR: return (uint32_t) (G->toc.format << 4 | G->unit);
	case GDROM_COUNT_LOW: return G->byteCount & 0xFF;
	case GDROM_COUNT_HIGH: return G->byteCount >> 8;
	case GDROM_SELECT: return G->driveSelect;
	}
	return 0;
}

static void gdromWrite(struct GDROM* G, uint32_t r, uint32_t v) {
	switch (r) {
	case GDROM_ALTSTATUS:
		// nIEN; SRST isn't used by this drive (the SPI's 3.3.1.3)
		G->control = (uint8_t) v;
		gdromLine(G);
		return;
	case GDROM_DATA:
		if (G->phase == GDROM_PHASE_PACKET) {
			G->packet[G->packetWords * 2] = (uint8_t) v;
			G->packet[G->packetWords * 2 + 1] = (uint8_t) (v >> 8);
			if (++G->packetWords == 6) {
				// the packet taken: busy until the drive has worked it out
				G->phase = GDROM_PHASE_BUSY;
				G->status = GDROM_BSY;
				gdromTask(G, GDROM_TASK_PACKET, GDROM_NOW(G) + GDROM_COMMAND_TIME);
			}
		} else if (G->phase == GDROM_PHASE_DATA_OUT) {
			G->buffer[G->bufferStart] = (uint8_t) v;
			G->buffer[G->bufferStart + 1] = (uint8_t) (v >> 8);
			G->bufferStart += 2;
			if (G->bufferStart >= G->bufferEnd) {
				if (G->after == GDROM_AFTER_SET_MODE) {
					memcpy(G->mode + G->packet[2], G->buffer, G->bufferEnd);
				}
				gdromDone(G);
			}
		}
		return;
	case GDROM_ERROR: G->features = (uint8_t) v; return;
	case GDROM_REASON: G->sectorCount = (uint8_t) v; return;
	case GDROM_COUNT_LOW: G->byteCount = (uint16_t) ((G->byteCount & 0xFF00) | (v & 0xFF)); return;
	case GDROM_COUNT_HIGH: G->byteCount = (uint16_t) ((G->byteCount & 0x00FF) | (v & 0xFF) << 8); return;
	case GDROM_SELECT: G->driveSelect = (uint8_t) v; return;
	case GDROM_STATUS:
		// writing a command ends a held interrupt
		if (G->intrq) {
			G->intrq = false;
			gdromLine(G);
		}
		if (!(G->driveSelect & 0x10)) {  // a second drive isn't there
			gdromCommand(G, (uint8_t) v);
		}
		return;
	}
}

// ---- A state

// After a state is loaded: every index, size and flag brought into range, so that one crafted can't
// make the drive read or write past its tables. A state this drive saved is left as it was.
static void gdromLoaded(struct GDROM* G) {
	// flags: any byte but 0 is true
	bool* flags[] = { &G->intrq, &G->disc, &G->readDma };
	for (unsigned i = 0; i < sizeof(flags) / sizeof(flags[0]); ++i) {
		uint8_t b;
		memcpy(&b, flags[i], 1);
		*flags[i] = b != 0;
	}
	G->phase = G->phase <= GDROM_PHASE_DATA_OUT ? G->phase : GDROM_PHASE_COMMAND;
	G->after = G->after <= GDROM_AFTER_SET_MODE ? G->after : GDROM_AFTER_STATUS;
	G->task = G->task <= GDROM_TASK_SEEK ? G->task : GDROM_TASK_NONE;
	G->unit = G->unit <= GDROM_UNIT_ERROR ? G->unit : GDROM_UNIT_NODISC;
	// (6 when the packet's in; fewer while it's being taken)
	G->packetWords = G->packetWords < (G->phase == GDROM_PHASE_PACKET ? 6 : 7) ? G->packetWords : 0;
	// the table of contents: tracks 1 to 99, sessions that are there; a GD-ROM's high-density area
	// from its second session's first track. One that isn't so goes (no disc's).
	struct GDROMToc* T = &G->toc;
	bool tocRight = T->first <= T->last && T->last <= 99 && (T->first || !T->last) && T->sessions <= GDROM_SESSIONS;
	for (unsigned s = 0; s < GDROM_SESSIONS; ++s) {
		tocRight &= T->sessionFirst[s] <= 99;
	}
	if (T->format == GDROM_FORMAT_GDROM) {
		tocRight &= T->sessions >= 2 && T->sessionFirst[1] >= 1;
	}
	if (!tocRight) {
		memset(T, 0, sizeof(*T));
	}
	// the buffer: its data inside it; data from the host only SET_MODE's (10 bytes at most)
	G->bufferEnd = G->bufferEnd <= GDROM_BUFFER_SIZE ? G->bufferEnd : GDROM_BUFFER_SIZE;
	if (G->phase == GDROM_PHASE_DATA_OUT) {
		G->packet[2] = G->packet[2] <= 10 ? G->packet[2] : 10;
		G->bufferEnd = G->bufferEnd <= 10u - G->packet[2] ? G->bufferEnd : 10u - G->packet[2];
	}
	G->bufferStart = G->bufferStart <= G->bufferEnd ? G->bufferStart : G->bufferEnd;
	// the blocks waiting in it: no more than it holds (the one being read, what's left of it); else
	// they go, and with them the data (block is read only while the host takes one)
	G->blockFirst %= GDROM_BLOCKS;
	G->blockCount = G->blockCount <= GDROM_BLOCKS ? G->blockCount : GDROM_BLOCKS;
	uint64_t queued = 0;
	for (unsigned i = 0; i < G->blockCount; ++i) {
		queued += i || G->phase != GDROM_PHASE_DATA_IN ? G->blocks[(G->blockFirst + i) % GDROM_BLOCKS] : G->block;
	}
	if (queued > G->bufferEnd - G->bufferStart || (G->phase == GDROM_PHASE_DATA_IN && !G->blockCount)) {
		G->blockCount = 0;
		G->block = 0;
		G->bufferStart = G->bufferEnd = 0;
		G->phase = G->phase == GDROM_PHASE_DATA_IN ? GDROM_PHASE_COMMAND : G->phase;
	}
	// the earliest event: the earliest of them
	uint64_t next = GDROM_NEVER;
	for (unsigned i = 0; i < GDROM_EVENT_COUNT; ++i) {
		next = G->eventAt[i] < next ? G->eventAt[i] : next;
	}
	G->nextEvent = next;
}
