/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The GD-ROM drive (gdrom.h). The machine includes this file with
//   GDROM_INTRQ(G, asserted)  the drive's interrupt line (Holly's SB_ISTEXT bit 0)
// defined, calls gdromReset() at power-on and gdromRead()/gdromWrite() for H'005F7000-H'005F70FF (the
// offset from there; registers 8 bits wide on 4-byte steps, the data register 16).

enum {
	GDROM_BSY = 0x80, GDROM_DRDY = 0x40, GDROM_DF = 0x20, GDROM_DSC = 0x10, GDROM_DRQ = 0x08, GDROM_CHECK = 0x01,
	GDROM_ABRT = 0x04,
	GDROM_COD = 1, GDROM_IO = 2,
};
enum { GDROM_PHASE_COMMAND, GDROM_PHASE_PACKET, GDROM_PHASE_DATA_IN, GDROM_PHASE_DATA_OUT };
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
// SCSI's sense keys and additional codes, as the drive reports them
enum { GDROM_SENSE_NOT_READY = 2, GDROM_SENSE_ILLEGAL_REQUEST = 5 };
enum { GDROM_ASC_INVALID_COMMAND = 0x20, GDROM_ASC_NO_MEDIUM = 0x3A };

static void gdromInterrupt(struct GDROM* G) {
	G->intrq = true;
	GDROM_INTRQ(G, true);
}

// The command is done: the final status, CoD and IO set, and the interrupt. CHECK says the sense has
// an error in it.
static void gdromDone(struct GDROM* G) {
	G->phase = GDROM_PHASE_COMMAND;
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

// Data for the host: the byte count set, IO set and CoD clear, DRQ, and the interrupt; the host reads
// it from the data register. Nothing to send ends the command at once.
static void gdromSend(struct GDROM* G, const uint8_t* data, uint32_t length) {
	if (!length) {
		gdromDone(G);
		return;
	}
	memcpy(G->buffer, data, length);
	G->length = length;
	G->position = 0;
	G->after = GDROM_AFTER_STATUS;
	G->phase = GDROM_PHASE_DATA_IN;
	G->byteCount = (uint16_t) length;
	G->reason = GDROM_IO;
	G->status = GDROM_DRDY | GDROM_DSC | GDROM_DRQ;
	gdromInterrupt(G);
}

// Part of a block, from the packet's offset (byte 2) for its length (byte 4), as REQ_STAT, REQ_MODE,
// REQ_ERROR and REQ_SES ask.
static void gdromSendPart(struct GDROM* G, const uint8_t* block, uint32_t size) {
	uint32_t offset = G->packet[2], length = G->packet[4];
	if (offset > size) {
		offset = size;
	}
	if (length > size - offset) {
		length = size - offset;
	}
	gdromSend(G, block + offset, length);
}

// Data from the host: IO and CoD clear, DRQ, and the interrupt.
static void gdromReceive(struct GDROM* G, uint32_t length, uint8_t after) {
	if (!length) {
		gdromDone(G);
		return;
	}
	G->length = length;
	G->position = 0;
	G->after = after;
	G->phase = GDROM_PHASE_DATA_OUT;
	G->byteCount = (uint16_t) length;
	G->reason = 0;
	G->status = GDROM_DRDY | GDROM_DSC | GDROM_DRQ;
	gdromInterrupt(G);
}

static void gdromReset(struct GDROM* G) {
	memset(G, 0, offsetof(struct GDROM, buffer));
	G->status = GDROM_DRDY | GDROM_DSC;
	G->error = 1;
	G->sectorNumber = GDROM_UNIT_NODISC;
	G->byteCount = 0xEB14;  // ATAPI's signature
	// REQ_MODE's block: standby time 180 seconds, the read flags and retries, and the drive's names
	static const uint8_t mode[32] = { 0, 0, 0, 0, 0x00, 0xB4, 0x19, 0, 0, 0x08, 'S', 'E', ' ', ' ', ' ', ' ', ' ', ' ', 'R', 'e', 'v', ' ', '6', '.', '4', '3', '9', '9', '0', '4', '0', '8' };
	memcpy(G->mode, mode, sizeof(mode));
}

// ---- Sega's packet commands

static void gdromPacket(struct GDROM* G) {
	const uint8_t* p = G->packet;
	bool disc = (G->sectorNumber & 15) != GDROM_UNIT_NODISC && (G->sectorNumber & 15) != GDROM_UNIT_OPEN;
	G->status = GDROM_BSY;
	switch (p[0]) {
	case 0x00:  // TEST_UNIT
		gdromDone(G);
		return;
	case 0x10: {  // REQ_STAT: the unit's status, the disc's format, where the head is
		uint8_t stat[10] = { (uint8_t) (G->sectorNumber & 15), (uint8_t) (G->sectorNumber & 0xF0) };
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
	case 0x13: {  // REQ_ERROR: the sense, which it then clears
		uint8_t sense[10] = { 0xF0, 0, G->senseKey, 0, 0, 0, 0, 0, G->senseCode, G->senseQualifier };
		G->senseKey = G->senseCode = G->senseQualifier = 0;
		gdromSendPart(G, sense, sizeof(sense));
		return;
	}
	case 0x15: {  // REQ_SES: the unit's status, then the session's
		uint8_t session[6] = { (uint8_t) (G->sectorNumber & 15) };
		gdromSendPart(G, session, sizeof(session));
		return;
	}
	case 0x16:  // CD_OPEN
	case 0x70:  // with 0x71, the disc's check
		gdromDone(G);
		return;
	case 0x14:  // GET_TOC
	case 0x20:  // CD_PLAY
	case 0x21:  // CD_SEEK
	case 0x22:  // CD_SCAN
	case 0x30:  // CD_READ
	case 0x31:  // CD_READ2
	case 0x40:  // GET_SCD
	case 0x71:
		if (!disc) {
			gdromFail(G, GDROM_SENSE_NOT_READY, GDROM_ASC_NO_MEDIUM);
			return;
		}
		break;
	}
	gdromFail(G, GDROM_SENSE_ILLEGAL_REQUEST, GDROM_ASC_INVALID_COMMAND);
}

// ---- ATA commands

static void gdromCommand(struct GDROM* G, uint8_t command) {
	switch (command) {
	case 0x08:  // DEVICE RESET: the signature back, no interrupt
		G->phase = GDROM_PHASE_COMMAND;
		G->status = 0;
		G->error = 1;
		G->reason = 1;
		G->byteCount = 0xEB14;
		return;
	case 0x90:  // EXECUTE DEVICE DIAGNOSTIC: passed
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
	case 0xA1: {  // Sega's IDENTIFY: the maker, the model and the firmware's version, 80 bytes
		static const uint8_t identify[80] = {
			0x20, 0x20, 0x20, 0x00, [16] = 'S', 'E', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
			'C', 'D', '-', 'R', 'O', 'M', ' ', 'D', 'R', 'I', 'V', 'E', ' ', ' ', ' ', ' ', '6', '.', '4', '3' };
		G->error = 0;
		gdromSend(G, identify, sizeof(identify));
		return;
	}
	case 0xEF:  // SET FEATURES: feature 3 takes the transfer mode from the sector count
		G->error = 0;
		G->status = GDROM_DRDY;
		gdromInterrupt(G);
		return;
	}
	// anything else (ATA's IDENTIFY DEVICE among them, which an ATAPI device refuses) is aborted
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
			GDROM_INTRQ(G, false);
		}
		return G->status;
	case GDROM_DATA: {
		if (G->phase != GDROM_PHASE_DATA_IN) {
			return 0;
		}
		uint16_t v = (uint16_t) (G->buffer[G->position] | G->buffer[G->position + 1] << 8);
		G->position += 2;
		G->byteCount -= 2;
		if (G->position >= G->length) {
			gdromDone(G);
		}
		return v;
	}
	case GDROM_ERROR: return (G->error & 0x0F) | (uint8_t) (G->senseKey << 4);
	case GDROM_REASON: return G->reason;
	case GDROM_SECTOR: return G->sectorNumber;
	case GDROM_COUNT_LOW: return G->byteCount & 0xFF;
	case GDROM_COUNT_HIGH: return G->byteCount >> 8;
	case GDROM_SELECT: return G->driveSelect;
	}
	return 0;
}

static void gdromWrite(struct GDROM* G, uint32_t r, uint32_t v) {
	switch (r) {
	case GDROM_ALTSTATUS: G->control = (uint8_t) v; return;  // nIEN and SRST: docs/OPEN.md 13
	case GDROM_DATA:
		if (G->phase == GDROM_PHASE_PACKET) {
			G->packet[G->packetWords * 2] = (uint8_t) v;
			G->packet[G->packetWords * 2 + 1] = (uint8_t) (v >> 8);
			if (++G->packetWords == 6) {
				gdromPacket(G);
			}
		} else if (G->phase == GDROM_PHASE_DATA_OUT) {
			G->buffer[G->position] = (uint8_t) v;
			G->buffer[G->position + 1] = (uint8_t) (v >> 8);
			G->position += 2;
			if (G->position >= G->length) {
				if (G->after == GDROM_AFTER_SET_MODE) {
					memcpy(G->mode + G->packet[2], G->buffer, G->length);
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
		if (!(G->driveSelect & 0x10)) {  // a second drive isn't there
			gdromCommand(G, (uint8_t) v);
		}
		return;
	}
}
