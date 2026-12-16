/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The Maple bus's DMA and its devices (maple.h). The machine includes this file with
//   MAPLE_READ(M, a)       a 32-bit word of memory at the physical address a
//   MAPLE_WRITE(M, a, v)   and a write of one
// defined, and calls mapleDma() when Holly starts a Maple DMA.
//
// The DMA list in RAM (the system architecture manual, 5.1; KallistiOS's maple_queue.c builds one):
// for each transfer, a word with bit 31 set on the last, the port in bits 16-17, the pattern in bits
// 8-10 and the frame's length less 1 in words in bits 0-7; for the pattern 0, then the physical address
// its reply goes to and the frame. The other patterns are the word alone: 2 seizes the port's SDCKB
// line for the light gun (and must be the last), the transfers after it doing nothing until a 4 gives
// the line back; 3 resets the port's devices; 7 waits. A frame's first word, as it lies in RAM: the
// command or reply code in bits 0-7, the recipient's address in 8-15, the sender's in 16-23, the words
// after it in 24-31. An address has the port in bits 6-7, bit 5 for the device plugged into the port,
// bits 0-4 for the five it may have plugged into it (the sockets are units 1 and 2, bits 0 and 1), and
// none for the console; a device's reply has the bits of the units plugged into it set too. The bus
// carries a frame's words most significant byte first and the DMA lays them in RAM byte by byte, so the
// numbers in a frame are big endian in RAM (the function codes, a block's number), and the structures
// are laid as the devices send them: Sega's specifications draw them as the "host's memory image". A
// device that doesn't answer leaves H'FFFFFFFF as the reply.

// The bus moves a word in 16 microseconds (2 Mbps), 3200 of the CPU's clocks; a frame each way takes its
// words and one more for its start, end and check byte. docs/OPEN.md 18.
#define MAPLE_WORD_CLOCKS 3200u
#define MAPLE_CPU_HZ 200000000u

// Commands and replies
enum {
	MAPLE_DEVICE_INFO = 1,
	MAPLE_ALL_INFO = 2,
	MAPLE_RESET = 3,
	MAPLE_SHUTDOWN = 4,
	MAPLE_REPLY_DEVICE_INFO = 5,
	MAPLE_REPLY_ALL_INFO = 6,
	MAPLE_REPLY_OK = 7,
	MAPLE_REPLY_DATA = 8,
	MAPLE_GET_CONDITION = 9,
	MAPLE_GET_MEDIA_INFO = 0x0A,
	MAPLE_BLOCK_READ = 0x0B,
	MAPLE_BLOCK_WRITE = 0x0C,
	MAPLE_GET_LAST_ERROR = 0x0D,
	MAPLE_SET_CONDITION = 0x0E,
	MAPLE_REPLY_LCD_ERROR = 0xFA,      // -6
	MAPLE_REPLY_FILE_ERROR = 0xFB,     // -5
	MAPLE_REPLY_AGAIN = 0xFC,          // -4: transmit again
	MAPLE_REPLY_BAD_COMMAND = 0xFD,    // -3
	MAPLE_REPLY_BAD_FUNCTION = 0xFE,   // -2
};

// The functions, a bit each of the function word, as it lies in RAM
#define MAPLE_FUNCTION_CONTROLLER 0x01000000u  // FT0
#define MAPLE_FUNCTION_STORAGE 0x02000000u     // FT1
#define MAPLE_FUNCTION_LCD 0x04000000u         // FT2
#define MAPLE_FUNCTION_TIMER 0x08000000u       // FT3
#define MAPLE_FUNCTION_MICROPHONE 0x10000000u  // FT4
#define MAPLE_FUNCTION_KEYBOARD 0x40000000u    // FT6
#define MAPLE_FUNCTION_GUN 0x80000000u         // FT7
#define MAPLE_FUNCTION_VIBRATION 0x00010000u   // FT8
#define MAPLE_FUNCTION_POINTING 0x00020000u    // FT9

// The storage and LCD functions' error codes, as they lie in RAM (FE0-FE7 in the word's last byte)
enum {
	MAPLE_ERROR_PT = 1u << 24,
	MAPLE_ERROR_PHASE = 2u << 24,
	MAPLE_ERROR_BLOCK = 4u << 24,
	MAPLE_ERROR_LENGTH = 16u << 24,
};

// Bytes as they lie in RAM, to and from the words of a frame
static void maplePack(uint32_t* words, const uint8_t* bytes, unsigned count) {
	for (unsigned i = 0; i < count; i += 4) {
		words[i / 4] = bytes[i] | (uint32_t) bytes[i + 1] << 8 | (uint32_t) bytes[i + 2] << 16 | (uint32_t) bytes[i + 3] << 24;
	}
}

static void mapleUnpack(uint8_t* bytes, const uint32_t* words, unsigned count) {
	for (unsigned i = 0; i < count; ++i) {
		bytes[i] = (uint8_t) (words[i / 4] >> (i % 4 * 8));
	}
}

// ---- Who a device is

// A device's fixed status (112 bytes) and free status: its device ID (the functions, then a definition
// block for each, the highest function's first), the area it is sold for (H'FF everywhere, 1 North
// America) and the way its socket faces, its name and maker's line padded with spaces, its current in
// standby and at most in tenths of a milliampere (little endian), and its version line, which the
// extended status adds, padded to 80 bytes.
struct MapleIdentity {
	uint8_t id[16];
	uint8_t region, direction;
	const char* name;
	uint16_t standby, maximum;
	const char* version;
};

// Device Status, or Device All Status: the words after the first, and how many
static unsigned mapleStatus(const struct MapleIdentity* I, bool all, uint32_t* words) {
	static const char license[] = "Produced By or Under License From SEGA ENTERPRISES,LTD.";
	uint8_t info[192];
	memcpy(info, I->id, 16);
	info[16] = I->region;
	info[17] = I->direction;
	memset(info + 18, ' ', sizeof(info) - 18);
	memcpy(info + 18, I->name, strlen(I->name));
	memcpy(info + 48, license, sizeof(license) - 1);
	info[108] = (uint8_t) I->standby;
	info[109] = (uint8_t) (I->standby >> 8);
	info[110] = (uint8_t) I->maximum;
	info[111] = (uint8_t) (I->maximum >> 8);
	memcpy(info + 112, I->version, strlen(I->version));
	unsigned length = all ? 48 : 28;
	maplePack(words, info, length * 4);
	return length;
}

// The functions a device ID gives, as the function word lies in RAM
static uint32_t mapleFunctions(const struct MapleIdentity* I) {
	return I->id[0] | (uint32_t) I->id[1] << 8 | (uint32_t) I->id[2] << 16 | (uint32_t) I->id[3] << 24;
}

// The devices a port can have, from each one's hardware specification: its identity, its sockets,
// and the FT0 buttons and axes it sends (their bits are its function definition block; the others
// read as released and at rest). The standard controller's version line is DreamPicoPort's, as are the
// VMU's and the vibration pack's; the rest are the sheets' (docs/OPEN.md 18).
static const struct MapleKind {
	struct MapleIdentity identity;
	uint8_t sockets;
	uint16_t buttons;
	uint8_t axes;
} mapleKinds[MAPLE_DEVICES] = {
	[MAPLE_CONTROLLER] = {
		{ { 0, 0, 0, 0x01, 0x00, 0x0F, 0x06, 0xFE }, 0xFF, 0, "Dreamcast Controller", 430, 500,
		  "Version 1.010,1998/09/28,315-6211-AB   ,Analog Module : The 4th Edition.5/8  +DF" },
		2, 0x06FE, 0x0F },
	[MAPLE_ARCADE_STICK] = {
		{ { 0, 0, 0, 0x01, 0x00, 0x00, 0x07, 0xFF }, 0xFF, 0, "Arcade Stick", 300, 400, "Version 1.000,1998/05/25,315-6125-AC" },
		1, 0x07FF, 0 },
	[MAPLE_TWIN_STICK] = {
		{ { 0, 0, 0, 0x01, 0x00, 0x00, 0xFE, 0xFE }, 0xFF, 0, "Twin Stick", 220, 300,
		  "Version 1.000,1999/05/21,315-6211-AF ,Ra,La,Da,Ua,Rb,Lb,Db,Ub,A,B,X,Y,D,S key" },
		1, 0xFEFE, 0 },
	[MAPLE_RACING] = {
		{ { 0, 0, 0, 0x01, 0x00, 0x07, 0x00, 0xFE }, 0xFF, 0, "Racing Controller", 440, 550, "Version 1.000,1998/08/19,315-6125-AE ," },
		1, 0x00FE, 0x07 },
	[MAPLE_RACING_PEDALS] = {
		{ { 0, 0, 0, 0x01, 0x00, 0x37, 0x00, 0xFE }, 0xFF, 0, "Racing Controller", 440, 550, "Version 1.000,1998/08/19,315-6125-AE ," },
		1, 0x00FE, 0x37 },
	[MAPLE_FISHING] = {
		{ { 0, 0, 0, 0x01, 0x00, 0x3F, 0x06, 0xFE }, 0xFF, 0, "Dreamcast Fishing Controller", 600, 2400, "Version 1.003,1998/12/01,315-6125-AJ ," },
		0, 0x06FE, 0x3F },
	[MAPLE_GUN] = {
		{ { 0, 0, 0, 0x81, 0, 0, 0, 0, 0x00, 0x00, 0x00, 0xFE }, 0xFF, 1, "Dreamcast Gun", 220, 300,
		  "Version 1.000,1998/09/16,315-6125-AG ,U,D,L,R,S,A,B Key & Scanning Line" },
		1, 0x00FE, 0 },
	[MAPLE_MOUSE] = {
		{ { 0, 0, 0x02, 0, 0x00, 0x0E, 0x07, 0x00 }, 0xFF, 0, "Dreamcast Mouse", 400, 500,
		  "Version 1.000,2000/02/25,315-6211-AT ,3 Button & X-Y Ball & Z Wheel ,400dpi" },
		0, MAPLE_A | MAPLE_B | MAPLE_START, 0 },
	[MAPLE_KEYBOARD] = {
		{ { 0, 0, 0, 0x40, 0x02, 0x05, 0x00, 0x80 }, 0x01, 0, "Keyboard", 400, 400, "Version 1.010,1999/04/27,315-6211-AM ," },
		0, 0, 0 },
};

// The VMU: the timer, LCD and storage functions; the vibration pack; and the fishing controller's
// vibration, a unit inside it (unit 5, address bit 4) with the controller's own status
static const struct MapleIdentity mapleVmuIdentity = {
	{ 0, 0, 0, 0x0E, 0x7E, 0x7E, 0x3F, 0x40, 0x00, 0x05, 0x10, 0x00, 0x00, 0x0F, 0x41, 0x00 }, 0xFF, 0, "Visual Memory", 124, 130,
	"Version 1.005,1999/04/15,315-6208-03,SEGA Visual Memory System BIOS"
};
static const struct MapleIdentity maplePackIdentity = {
	{ 0, 0, 0x01, 0, 0x01, 0x01, 0, 0 }, 0xFF, 0, "Puru Puru Pack", 200, 1600,
	"Version 1.000,1998/11/10,315-6211-AH   ,Vibration Motor:1 , Fm:4 - 30Hz ,Pow:7"
};
static const struct MapleIdentity mapleFishingIdentity = {
	{ 0, 0, 0x01, 0, 0x02, 0x01, 0, 0 }, 0xFF, 0, "Dreamcast Fishing Controller", 600, 2400, "Version 1.003,1998/12/01,315-6125-AJ ,"
};
// The microphone, as Flycast's notes have it (its name, current and definition block)
static const struct MapleIdentity mapleMicrophoneIdentity = {
	{ 0, 0, 0, 0x10, 0, 0, 0, 0xF0 }, 0xFF, 0, "MicDevice for Dreameye", 300, 300, ""
};
#define MAPLE_FISHING_UNIT 0x10

// ---- The calendar: days since 1 January 1950 (a Sunday), by the civil calendar

static int64_t mapleDays(int64_t y, unsigned m, unsigned d) {
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
	int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468 + 7305;  // 7305 days 1950 to 1970
}

static void mapleDate(int64_t days, unsigned* y, unsigned* m, unsigned* d) {
	int64_t z = days - 7305 + 719468;
	int64_t era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
	*d = (unsigned) (doy - (153 * mp + 2) / 5 + 1);
	*m = (unsigned) (mp < 10 ? mp + 3 : mp - 9);
	*y = (unsigned) (yoe + era * 400 + (*m <= 2));
}

// ---- The VMU (Visual Memory hardware specification; FT1, FT2 and FT3)

// Its media: the last block (255), the partition, the system block, the FAT and its size in blocks, the
// file information and its size, the icon, the save area and its size, and the program area's
#define MAPLE_VMU_MEDIA { 255, 0, 0, 0, 255, 0, 254, 0, 1, 0, 253, 0, 13, 0, 0, 0, 200, 0, 31, 0, 0, 0, 128, 0 }

static uint8_t mapleBcd(unsigned v) {
	return (uint8_t) (v / 10 % 10 << 4 | v % 10);
}

// A VMU as it comes formatted, its date the time given (seconds since 1950): the system block (16
// bytes of H'55, the date in BCD at +H'30, the media at +H'40), the FAT (a little-endian word for each
// block: H'FFFC free, H'FFFA the end of a chain, else the next block) and the 13 blocks of file
// information, from 253 down to 241, empty; the rest of the flash empty.
static void mapleVmuFormat(struct MapleVmu* V, uint32_t seconds) {
	memset(V->flash, 0, sizeof(V->flash));
	uint8_t* system = V->flash + 255 * MAPLE_VMU_BLOCK;
	memset(system, 0x55, 16);
	unsigned y, m, d, days = seconds / 86400, time = seconds % 86400;
	mapleDate(days, &y, &m, &d);
	uint8_t date[8] = { mapleBcd(y / 100), mapleBcd(y), mapleBcd(m), mapleBcd(d), mapleBcd(time / 3600), mapleBcd(time / 60 % 60), (uint8_t) (days % 7), 0 };
	memcpy(system + 0x30, date, sizeof(date));
	static const uint8_t media[24] = MAPLE_VMU_MEDIA;
	memcpy(system + 0x40, media, sizeof(media));
	uint8_t* fat = V->flash + 254 * MAPLE_VMU_BLOCK;
	for (unsigned b = 0; b < 256; ++b) {
		unsigned next = b >= 254 || b == 241 ? 0xFFFA : b > 241 && b < 254 ? b - 1 : 0xFFFC;
		fat[2 * b] = (uint8_t) next;
		fat[2 * b + 1] = (uint8_t) (next >> 8);
	}
	V->changed = true;
}

// The VMU's clock as it starts: 1 January 1998, midnight
static void mapleVmuStart(struct MapleVmu* V, uint64_t now) {
	V->clock = (uint32_t) (mapleDays(1998, 1, 1) * 86400);
	V->clockSince = now;
}

// A reset: the screen blank, a write under way dropped
static void mapleVmuReset(struct MapleVmu* V) {
	memset(V->lcd, 0, sizeof(V->lcd));
	V->lcdChanged = true;
	V->writePhase = 0;
	V->lastError = 0;
}

// The storage function: blocks of 512 bytes, read in one access and written in 4 phases of 128 bytes
// (the function definition block's RA 1 and WA 4), each command's location word the partition (0), the
// phase and the block (big endian).
static uint32_t mapleStorage(struct MapleVmu* V, uint32_t command, const uint32_t* data, unsigned size, uint32_t* reply, unsigned* length) {
	static const uint8_t media[24] = MAPLE_VMU_MEDIA;
	uint8_t at[4] = { 0, 0, 0, 0 };
	if (size >= 2) {
		mapleUnpack(at, data + 1, 4);
	}
	unsigned phase = at[1], block = (unsigned) at[2] << 8 | at[3];
	uint32_t error = 0;
	if (command != MAPLE_BLOCK_WRITE && command != MAPLE_GET_LAST_ERROR) {
		V->writePhase = 0;  // a write broken off by another command: that block isn't written
	}
	switch (command) {
	case MAPLE_GET_MEDIA_INFO:
		if (size < 2 || at[0]) {
			error = size < 2 ? MAPLE_ERROR_LENGTH : MAPLE_ERROR_PT;
			break;
		}
		reply[1] = data[0];
		maplePack(reply + 2, media, sizeof(media));
		*length = 7;
		V->lastError = 0;
		return MAPLE_REPLY_DATA;
	case MAPLE_BLOCK_READ:
		if (size < 2 || at[0] || phase || block > 255) {
			error = size < 2 ? MAPLE_ERROR_LENGTH : at[0] ? MAPLE_ERROR_PT : phase ? MAPLE_ERROR_PHASE : MAPLE_ERROR_BLOCK;
			break;
		}
		reply[1] = data[0];
		reply[2] = data[1];
		maplePack(reply + 3, V->flash + block * MAPLE_VMU_BLOCK, MAPLE_VMU_BLOCK);
		*length = 2 + MAPLE_VMU_BLOCK / 4;
		V->lastError = 0;
		return MAPLE_REPLY_DATA;
	case MAPLE_BLOCK_WRITE:
		// phase 0 starts a block; the others follow on the same block, one by one
		if (size != 2 + 32 || at[0] || block > 255 || phase > 3 || (phase && (phase != V->writePhase || block != V->writeBlock))) {
			error = size != 2 + 32 ? MAPLE_ERROR_LENGTH : at[0] ? MAPLE_ERROR_PT : block > 255 ? MAPLE_ERROR_BLOCK : MAPLE_ERROR_PHASE;
			V->writePhase = 0;
			break;
		}
		mapleUnpack(V->written + phase * 128, data + 2, 128);
		V->writeBlock = (uint16_t) block;
		V->writePhase = (uint8_t) (phase + 1);
		if (phase == 3) {
			memcpy(V->flash + block * MAPLE_VMU_BLOCK, V->written, MAPLE_VMU_BLOCK);
			V->changed = true;
			V->writePhase = 0;
		}
		V->lastError = 0;
		return MAPLE_REPLY_OK;
	case MAPLE_GET_LAST_ERROR:
		error = V->lastError;
		V->lastError = 0;
		if (!error) {
			return MAPLE_REPLY_OK;
		}
		break;
	default: return MAPLE_REPLY_BAD_COMMAND;
	}
	V->lastError = error;
	reply[1] = error;
	*length = 1;
	return MAPLE_REPLY_FILE_ERROR;
}

// The LCD function: one plane of 48 by 32 dots (dX 47, dY 31), black and white, written in one access;
// no contrast to adjust (CT 0)
static uint32_t mapleLcd(struct MapleVmu* V, uint32_t command, const uint32_t* data, unsigned size, uint32_t* reply, unsigned* length) {
	static const uint8_t media[4] = { 47, 31, 0x10, 0 };
	uint8_t at[4] = { 0, 0, 0, 0 };
	if (size >= 2) {
		mapleUnpack(at, data + 1, 4);
	}
	uint32_t error = size < 2 ? MAPLE_ERROR_LENGTH : at[0] ? MAPLE_ERROR_PT : 0;
	switch (command) {
	case MAPLE_GET_MEDIA_INFO:
		if (error) {
			break;
		}
		reply[1] = data[0];
		maplePack(reply + 2, media, 4);
		*length = 2;
		return MAPLE_REPLY_DATA;
	case MAPLE_BLOCK_WRITE:
		if (!error) {
			error = at[1] ? MAPLE_ERROR_PHASE : at[2] || at[3] ? MAPLE_ERROR_BLOCK : size != 2 + MAPLE_VMU_LCD / 4 ? MAPLE_ERROR_LENGTH : 0;
		}
		if (error) {
			break;
		}
		mapleUnpack(V->lcd, data + 2, MAPLE_VMU_LCD);
		V->lcdChanged = true;
		return MAPLE_REPLY_OK;
	case MAPLE_SET_CONDITION:
		// the contrast: H'00 back to its first, H'FF read; there is none to raise or lower
		if (!error && at[1] != 0 && at[1] != 0xFF) {
			error = MAPLE_ERROR_BLOCK;
		}
		if (error) {
			break;
		}
		reply[1] = data[0];
		reply[2] = at[0];
		*length = 2;
		return MAPLE_REPLY_DATA;
	default: return MAPLE_REPLY_BAD_COMMAND;
	}
	reply[1] = error;
	*length = 1;
	return MAPLE_REPLY_LCD_ERROR;
}

// The VMU's clock now, its seconds since 1950
static uint32_t mapleVmuTime(struct MapleVmu* V, uint64_t now) {
	if (now < V->clockSince) {
		V->clockSince = now;
	}
	uint64_t seconds = (now - V->clockSince) / MAPLE_CPU_HZ;
	V->clock += (uint32_t) seconds;
	V->clockSince += seconds * MAPLE_CPU_HZ;
	return V->clock;
}

// The timer function: the date and time as 8 bytes (the year, little endian, the month, day, hour,
// minute and second, and a 0 where the day of the week would be: the VMU doesn't keep one), the VMU's
// own buttons (none of which can be pressed with it in a socket), and the alarm
static uint32_t mapleTimer(struct MapleVmu* V, uint32_t command, const uint32_t* data, unsigned size, uint32_t* reply, unsigned* length, uint64_t now) {
	switch (command) {
	case MAPLE_GET_CONDITION:
		reply[1] = data[0];
		reply[2] = 0xFF;
		*length = 2;
		return MAPLE_REPLY_DATA;
	case MAPLE_BLOCK_READ: {
		if (size < 2 || data[1]) {
			return MAPLE_REPLY_AGAIN;
		}
		uint32_t seconds = mapleVmuTime(V, now);
		unsigned y, m, d, time = seconds % 86400;
		mapleDate(seconds / 86400, &y, &m, &d);
		uint8_t date[8] = { (uint8_t) y, (uint8_t) (y >> 8), (uint8_t) m, (uint8_t) d, (uint8_t) (time / 3600), (uint8_t) (time / 60 % 60), (uint8_t) (time % 60), 0 };
		reply[1] = data[0];
		maplePack(reply + 2, date, 8);
		*length = 3;
		return MAPLE_REPLY_DATA;
	}
	case MAPLE_BLOCK_WRITE: {
		if (size < 4 || data[1]) {
			return MAPLE_REPLY_AGAIN;
		}
		uint8_t date[8];
		mapleUnpack(date, data + 2, 8);
		unsigned y = date[0] | (unsigned) date[1] << 8;
		if (y < 1950 || y > 2085 || date[2] < 1 || date[2] > 12 || date[3] < 1 || date[3] > 31 || date[4] > 23 || date[5] > 59 || date[6] > 59) {
			return MAPLE_REPLY_AGAIN;
		}
		V->clock = (uint32_t) (mapleDays(y, date[2], date[3]) * 86400 + date[4] * 3600u + date[5] * 60u + date[6]);
		V->clockSince = now;
		return MAPLE_REPLY_OK;
	}
	case MAPLE_SET_CONDITION:
		if (size < 2) {
			return MAPLE_REPLY_AGAIN;
		}
		mapleUnpack(V->alarm, data + 1, 4);
		return MAPLE_REPLY_OK;
	default: return MAPLE_REPLY_BAD_COMMAND;
	}
}

// ---- Vibration (FT8; the vibration pack's and the fishing controller's sheets)

// The sources a device has, and each one's information (Vset0, Vset1, Fm0, Fm1): Vset0 its number,
// place and axis; Vset1 whether its strength can be set (bit 7), whether it can run on (6), turn both
// ways (5) or take a waveform (4), and how its frequency is set (bits 0-3: 0 from Fm0 to Fm1, 1 fixed
// at Fm0, 15 not at all); a frequency F is (Fm + 1) / 2 Hz.
static const struct MapleMotors {
	uint8_t sources;
	uint8_t info[2][4];
} maplePackMotors = { 1, { { 0x10, 0xE0, 0x07, 0x3B } } },
  mapleFishingMotors = { 2, { { 0x10, 0xC0, 0x00, 0x0F }, { 0x24, 0x4F, 0x00, 0x00 } } };

// After power-on or a reset: stopped, each source to stop by itself after 5 seconds (AST H'13)
static void mapleVibrationReset(struct MapleVibration* V, const struct MapleMotors* T) {
	memset(V, 0, sizeof(*V));
	for (unsigned i = 0; i < T->sources; ++i) {
		V->source[i].stop = 0x13;
		V->stopSources |= (uint16_t) (2u << i);
	}
}

static uint32_t mapleVibrate(struct MapleVibration* V, const struct MapleMotors* T, bool fishing, uint32_t command, const uint32_t* data, unsigned size, uint32_t* reply, unsigned* length, uint64_t now) {
	uint8_t at[4] = { 0, 0, 0, 0 };
	if (size >= 2) {
		mapleUnpack(at, data + 1, 4);
	}
	switch (command) {
	case MAPLE_GET_MEDIA_INFO:
		// a source's information
		if (size < 2 || at[0] == 0 || at[0] > T->sources) {
			return MAPLE_REPLY_AGAIN;
		}
		reply[1] = data[0];
		maplePack(reply + 2, T->info[at[0] - 1], 4);
		*length = 2;
		return MAPLE_REPLY_DATA;
	case MAPLE_SET_CONDITION: {
		// a source's setting (one at a time: the definition block's SE is 1): CTRL its number and
		// whether it runs on, POW its strength forward and back with convergence and divergence, Freq
		// its frequency, Inc the cycles each step of the convergence takes. A strength of 0 stops it,
		// the rest unlooked at.
		if (size != 2 || at[0] >> 4 == 0 || at[0] >> 4 > T->sources) {
			return MAPLE_REPLY_AGAIN;
		}
		const uint8_t* info = T->info[(at[0] >> 4) - 1];
		bool runOn = at[0] & 1, converge = at[1] & 0x80, diverge = at[1] & 0x08, strength = at[1] & 0x77;
		if (strength) {
			if ((runOn && !(info[1] & 0x40)) || (converge && diverge) || ((converge || diverge) && (!(info[1] & 0x80) || !at[3] || at[3] > at[2]))) {
				return MAPLE_REPLY_AGAIN;
			}
			if ((info[1] & 0x0F) == 0 && (at[2] < info[2] || at[2] > info[3])) {
				return MAPLE_REPLY_AGAIN;
			}
		}
		struct MapleVibrationSource* S = &V->source[(at[0] >> 4) - 1];
		S->ctrl = at[0];
		S->pow = at[1];
		S->freq = at[2];
		S->inc = at[3];
		S->since = now;
		return MAPLE_REPLY_OK;
	}
	case MAPLE_GET_CONDITION:
		reply[1] = data[0];
		for (unsigned i = 0; i < T->sources; ++i) {
			const struct MapleVibrationSource* S = &V->source[i];
			reply[2 + i] = S->ctrl | (uint32_t) S->pow << 8 | (uint32_t) S->freq << 16 | (uint32_t) S->inc << 24;
		}
		*length = 1 + T->sources;
		return MAPLE_REPLY_DATA;
	case MAPLE_BLOCK_WRITE:
	case MAPLE_BLOCK_READ: {
		// the auto-stop times (VN 0): the sources' bits (ASR, bit n for source n, big endian), then a
		// time for each; another VN would be a waveform, which neither device takes
		if (size < 2 || at[0]) {
			return fishing ? MAPLE_REPLY_AGAIN : MAPLE_REPLY_BAD_COMMAND;
		}
		if (command == MAPLE_BLOCK_READ) {
			uint8_t times[4] = { (uint8_t) (V->stopSources >> 8), (uint8_t) V->stopSources, V->source[0].stop, T->sources > 1 ? V->source[1].stop : 0 };
			reply[1] = data[0];
			reply[2] = data[1];
			maplePack(reply + 3, times, 4);
			*length = 3;
			return MAPLE_REPLY_DATA;
		}
		if (size < 3) {
			return MAPLE_REPLY_AGAIN;
		}
		uint8_t times[4];
		mapleUnpack(times, data + 2, 4);
		uint16_t sources = (uint16_t) (times[0] << 8 | times[1]);
		for (unsigned i = 0; i < T->sources; ++i) {
			if (sources >> (i + 1) & 1) {
				V->source[i].stop = times[2 + i];
			}
		}
		V->stopSources = sources;
		return MAPLE_REPLY_OK;
	}
	default: return MAPLE_REPLY_BAD_COMMAND;
	}
}

// How strongly a source shakes at the CPU's clock now, 0 to 7: its strength (forward, or back when it
// has none forward), for one cycle or on until its auto-stop time; converging it loses a step every Inc
// cycles until it stops at 0, diverging it gains one until 7, and running on it starts over.
static unsigned mapleShake(const struct MapleVibrationSource* S, const uint8_t info[4], uint64_t now) {
	unsigned strength = S->pow >> 4 & 7 ? S->pow >> 4 & 7 : S->pow & 7;
	if (!strength) {
		return 0;
	}
	if (!(info[1] & 0x80)) {
		strength = 7;  // a source whose strength is fixed
	}
	unsigned va = info[1] & 0x0F, fm = va == 0 ? S->freq : va == 1 ? info[2] : 15;
	uint64_t elapsed = now > S->since ? now - S->since : 0, cycle = (uint64_t) MAPLE_CPU_HZ * 2 / (fm + 1);
	bool runOn = S->ctrl & 1;
	if (runOn && elapsed >= (uint64_t) (S->stop + 1) * (MAPLE_CPU_HZ / 4)) {
		return 0;
	}
	uint64_t cycles = elapsed / cycle;
	if (S->pow & 0x88) {
		bool converge = S->pow & 0x80;
		uint64_t steps = converge ? strength : 8 - strength, step = cycles / (S->inc ? S->inc : 1);
		if (runOn) {
			step %= steps;
		} else if (step >= steps) {
			return 0;
		}
		return converge ? strength - (unsigned) step : strength + (unsigned) step;
	}
	return runOn || cycles == 0 ? strength : 0;
}

static unsigned mapleVibrationLevel(const struct MapleVibration* V, const struct MapleMotors* T, uint64_t now) {
	unsigned level = 0;
	for (unsigned i = 0; i < T->sources; ++i) {
		unsigned shake = mapleShake(&V->source[i], T->info[i], now);
		level = shake > level ? shake : level;
	}
	return level;
}

// ---- The devices in a port

// The units plugged into a port's device, as its address's bits 0-4
static unsigned mapleUnits(const struct MaplePort* P) {
	unsigned units = P->device == MAPLE_FISHING ? MAPLE_FISHING_UNIT : 0;
	for (unsigned i = 0; i < mapleKinds[P->device].sockets && i < MAPLE_SOCKETS; ++i) {
		units |= P->socket[i].device != MAPLE_EMPTY ? 1u << i : 0;
	}
	return units;
}

// A device's state after power-on, a reset or the bus's reset: what it was told forgotten, its input
// left as it is
static void mapleResetDevice(struct MaplePort* P) {
	P->moveX = P->moveY = P->moveZ = 0;
	P->leds = 0;
	mapleVibrationReset(&P->vibration, &mapleFishingMotors);
}

static void mapleResetSocket(struct MapleSocket* K) {
	mapleVibrationReset(&K->vibration, &maplePackMotors);
	mapleVmuReset(&K->vmu);
	K->microphone = (struct MapleMicrophone) { .gain = 0x0F };
}

// ---- The microphone: its one command (H'0F, the function then a subcommand, its parameter and two
// more bytes, from Flycast's notes): 1 the samples taken since the last (the status, gain, 0 and their
// count, at most 240, then 16-bit samples), 2 its basic control (bit 7 sampling, bits 2-3 the rate: 1
// for 8 kHz), 3 the gain; 4 and 5 taken. There's no sound to hear: its samples are silence.

enum { MAPLE_MICROPHONE_COMMAND = 0x0F, MAPLE_MICROPHONE_MOST = 240 };

static uint32_t mapleMicrophone(struct MapleMicrophone* C, const uint32_t* data, unsigned size, uint32_t* reply, unsigned* length, uint64_t now) {
	if (size < 2) {
		return MAPLE_REPLY_AGAIN;
	}
	uint8_t sub = (uint8_t) data[1], parameter = (uint8_t) (data[1] >> 8);
	switch (sub) {
	case 1: {
		C->gain = parameter;
		unsigned count = 0;
		if (C->sampling && now > C->sampled) {
			uint64_t rate = C->slow ? 8000 : 11025;
			uint64_t due = (now - C->sampled) * rate / MAPLE_CPU_HZ;
			count = due > MAPLE_MICROPHONE_MOST ? MAPLE_MICROPHONE_MOST : (unsigned) due;
			C->sampled = due > MAPLE_MICROPHONE_MOST ? now : C->sampled + due * MAPLE_CPU_HZ / rate;
		}
		reply[1] = MAPLE_FUNCTION_MICROPHONE;
		reply[2] = (uint32_t) ((C->sampling << 2) | C->slow) | (uint32_t) C->gain << 8 | (uint32_t) count << 24;
		unsigned words = (count + 1) / 2;
		memset(reply + 3, 0, words * 4);
		*length = 2 + words;
		return MAPLE_REPLY_DATA;
	}
	case 2:
		C->slow = ((parameter >> 2) & 3) == 1;
		if ((parameter >> 7) != C->sampling) {
			C->sampling = parameter >> 7;
			C->sampled = now;
		}
		return MAPLE_REPLY_OK;
	case 3: C->gain = parameter; return MAPLE_REPLY_OK;
	case 4:
	case 5: return MAPLE_REPLY_OK;
	default: return MAPLE_REPLY_BAD_FUNCTION;
	}
}

static void mapleResetPort(struct MaplePort* P) {
	mapleResetDevice(P);
	for (unsigned i = 0; i < MAPLE_SOCKETS; ++i) {
		mapleResetSocket(&P->socket[i]);
	}
}

// The console's reset: the gun's line free, every device reset
static void mapleReset(struct Maple* M) {
	M->seized = 0;
	for (unsigned p = 0; p < MAPLE_PORTS; ++p) {
		mapleResetPort(&M->port[p]);
	}
}

// The fishing controller's stick as its directions: one comes on past H'30 (or H'D0 the other way) and
// goes off back past H'40 (or H'C0)
static uint16_t mapleMargin(uint16_t on, uint8_t v, uint16_t low, uint16_t high) {
	on = v < 0x30 ? on | low : v > 0x40 ? on & ~low : on;
	on = v > 0xD0 ? on | high : v < 0xC0 ? on & ~high : on;
	return on;
}

// FT0's read format: the buttons (a 0 for each pressed) and the axes. The racing controller's wheel
// is its pad's left and right too (past H'40 and H'BE), as the fishing controller's stick is its pad.
static void mapleControllerData(struct MaplePort* P, const struct MapleKind* K, uint8_t out[8]) {
	uint16_t pressed = P->buttons;
	uint8_t axis[MAPLE_AXES];
	for (unsigned i = 0; i < MAPLE_AXES; ++i) {
		axis[i] = K->axes >> i & 1 ? P->axis[i] : i < 2 ? 0 : 0x80;
	}
	if (P->device == MAPLE_RACING || P->device == MAPLE_RACING_PEDALS) {
		pressed &= (uint16_t) ~(MAPLE_LEFT | MAPLE_RIGHT);
		pressed |= (axis[MAPLE_A3] < 0x40 ? MAPLE_LEFT : 0) | (axis[MAPLE_A3] > 0xBE ? MAPLE_RIGHT : 0);
	} else if (P->device == MAPLE_FISHING) {
		P->directions = mapleMargin(P->directions, axis[MAPLE_A3], MAPLE_LEFT, MAPLE_RIGHT);
		P->directions = mapleMargin(P->directions, axis[MAPLE_A4], MAPLE_UP, MAPLE_DOWN);
		pressed = (uint16_t) ((pressed & ~(MAPLE_UP | MAPLE_DOWN | MAPLE_LEFT | MAPLE_RIGHT)) | P->directions);
	}
	pressed &= K->buttons;
	out[0] = (uint8_t) ~pressed;
	out[1] = (uint8_t) (~pressed >> 8);
	memcpy(out + 2, axis, sizeof(axis));
}

// The mouse's (FT9's mouse category): its buttons, no options, which axes ran over, and its movement
// since the last read on each axis (x right, y down, z the wheel toward the player), 10 bits each about
// H'200, little endian; the five axes it hasn't at H'200
static void mapleMouseData(struct MaplePort* P, uint8_t out[20]) {
	uint16_t pressed = P->buttons & (MAPLE_A | MAPLE_B | MAPLE_START);
	memset(out, 0, 20);
	out[0] = (uint8_t) ~pressed;
	int32_t move[3] = { P->moveX, P->moveY, P->moveZ };
	for (unsigned i = 0; i < 8; ++i) {
		int32_t v = 0x200 + (i < 3 ? move[i] : 0);
		if (v < 0 || v > 0x3FF) {
			out[2] |= (uint8_t) (1u << i);
			v = v < 0 ? 0 : 0x3FF;
		}
		out[4 + 2 * i] = (uint8_t) v;
		out[5 + 2 * i] = (uint8_t) (v >> 8);
	}
	P->moveX = P->moveY = P->moveZ = 0;
}

// The keyboard's (FT6): its shift keys, its lamps, and the first 6 keys down in the order they went
// down; seven or more give the rollover error (H'01) in all 6
static void mapleKeyboardData(const struct MaplePort* P, uint8_t out[8]) {
	out[0] = P->shift;
	out[1] = P->leds;
	memset(out + 2, P->keyCount > 6 ? 1 : 0, 6);
	if (P->keyCount <= 6) {
		memcpy(out + 2, P->keys, P->keyCount);
	}
}

// The keys down now (FT6's codes, H'04-H'65; the shift keys go in shift), in any order: those down
// already keep their places and the new ones follow
static void mapleSetKeys(struct MaplePort* P, uint8_t shift, const uint8_t* keys, unsigned count) {
	uint8_t held[MAPLE_KEYS_HELD];
	unsigned n = 0;
	for (unsigned i = 0; i < P->keyCount; ++i) {
		if (memchr(keys, P->keys[i], count)) {
			held[n++] = P->keys[i];
		}
	}
	for (unsigned i = 0; i < count && n < MAPLE_KEYS_HELD; ++i) {
		if (keys[i] >= 4 && keys[i] < 0xE0 && !memchr(held, keys[i], n)) {
			held[n++] = keys[i];
		}
	}
	memcpy(P->keys, held, n);
	P->keyCount = (uint8_t) n;
	P->shift = shift;
}

// The port's device's answer to a command for one of its functions
static uint32_t mapleMain(struct MaplePort* P, const struct MapleKind* K, uint32_t command, const uint32_t* data, unsigned size, uint32_t* reply, unsigned* length) {
	uint32_t function = data[0];
	uint8_t out[20];
	unsigned bytes = 0;
	if (command == MAPLE_GET_CONDITION && function == MAPLE_FUNCTION_CONTROLLER) {
		mapleControllerData(P, K, out);
		bytes = 8;
	} else if (command == MAPLE_GET_CONDITION && function == MAPLE_FUNCTION_POINTING) {
		mapleMouseData(P, out);
		bytes = 20;
	} else if (command == MAPLE_GET_CONDITION && function == MAPLE_FUNCTION_KEYBOARD) {
		mapleKeyboardData(P, out);
		bytes = 8;
	} else if (command == MAPLE_SET_CONDITION && function == MAPLE_FUNCTION_KEYBOARD) {
		// the lamps: the first byte
		if (size < 2) {
			return MAPLE_REPLY_AGAIN;
		}
		P->leds = (uint8_t) data[1];
		return MAPLE_REPLY_OK;
	} else {
		return MAPLE_REPLY_BAD_COMMAND;  // the gun's FT7 takes none: it works through the seized line
	}
	reply[1] = function;
	maplePack(reply + 2, out, bytes);
	*length = 1 + bytes / 4;
	return MAPLE_REPLY_DATA;
}

// A device's reply to a frame sent to it on port, into reply (its words as they go into RAM, the first
// word included); how many words, or 0 for none.
static unsigned mapleAnswer(struct Maple* M, unsigned port, const uint32_t* frame, unsigned words, uint32_t* reply, uint64_t now) {
	struct MaplePort* P = &M->port[port];
#ifdef MAPLE_EXTERNAL
	// a device the machine has in the port's place (the NAOMI's MIE)
	unsigned external;
	if (MAPLE_EXTERNAL(M, port, frame, words, reply, &external)) {
		return external;
	}
#endif
	if (P->device == MAPLE_NONE || P->device >= MAPLE_DEVICES) {
		return 0;
	}
	const struct MapleKind* K = &mapleKinds[P->device];
	uint32_t command = frame[0] & 0xFF, to = (frame[0] >> 8) & 0x3F, from = (frame[0] >> 16) & 0xFF;
	unsigned size = frame[0] >> 24;
	size = size < words ? size : words - 1;  // the frame's own count, but no more than was sent
	const uint32_t* data = frame + 1;

	// who it is for: the device, a socket's, or the fishing controller's vibration
	const struct MapleIdentity* identity;
	struct MapleSocket* socket = NULL;
	uint32_t self;
	if (to & 0x20) {
		identity = &K->identity;
		self = port << 6 | 0x20 | mapleUnits(P);
	} else if ((to == 1 || to == 2) && to - 1 < K->sockets && P->socket[to - 1].device != MAPLE_EMPTY) {
		socket = &P->socket[to - 1];
		identity = socket->device == MAPLE_VMU ? &mapleVmuIdentity
		         : socket->device == MAPLE_MICROPHONE ? &mapleMicrophoneIdentity : &maplePackIdentity;
		self = port << 6 | to;
	} else if (to == MAPLE_FISHING_UNIT && P->device == MAPLE_FISHING) {
		identity = &mapleFishingIdentity;
		self = port << 6 | to;
	} else {
		return 0;
	}

	unsigned length = 0;
	uint32_t code;
	if (command == MAPLE_DEVICE_INFO || command == MAPLE_ALL_INFO) {
		length = mapleStatus(identity, command == MAPLE_ALL_INFO, reply + 1);
		code = command == MAPLE_DEVICE_INFO ? MAPLE_REPLY_DEVICE_INFO : MAPLE_REPLY_ALL_INFO;
	} else if (command == MAPLE_RESET || command == MAPLE_SHUTDOWN) {
		if (command == MAPLE_RESET && socket) {
			mapleResetSocket(socket);
		} else if (command == MAPLE_RESET) {
			mapleResetDevice(P);
		}
		code = MAPLE_REPLY_OK;
	} else if (socket && socket->device == MAPLE_MICROPHONE) {
		code = command != MAPLE_MICROPHONE_COMMAND ? MAPLE_REPLY_BAD_COMMAND
		     : size < 1 || data[0] != MAPLE_FUNCTION_MICROPHONE ? MAPLE_REPLY_BAD_FUNCTION
		     : mapleMicrophone(&socket->microphone, data, size, reply, &length, now);
	} else if (command < MAPLE_GET_CONDITION || command > MAPLE_SET_CONDITION) {
		code = MAPLE_REPLY_BAD_COMMAND;
	} else if (size < 1 || !data[0] || (data[0] & (data[0] - 1)) || !(data[0] & mapleFunctions(identity))) {
		code = MAPLE_REPLY_BAD_FUNCTION;  // one function, and one the device has
	} else if (socket && socket->device == MAPLE_VMU) {
		struct MapleVmu* V = &socket->vmu;
		code = data[0] == MAPLE_FUNCTION_STORAGE ? mapleStorage(V, command, data, size, reply, &length)
		     : data[0] == MAPLE_FUNCTION_LCD ? mapleLcd(V, command, data, size, reply, &length)
		     : mapleTimer(V, command, data, size, reply, &length, now);
	} else if (socket) {
		code = mapleVibrate(&socket->vibration, &maplePackMotors, false, command, data, size, reply, &length, now);
	} else if (to == MAPLE_FISHING_UNIT) {
		code = mapleVibrate(&P->vibration, &mapleFishingMotors, true, command, data, size, reply, &length, now);
	} else {
		code = mapleMain(P, K, command, data, size, reply, &length);
	}
	reply[0] = code | from << 8 | self << 16 | length << 24;
	return length + 1;
}

// How strongly the port's vibration shakes at the CPU's clock now, 0 to 7: the strongest of its packs'
// and the fishing controller's own
static unsigned mapleShaking(const struct MaplePort* P, uint64_t now) {
	if (P->device == MAPLE_NONE || P->device >= MAPLE_DEVICES) {
		return 0;
	}
	unsigned level = P->device == MAPLE_FISHING ? mapleVibrationLevel(&P->vibration, &mapleFishingMotors, now) : 0;
	for (unsigned i = 0; i < mapleKinds[P->device].sockets && i < MAPLE_SOCKETS; ++i) {
		if (P->socket[i].device == MAPLE_VIBRATION) {
			unsigned shake = mapleVibrationLevel(&P->socket[i].vibration, &maplePackMotors, now);
			level = shake > level ? shake : level;
		}
	}
	return level;
}

// Runs the DMA list at a, at the CPU's clock now: every frame sent, every reply (or H'FFFFFFFF)
// written. How many of the CPU's clocks the bus is busy for; a device that doesn't answer costs timeout
// clocks more.
static uint64_t mapleDma(struct Maple* M, uint32_t a, uint64_t timeout, uint64_t now) {
	uint64_t clocks = 0;
	for (unsigned transfers = 0; transfers < 256; ++transfers) {
		uint32_t control = MAPLE_READ(M, a);
		bool last = control & 0x80000000;
		unsigned port = (control >> 16) & 3, words = (control & 0xFF) + 1, pattern = (control >> 8) & 7;
		if (pattern) {
			// the light gun's line seized or given back, the port's devices reset, or a wait
			if (pattern == 4) {
				M->seized = 0;
			} else if (!M->seized && pattern == 2) {
				M->seized = (uint8_t) (port + 1);
			} else if (!M->seized && pattern == 3) {
#ifdef MAPLE_EXTERNAL_RESET
				MAPLE_EXTERNAL_RESET(M, port);
#endif
				mapleResetPort(&M->port[port]);
			}
			clocks += MAPLE_WORD_CLOCKS;
			if (last) {
				break;
			}
			a += 4;
			continue;
		}
		if (M->seized) {
			// nothing is sent while the gun has the line
			if (last) {
				break;
			}
			a += 8 + 4 * words;
			continue;
		}
		uint32_t to = MAPLE_READ(M, a + 4), frame[256], reply[257];
		for (unsigned i = 0; i < words; ++i) {
			frame[i] = MAPLE_READ(M, a + 8 + 4 * i);
		}
		clocks += (uint64_t) (words + 1) * MAPLE_WORD_CLOCKS;
		unsigned replied = mapleAnswer(M, port, frame, words, reply, now + clocks);
		if (replied) {
			for (unsigned i = 0; i < replied; ++i) {
				MAPLE_WRITE(M, to + 4 * i, reply[i]);
			}
			clocks += (uint64_t) (replied + 1) * MAPLE_WORD_CLOCKS;
		} else {
			MAPLE_WRITE(M, to, 0xFFFFFFFF);
			clocks += timeout;
		}
		if (last) {
			break;
		}
		a += 8 + 4 * words;
	}
	return clocks;
}
