/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// mapletest: the Maple DMA and the devices' replies, with DMA lists built the way KallistiOS's
// maple_queue.c builds them and the replies read the way its drivers read them; the devices' data
// against Sega's specifications (src/maple/maple.h names them).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "maple/maple.h"

static uint8_t ram[0x10000];
#define MAPLE_READ(M, a) ram32((a) & 0xFFFF)
#define MAPLE_WRITE(M, a, v) setRam32((a) & 0xFFFF, v)

static uint32_t ram32(uint32_t a) {
	uint32_t v;
	memcpy(&v, ram + a, 4);
	return v;
}

static void setRam32(uint32_t a, uint32_t v) {
	memcpy(ram + a, &v, 4);
}

#include "maple/maple.inc"

static int checks, failures;

static void check(int line, const char* what, uint64_t got, uint64_t want) {
	++checks;
	if (got != want) {
		++failures;
		printf("line %d: %s: %llX, should be %llX\n", line, what, (unsigned long long) got, (unsigned long long) want);
	}
}
#define CHECK(what, got, want) check(__LINE__, what, got, want)

// KallistiOS's maple_addr(): the port in bits 6-7, 0x20 for the device itself, a bit for each unit in it
static uint32_t address(unsigned port, unsigned unit) {
	return port << 6 | (unit ? 1u << (unit - 1) : 0x20);
}

// A transfer as maple_queue_flush() writes it: the length and port, the reply's address, the frame's
// first word (command, to, from, length), its parameters. Returns where the next goes.
static uint32_t transfer(uint32_t at, unsigned port, unsigned unit, uint32_t command, const uint32_t* params, unsigned n, uint32_t reply) {
	setRam32(at, n | port << 16);
	setRam32(at + 4, reply);
	setRam32(at + 8, command | address(port, unit) << 8 | (port << 6) << 16 | n << 24);
	for (unsigned i = 0; i < n; ++i) {
		setRam32(at + 12 + 4 * i, params[i]);
	}
	return at + 12 + 4 * n;
}

static void testController(void) {
	static struct Maple M;
	memset(&M, 0, sizeof(M));
	M.port[0].device = MAPLE_CONTROLLER;
	M.port[0].buttons = MAPLE_A | MAPLE_START;
	memcpy(M.port[0].axis, (const uint8_t[]) { 0x40, 0, 0x80, 0xFF, 0x80, 0x80 }, 6);
	memset(ram, 0, sizeof(ram));
	uint32_t function = MAPLE_FUNCTION_CONTROLLER;
	uint32_t at = transfer(0x100, 0, 0, MAPLE_DEVICE_INFO, NULL, 0, 0x1000);
	at = transfer(at, 0, 0, MAPLE_GET_CONDITION, &function, 1, 0x1400);
	at = transfer(at, 1, 0, MAPLE_DEVICE_INFO, NULL, 0, 0x1800);
	at = transfer(at, 0, 1, MAPLE_DEVICE_INFO, NULL, 0, 0x1C00);
	uint32_t other = 0x02000000;  // the memory card's function
	at = transfer(at, 0, 0, MAPLE_GET_CONDITION, &other, 1, 0x2000);
	uint32_t lastAt = at;
	at = transfer(at, 0, 0, 0x55, NULL, 0, 0x2400);
	setRam32(lastAt, ram32(lastAt) | 0x80000000);
	transfer(at, 0, 0, MAPLE_DEVICE_INFO, NULL, 0, 0x2800);  // past the last: not sent
	setRam32(0x2800, 0x12345678);
	uint64_t clocks = mapleDma(&M, 0x100, 200000, 0);

	// the device information: maple_devinfo_t as KallistiOS reads it
	CHECK("device info: the reply's code", ram[0x1000], MAPLE_REPLY_DEVICE_INFO);
	CHECK("device info: to the console's port A", ram[0x1001], 0x00);
	CHECK("device info: from the controller", ram[0x1002], 0x20);
	CHECK("device info: 28 words", ram[0x1003], 28);
	CHECK("functions: the controller (MAPLE_FUNC_CONTROLLER)", ram32(0x1004), 0x01000000);
	CHECK("its function data: B, A, Start, the pad, Y, X, triggers, stick", ram32(0x1008), 0xFE060F00);
	CHECK("area code", ram[0x1014], 0xFF);
	CHECK("connector direction", ram[0x1015], 0);
	CHECK("its name's start", memcmp(ram + 0x1016, "Dreamcast Controller          ", 30), 0);
	CHECK("its maker's line, padded", memcmp(ram + 0x1034, "Produced By or Under License From SEGA ENTERPRISES,LTD.     ", 60), 0);
	CHECK("standby current, 43.0 mA", ram[0x1070] | ram[0x1071] << 8, 430);
	CHECK("maximum current, 50.0 mA", ram[0x1072] | ram[0x1073] << 8, 500);

	// the condition: cont_cond_t, buttons active low
	CHECK("condition: the reply's code", ram[0x1400], MAPLE_REPLY_DATA);
	CHECK("condition: 3 words", ram[0x1403], 3);
	CHECK("condition: the function", ram32(0x1404), MAPLE_FUNCTION_CONTROLLER);
	CHECK("buttons: A and Start pressed, a 0 each", ram[0x1408] | ram[0x1409] << 8, 0xFFFF & ~(MAPLE_A | MAPLE_START));
	CHECK("the right trigger", ram[0x140A], 0x40);
	CHECK("the left trigger", ram[0x140B], 0);
	CHECK("the stick's x", ram[0x140C], 0x80);
	CHECK("the stick's y", ram[0x140D], 0xFF);

	CHECK("port B, nothing there: H'FFFFFFFF", ram32(0x1800), 0xFFFFFFFF);
	CHECK("a unit in the controller, none: H'FFFFFFFF", ram32(0x1C00), 0xFFFFFFFF);
	CHECK("another function: function unsupported (-2)", ram[0x2000], 0xFE);
	CHECK("an unknown command (-3)", ram[0x2400], 0xFD);
	CHECK("nothing past the last", ram32(0x2800), 0x12345678);

	// the bus's time: each frame's words and one more, each way; the absent two cost the timeout
	uint64_t words = (1 + 1) + (28 + 2) + (2 + 1) + (3 + 2) + (1 + 1) + (1 + 1) + (2 + 1) + (0 + 2) + (1 + 1) + (0 + 2);
	CHECK("the bus's time", clocks, words * MAPLE_WORD_CLOCKS + 2 * 200000);
}

// ---- One command at a time

// A list of one transfer: the command to the port's device (unit 0) or a unit in it, its parameters;
// the reply at H'8000, its bytes as they lie in RAM. The list's time is returned through clocks.
static uint64_t lastClocks;
static const uint8_t* send(struct Maple* M, unsigned port, unsigned unit, uint32_t command, const uint32_t* params, unsigned n, uint64_t now) {
	memset(ram + 0x8000, 0xEE, 0x400);
	uint32_t at = transfer(0x100, port, unit, command, params, n, 0x8000);
	(void) at;
	setRam32(0x100, ram32(0x100) | 0x80000000);
	lastClocks = mapleDma(M, 0x100, 200000, now);
	return ram + 0x8000;
}

static uint32_t word(const uint8_t* r, unsigned i) {
	return r[4 * i] | (uint32_t) r[4 * i + 1] << 8 | (uint32_t) r[4 * i + 2] << 16 | (uint32_t) r[4 * i + 3] << 24;
}

// A location word as it lies in RAM: the partition, the phase, the block (big endian)
static uint32_t where(unsigned pt, unsigned phase, unsigned block) {
	return pt | phase << 8 | (block >> 8 & 0xFF) << 16 | (block & 0xFF) << 24;
}

// Each device's identity: its functions and definition blocks as its sheet gives them, its status's
// sizes, and the units it says it has
static void testIdentities(void) {
	static struct Maple M;
	static const struct {
		unsigned device;
		uint32_t functions, fd1, fd2;
		const char* name;
		unsigned region, direction, standby, maximum;
	} devices[] = {
		{ MAPLE_CONTROLLER, 0x01000000, 0xFE060F00, 0, "Dreamcast Controller", 0xFF, 0, 430, 500 },
		{ MAPLE_ARCADE_STICK, 0x01000000, 0xFF070000, 0, "Arcade Stick", 0xFF, 0, 300, 400 },
		{ MAPLE_TWIN_STICK, 0x01000000, 0xFEFE0000, 0, "Twin Stick", 0xFF, 0, 220, 300 },
		{ MAPLE_RACING, 0x01000000, 0xFE000700, 0, "Racing Controller", 0xFF, 0, 440, 550 },
		{ MAPLE_RACING_PEDALS, 0x01000000, 0xFE003700, 0, "Racing Controller", 0xFF, 0, 440, 550 },
		{ MAPLE_FISHING, 0x01000000, 0xFE063F00, 0, "Dreamcast Fishing Controller", 0xFF, 0, 600, 2400 },
		{ MAPLE_GUN, 0x81000000, 0, 0xFE000000, "Dreamcast Gun", 0xFF, 1, 220, 300 },
		{ MAPLE_MOUSE, 0x00020000, 0x00070E00, 0, "Dreamcast Mouse", 0xFF, 0, 400, 500 },
		{ MAPLE_KEYBOARD, 0x40000000, 0x80000502, 0, "Keyboard", 0x01, 0, 400, 400 },
	};
	for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); ++i) {
		memset(&M, 0, sizeof(M));
		M.port[2].device = (uint8_t) devices[i].device;
		const uint8_t* r = send(&M, 2, 0, MAPLE_DEVICE_INFO, NULL, 0, 0);
		CHECK("device status", r[0], MAPLE_REPLY_DEVICE_INFO);
		CHECK("to the console's port C", r[1], 0x80);
		CHECK("from port C's device, its units (the fishing controller's vibration)", r[2], devices[i].device == MAPLE_FISHING ? 0xB0 : 0xA0);
		CHECK("28 words", r[3], 28);
		CHECK("its functions", word(r, 1), devices[i].functions);
		CHECK("its first definition block", word(r, 2), devices[i].fd1);
		CHECK("its second", word(r, 3), devices[i].fd2);
		CHECK("its third", word(r, 4), 0);
		CHECK("its area", r[20], devices[i].region);
		CHECK("its socket's direction", r[21], devices[i].direction);
		CHECK("its name, padded", memcmp(r + 22, devices[i].name, strlen(devices[i].name)) || r[22 + 29] != ' ', 0);
		CHECK("its standby current", r[112] | r[113] << 8, devices[i].standby);
		CHECK("its maximum current", r[114] | r[115] << 8, devices[i].maximum);
		r = send(&M, 2, 0, MAPLE_ALL_INFO, NULL, 0, 0);
		CHECK("all status: 48 words", r[3], 48);
		CHECK("its version line", memcmp(r + 4 + 112, "Version 1.0", 11), 0);
		// the FT0 devices' buttons and axes are their definition block
		const struct MapleKind* K = &mapleKinds[devices[i].device];
		if (devices[i].functions == MAPLE_FUNCTION_CONTROLLER) {
			CHECK("the buttons sent are its definition block's", K->buttons, devices[i].fd1 >> 24 | (devices[i].fd1 >> 8 & 0xFF00));
			CHECK("the axes sent are its definition block's", K->axes, devices[i].fd1 >> 8 & 0xFF);
		}
	}

	// a controller with a VMU and a vibration pack; a gun with a VMU in the one socket it has, the second
	// socket's pack not there
	memset(&M, 0, sizeof(M));
	M.port[0].device = MAPLE_CONTROLLER;
	M.port[0].socket[0].device = MAPLE_VMU;
	M.port[0].socket[1].device = MAPLE_VIBRATION;
	const uint8_t* r = send(&M, 0, 0, MAPLE_DEVICE_INFO, NULL, 0, 0);
	CHECK("controller: from 0x20 with units 1 and 2", r[2], 0x23);
	r = send(&M, 0, 1, MAPLE_DEVICE_INFO, NULL, 0, 0);
	CHECK("VMU: from unit 1", r[2], 0x01);
	CHECK("VMU: timer, LCD, storage", word(r, 1), 0x0E000000);
	CHECK("VMU: the timer's definition block", word(r, 2), 0x403F7E7E);
	CHECK("VMU: the LCD's", word(r, 3), 0x00100500);
	CHECK("VMU: the storage's", word(r, 4), 0x00410F00);
	CHECK("VMU: its name", memcmp(r + 22, "Visual Memory ", 14), 0);
	CHECK("VMU: 12.4 mA standby", r[112] | r[113] << 8, 124);
	r = send(&M, 0, 2, MAPLE_DEVICE_INFO, NULL, 0, 0);
	CHECK("pack: from unit 2", r[2], 0x02);
	CHECK("pack: vibration", word(r, 1), 0x00010000);
	CHECK("pack: one source, one at a time", word(r, 2), 0x00000101);
	CHECK("pack: 160 mA at most", r[114] | r[115] << 8, 1600);
	r = send(&M, 0, 3, MAPLE_DEVICE_INFO, NULL, 0, 0);
	CHECK("unit 3: nothing", word(r, 0), 0xFFFFFFFF);
	M.port[0].device = MAPLE_GUN;
	r = send(&M, 0, 0, MAPLE_DEVICE_INFO, NULL, 0, 0);
	CHECK("gun: from 0x20 with unit 1 (one socket)", r[2], 0x21);
	r = send(&M, 0, 2, MAPLE_DEVICE_INFO, NULL, 0, 0);
	CHECK("gun: no second socket", word(r, 0), 0xFFFFFFFF);
	M.port[0].device = MAPLE_FISHING;
	r = send(&M, 0, 0, MAPLE_DEVICE_INFO, NULL, 0, 0);
	CHECK("fishing: from 0x20 with its vibration (unit 5)", r[2], 0x30);
	r = send(&M, 0, 5, MAPLE_DEVICE_INFO, NULL, 0, 0);
	CHECK("fishing's vibration: from unit 5", r[2], 0x10);
	CHECK("fishing's vibration: two sources, one at a time", word(r, 2), 0x00000102);
	r = send(&M, 0, 1, MAPLE_DEVICE_INFO, NULL, 0, 0);
	CHECK("fishing: no socket", word(r, 0), 0xFFFFFFFF);
}

static void testVmu(void) {
	static struct Maple M;
	memset(&M, 0, sizeof(M));
	M.port[1].device = MAPLE_CONTROLLER;
	M.port[1].socket[0].device = MAPLE_VMU;
	struct MapleVmu* V = &M.port[1].socket[0].vmu;
	mapleVmuStart(V, 0);
	// formatted on 7 December 2026, 10:20
	uint32_t seconds = (uint32_t) (mapleDays(2026, 12, 7) * 86400 + 10 * 3600 + 20 * 60);
	mapleVmuFormat(V, seconds);
	CHECK("format: changed", V->changed, true);
	V->changed = false;

	uint32_t p[64] = { MAPLE_FUNCTION_STORAGE, where(0, 0, 0) };
	const uint8_t* r = send(&M, 1, 1, MAPLE_GET_MEDIA_INFO, p, 2, 0);
	CHECK("media: data", r[0], MAPLE_REPLY_DATA);
	CHECK("media: to port B", r[1], 0x40);
	CHECK("media: from unit 1", r[2], 0x41);
	CHECK("media: 7 words", r[3], 7);
	CHECK("media: the last block 255, partition 0", word(r, 2), 255);
	CHECK("media: system block 255, FAT 254", word(r, 3), 255 | 254u << 16);
	CHECK("media: the FAT's 1 block, file information at 253", word(r, 4), 1 | 253u << 16);
	CHECK("media: 13 blocks of it, icon 0", word(r, 5), 13);
	CHECK("media: save area 200, 31 blocks", word(r, 6), 200 | 31u << 16);
	CHECK("media: program area 128 blocks", word(r, 7), 128u << 16);

	p[1] = where(0, 0, 255);
	r = send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 0);
	CHECK("read: data", r[0], MAPLE_REPLY_DATA);
	CHECK("read: 130 words", r[3], 130);
	CHECK("read: the location back", word(r, 2), where(0, 0, 255));
	const uint8_t* block = r + 12;
	CHECK("system block: H'55s", block[0] == 0x55 && block[15] == 0x55, 1);
	CHECK("system block: 2026 in BCD", block[0x30] << 8 | block[0x31], 0x2026);
	CHECK("system block: 12/07", block[0x32] << 8 | block[0x33], 0x1207);
	CHECK("system block: 10:20", block[0x34] << 8 | block[0x35], 0x1020);
	CHECK("system block: a Monday", block[0x36], 1);
	CHECK("system block: the FAT at 254", block[0x46] | block[0x47] << 8, 254);
	CHECK("system block: 200 blocks to save in", block[0x50] | block[0x51] << 8, 200);
	p[1] = where(0, 0, 254);
	r = send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 0);
	block = r + 12;
	CHECK("FAT: block 0 free", block[0] | block[1] << 8, 0xFFFC);
	CHECK("FAT: 199 free", block[2 * 199] | block[2 * 199 + 1] << 8, 0xFFFC);
	CHECK("FAT: 253's next is 252", block[2 * 253] | block[2 * 253 + 1] << 8, 252);
	CHECK("FAT: 242's next is 241", block[2 * 242] | block[2 * 242 + 1] << 8, 241);
	CHECK("FAT: 241 ends the file information", block[2 * 241] | block[2 * 241 + 1] << 8, 0xFFFA);
	CHECK("FAT: 254 ends", block[2 * 254] | block[2 * 254 + 1] << 8, 0xFFFA);
	CHECK("FAT: 255 ends", block[2 * 255] | block[2 * 255 + 1] << 8, 0xFFFA);

	// a block written in its 4 phases, then Get_Last_Error at phase 4
	for (unsigned phase = 0; phase < 4; ++phase) {
		p[1] = where(0, phase, 10);
		for (unsigned i = 0; i < 32; ++i) {
			p[2 + i] = 0x01010101u * (phase * 32 + i);
		}
		r = send(&M, 1, 1, MAPLE_BLOCK_WRITE, p, 34, 0);
		CHECK("write: OK", r[0], MAPLE_REPLY_OK);
		CHECK("write: no data", r[3], 0);
		CHECK("write: the block written at the last phase", V->changed, phase == 3);
	}
	CHECK("write: block 10's first bytes", V->flash[10 * 512] | V->flash[10 * 512 + 4] << 8, 0x0100);
	CHECK("write: its last", V->flash[10 * 512 + 511], 127);
	p[1] = where(0, 4, 10);
	r = send(&M, 1, 1, MAPLE_GET_LAST_ERROR, p, 2, 0);
	CHECK("last error: none", r[0], MAPLE_REPLY_OK);
	p[1] = where(0, 0, 10);
	r = send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 0);
	CHECK("read back", memcmp(r + 12, V->flash + 10 * 512, 512), 0);

	// the errors: a phase out of turn, a partition, a block, a length
	V->changed = false;
	p[1] = where(0, 2, 11);
	r = send(&M, 1, 1, MAPLE_BLOCK_WRITE, p, 34, 0);
	CHECK("phase 2 first: file error", r[0], MAPLE_REPLY_FILE_ERROR);
	CHECK("file error: 1 word", r[3], 1);
	CHECK("file error: FE1, the phase", word(r, 1), 2u << 24);
	p[1] = where(0, 3, 11);
	r = send(&M, 1, 1, MAPLE_GET_LAST_ERROR, p, 2, 0);
	CHECK("last error: the phase", word(r, 1), 2u << 24);
	p[1] = where(0, 0, 12);
	send(&M, 1, 1, MAPLE_BLOCK_WRITE, p, 34, 0);
	p[1] = where(0, 0, 12);
	send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 0);
	p[1] = where(0, 1, 12);
	r = send(&M, 1, 1, MAPLE_BLOCK_WRITE, p, 34, 0);
	CHECK("a write broken off by a read: phase 1 is out of turn", word(r, 1), 2u << 24);
	CHECK("nothing written", V->changed, false);
	p[1] = where(1, 0, 0);
	r = send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 0);
	CHECK("partition 1: FE0", word(r, 1), 1u << 24);
	p[1] = where(0, 1, 0);
	r = send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 0);
	CHECK("a read's phase 1: FE1", word(r, 1), 2u << 24);
	p[1] = where(0, 0, 256);
	r = send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 0);
	CHECK("block 256: FE2", word(r, 1), 4u << 24);
	p[1] = where(0, 0, 3);
	r = send(&M, 1, 1, MAPLE_BLOCK_WRITE, p, 18, 0);
	CHECK("64 bytes: FE4", word(r, 1), 16u << 24);
	p[0] = MAPLE_FUNCTION_VIBRATION;
	r = send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 0);
	CHECK("a function the VMU hasn't", r[0], MAPLE_REPLY_BAD_FUNCTION);
	p[0] = MAPLE_FUNCTION_STORAGE | MAPLE_FUNCTION_LCD;
	r = send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 0);
	CHECK("two functions at once", r[0], MAPLE_REPLY_BAD_FUNCTION);

	// the screen
	p[0] = MAPLE_FUNCTION_LCD;
	p[1] = 0;
	r = send(&M, 1, 1, MAPLE_GET_MEDIA_INFO, p, 2, 0);
	CHECK("LCD media: 48 by 32, 2 shades, no contrast", word(r, 2), 0x00101F2F);
	for (unsigned i = 0; i < 48; ++i) {
		p[2 + i] = 0x04030201u + i;
	}
	V->lcdChanged = false;
	r = send(&M, 1, 1, MAPLE_BLOCK_WRITE, p, 50, 0);
	CHECK("LCD write: OK", r[0], MAPLE_REPLY_OK);
	CHECK("LCD: the screen's first bytes", V->lcd[0] | V->lcd[1] << 8, 0x0201);
	CHECK("LCD: its last word's first byte", V->lcd[188], 0x01 + 47);
	CHECK("LCD: changed", V->lcdChanged, true);
	p[1] = where(0, 0, 1);
	r = send(&M, 1, 1, MAPLE_BLOCK_WRITE, p, 50, 0);
	CHECK("LCD: plane 1, an LCD error", r[0], MAPLE_REPLY_LCD_ERROR);
	p[1] = 0xFF00;
	r = send(&M, 1, 1, MAPLE_SET_CONDITION, p, 2, 0);
	CHECK("contrast read: data", r[0], MAPLE_REPLY_DATA);
	CHECK("contrast read: 0", word(r, 2), 0);
	p[1] = 0x0100;
	r = send(&M, 1, 1, MAPLE_SET_CONDITION, p, 2, 0);
	CHECK("contrast up: none to raise", r[0], MAPLE_REPLY_LCD_ERROR);
	r = send(&M, 1, 1, MAPLE_RESET, NULL, 0, 0);
	CHECK("reset: OK", r[0], MAPLE_REPLY_OK);
	CHECK("reset: the screen blank", V->lcd[0] | V->lcd[191], 0);

	// the clock: set, then read 65 seconds later; year 2026 little endian
	p[0] = MAPLE_FUNCTION_TIMER;
	p[1] = 0;
	p[2] = 0x07EA | 12u << 16 | 7u << 24;
	p[3] = 23 | 59u << 8 | 30u << 16;
	r = send(&M, 1, 1, MAPLE_BLOCK_WRITE, p, 4, 1000);
	CHECK("clock set: OK", r[0], MAPLE_REPLY_OK);
	r = send(&M, 1, 1, MAPLE_BLOCK_READ, p, 2, 1000 + 65ull * MAPLE_CPU_HZ + 100000);
	CHECK("clock read: 3 words", r[3], 3);
	CHECK("clock: 2026-12-08", word(r, 2), 0x07EA | 12u << 16 | 8u << 24);
	CHECK("clock: 00:00:35", word(r, 3), 0 | 0u << 8 | 35u << 16);
	p[2] = 0x07EA | 13u << 16 | 7u << 24;
	r = send(&M, 1, 1, MAPLE_BLOCK_WRITE, p, 4, 0);
	CHECK("month 13: transmit again", r[0], MAPLE_REPLY_AGAIN);
	r = send(&M, 1, 1, MAPLE_GET_CONDITION, p, 1, 0);
	CHECK("its buttons: none pressed", word(r, 2), 0xFF);
	p[1] = 0x01020304;
	r = send(&M, 1, 1, MAPLE_SET_CONDITION, p, 2, 0);
	CHECK("alarm: OK", r[0], MAPLE_REPLY_OK);
	CHECK("alarm: kept", V->alarm[0] | V->alarm[3] << 8, 0x0104);
}

static void testVibration(void) {
	static struct Maple M;
	memset(&M, 0, sizeof(M));
	M.port[0].device = MAPLE_CONTROLLER;
	M.port[0].socket[1].device = MAPLE_VIBRATION;
	mapleReset(&M);
	const uint64_t second = MAPLE_CPU_HZ;
	uint32_t p[4] = { MAPLE_FUNCTION_VIBRATION, 1 };
	const uint8_t* r = send(&M, 0, 2, MAPLE_GET_MEDIA_INFO, p, 2, 0);
	CHECK("source 1: front, runs on, both ways, 4-30 Hz", word(r, 2), 0x3B07E010);
	p[1] = 2;
	r = send(&M, 0, 2, MAPLE_GET_MEDIA_INFO, p, 2, 0);
	CHECK("source 2: none", r[0], MAPLE_REPLY_AGAIN);

	// on at +7, 20 Hz: until the auto-stop's 5 seconds
	p[1] = 0x11 | 0x70u << 8 | 0x27u << 16;
	r = send(&M, 0, 2, MAPLE_SET_CONDITION, p, 2, 0);
	CHECK("on: OK", r[0], MAPLE_REPLY_OK);
	uint64_t t = lastClocks;
	CHECK("on: strength 7", mapleShaking(&M.port[0], t + second), 7);
	CHECK("on: still at 4.9 s", mapleShaking(&M.port[0], t + second * 49 / 10), 7);
	CHECK("on: stopped by 5 s", mapleShaking(&M.port[0], t + second * 5), 0);
	r = send(&M, 0, 2, MAPLE_GET_CONDITION, p, 1, 0);
	CHECK("condition: the setting", word(r, 2), 0x11 | 0x70u << 8 | 0x27u << 16);
	// the auto-stop at 10 seconds (H'27), read back
	p[1] = 0;
	p[2] = 0x00 | 0x02u << 8 | 0x27u << 16;
	r = send(&M, 0, 2, MAPLE_BLOCK_WRITE, p, 3, 0);
	CHECK("auto-stop: OK", r[0], MAPLE_REPLY_OK);
	r = send(&M, 0, 2, MAPLE_BLOCK_READ, p, 2, 0);
	CHECK("auto-stop read: the sources and the time", word(r, 3), 0x00 | 0x02u << 8 | 0x27u << 16);
	p[1] = 0x11 | 0x05u << 8 | 0x13u << 16;
	send(&M, 0, 2, MAPLE_SET_CONDITION, p, 2, 0);
	t = lastClocks;
	CHECK("backward at 5: strength 5", mapleShaking(&M.port[0], t + second * 9), 5);
	CHECK("stopped by 10 s", mapleShaking(&M.port[0], t + second * 10), 0);
	// one pulse at 10 Hz: a tenth of a second
	p[1] = 0x10 | 0x40u << 8 | 0x13u << 16;
	send(&M, 0, 2, MAPLE_SET_CONDITION, p, 2, 0);
	t = lastClocks;
	CHECK("pulse: strength 4", mapleShaking(&M.port[0], t + second / 20), 4);
	CHECK("pulse: over after its cycle", mapleShaking(&M.port[0], t + second / 10), 0);
	// converging from 7 at 10 Hz, a step every 2 cycles: 6 after 0.2 s, stopped after 1.4 s
	p[1] = 0x10 | 0xF0u << 8 | 0x13u << 16 | 0x02u << 24;
	send(&M, 0, 2, MAPLE_SET_CONDITION, p, 2, 0);
	t = lastClocks;
	CHECK("converging: 7 at first", mapleShaking(&M.port[0], t), 7);
	CHECK("converging: 6 after 2 cycles", mapleShaking(&M.port[0], t + second / 5), 6);
	CHECK("converging: 1 at the end", mapleShaking(&M.port[0], t + second * 13 / 10), 1);
	CHECK("converging: stopped", mapleShaking(&M.port[0], t + second * 14 / 10), 0);
	// stop
	p[1] = 0x10;
	r = send(&M, 0, 2, MAPLE_SET_CONDITION, p, 2, 0);
	CHECK("stop: OK", r[0], MAPLE_REPLY_OK);
	CHECK("stopped", mapleShaking(&M.port[0], lastClocks), 0);
	// what it refuses: 2 Hz, converging and diverging at once, a step longer than a cycle, two at once,
	// source 2, a waveform
	p[1] = 0x11 | 0x70u << 8 | 0x03u << 16;
	CHECK("2 Hz", send(&M, 0, 2, MAPLE_SET_CONDITION, p, 2, 0)[0], MAPLE_REPLY_AGAIN);
	p[1] = 0x11 | 0xF8u << 8 | 0x13u << 16 | 1u << 24;
	CHECK("both ways at once", send(&M, 0, 2, MAPLE_SET_CONDITION, p, 2, 0)[0], MAPLE_REPLY_AGAIN);
	p[1] = 0x11 | 0xF0u << 8 | 0x13u << 16 | 0x20u << 24;
	CHECK("Inc past Freq", send(&M, 0, 2, MAPLE_SET_CONDITION, p, 2, 0)[0], MAPLE_REPLY_AGAIN);
	p[1] = 0x11 | 0x70u << 8 | 0x13u << 16;
	p[2] = p[1];
	CHECK("two settings", send(&M, 0, 2, MAPLE_SET_CONDITION, p, 3, 0)[0], MAPLE_REPLY_AGAIN);
	p[1] = 0x21 | 0x70u << 8 | 0x13u << 16;
	CHECK("source 2", send(&M, 0, 2, MAPLE_SET_CONDITION, p, 2, 0)[0], MAPLE_REPLY_AGAIN);
	p[1] = 1;
	CHECK("a waveform", send(&M, 0, 2, MAPLE_BLOCK_WRITE, p, 3, 0)[0], MAPLE_REPLY_BAD_COMMAND);

	// the fishing controller's two: the second's strength fixed, so no converging
	M.port[0].device = MAPLE_FISHING;
	p[1] = 2;
	r = send(&M, 0, 5, MAPLE_GET_MEDIA_INFO, p, 2, 0);
	CHECK("fishing source 2: back, runs on, fixed", word(r, 2), 0x00004F24);
	p[1] = 0x21 | 0xF0u << 8 | 0x13u << 16 | 1u << 24;
	CHECK("fishing source 2 converging", send(&M, 0, 5, MAPLE_SET_CONDITION, p, 2, 0)[0], MAPLE_REPLY_AGAIN);
	p[1] = 0x21 | 0x20u << 8;
	CHECK("fishing source 2 on", send(&M, 0, 5, MAPLE_SET_CONDITION, p, 2, 0)[0], MAPLE_REPLY_OK);
	CHECK("fishing: its fixed strength", mapleShaking(&M.port[0], lastClocks), 7);
	r = send(&M, 0, 5, MAPLE_GET_CONDITION, p, 1, 0);
	CHECK("fishing condition: 3 words", r[3], 3);
	CHECK("fishing condition: source 2's", word(r, 3), 0x21 | 0x20u << 8);
	r = send(&M, 0, 5, MAPLE_RESET, NULL, 0, 0);
	CHECK("fishing reset: stopped", mapleShaking(&M.port[0], lastClocks), 0);
}

// FT0's read format for a device, its buttons and axes as given
static uint32_t condition(struct Maple* M, unsigned device, uint16_t buttons, const uint8_t axis[6], uint32_t* axes) {
	M->port[0].device = (uint8_t) device;
	M->port[0].buttons = buttons;
	memcpy(M->port[0].axis, axis, 6);
	uint32_t p[1] = { MAPLE_FUNCTION_CONTROLLER };
	const uint8_t* r = send(M, 0, 0, MAPLE_GET_CONDITION, p, 1, 0);
	*axes = word(r, 3);
	return word(r, 2);
}

static void testControllers(void) {
	static struct Maple M;
	memset(&M, 0, sizeof(M));
	static const uint8_t moved[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
	uint32_t axes, all = 0xFFFF;
	uint32_t buttons = condition(&M, MAPLE_ARCADE_STICK, (uint16_t) all, moved, &axes);
	CHECK("arcade stick: its buttons (C and Z too)", buttons & 0xFFFF, 0xF800);
	CHECK("arcade stick: no triggers", buttons >> 16, 0);
	CHECK("arcade stick: no sticks", axes, 0x80808080);
	buttons = condition(&M, MAPLE_TWIN_STICK, (uint16_t) all, moved, &axes);
	CHECK("twin stick: both pads, A B X Y D Start (no C or Z)", buttons & 0xFFFF, 0x0101);
	buttons = condition(&M, MAPLE_CONTROLLER, (uint16_t) all, moved, &axes);
	CHECK("controller: A B X Y Start and the pad", buttons & 0xFFFF, 0xF901);
	CHECK("controller: its triggers", buttons >> 16, 0x2211);
	CHECK("controller: its stick, the rest at rest", axes, 0x80804433);
	buttons = condition(&M, MAPLE_GUN, (uint16_t) all, moved, &axes);
	CHECK("gun: A B Start and the pad", buttons, 0x0000FF01);
	CHECK("gun: no axes", axes, 0x80808080);

	// the racing controller's wheel turns the pad's left and right on past H'40 and H'BE; its own
	// left and right don't count
	uint8_t wheel[6] = { 0xFF, 0x10, 0x3F, 0x44, 0x55, 0x66 };
	buttons = condition(&M, MAPLE_RACING, MAPLE_RIGHT | MAPLE_A, wheel, &axes);
	CHECK("wheel at H'3F: left", buttons & 0xFF, (uint8_t) ~(MAPLE_LEFT | MAPLE_A));
	CHECK("wheel: its levers", buttons >> 16, 0x10FF);
	CHECK("wheel: no pedals", axes, 0x8080803F);
	wheel[2] = 0x40;
	CHECK("wheel at H'40: neither", condition(&M, MAPLE_RACING, 0, wheel, &axes) & 0xFF, 0xFF);
	wheel[2] = 0xBF;
	CHECK("wheel at H'BF: right", condition(&M, MAPLE_RACING, 0, wheel, &axes) & 0xFF, (uint8_t) ~MAPLE_RIGHT);
	condition(&M, MAPLE_RACING_PEDALS, 0, wheel, &axes);
	CHECK("with the pedals: A5 and A6", axes, 0x665580BF);

	// the fishing controller's stick: on past H'30, off back past H'40
	uint8_t rod[6] = { 0x10, 0x20, 0x2F, 0x80, 0x50, 0x60 };
	buttons = condition(&M, MAPLE_FISHING, 0, rod, &axes);
	CHECK("rod at H'2F: left", buttons & 0xFF, (uint8_t) ~MAPLE_LEFT);
	CHECK("rod: the reel and the sensor's z", buttons >> 16, 0x2010);
	CHECK("rod: the stick and the sensor's x and y", axes, 0x6050802F);
	rod[2] = 0x3F;
	CHECK("rod back at H'3F: still left", condition(&M, MAPLE_FISHING, 0, rod, &axes) & 0xFF, (uint8_t) ~MAPLE_LEFT);
	rod[2] = 0x41;
	CHECK("rod back past H'40: off", condition(&M, MAPLE_FISHING, 0, rod, &axes) & 0xFF, 0xFF);
	rod[3] = 0xD1;
	CHECK("rod down past H'D0: down", condition(&M, MAPLE_FISHING, MAPLE_UP, rod, &axes) & 0xFF, (uint8_t) ~MAPLE_DOWN);

	// the gun takes no commands of its own
	M.port[0].device = MAPLE_GUN;
	uint32_t p[1] = { MAPLE_FUNCTION_GUN };
	CHECK("gun: FT7 Get Condition", send(&M, 0, 0, MAPLE_GET_CONDITION, p, 1, 0)[0], MAPLE_REPLY_BAD_COMMAND);
}

static void testMouseAndKeyboard(void) {
	static struct Maple M;
	memset(&M, 0, sizeof(M));
	M.port[3].device = MAPLE_MOUSE;
	M.port[3].buttons = MAPLE_A | MAPLE_START | MAPLE_X;
	M.port[3].moveX = 5;
	M.port[3].moveY = -3;
	M.port[3].moveZ = 1;
	uint32_t p[2] = { MAPLE_FUNCTION_POINTING };
	const uint8_t* r = send(&M, 3, 0, MAPLE_GET_CONDITION, p, 1, 0);
	CHECK("mouse: 6 words", r[3], 6);
	CHECK("mouse: left and wheel buttons", r[8], (uint8_t) ~(MAPLE_A | MAPLE_START));
	CHECK("mouse: nothing ran over", r[10], 0);
	CHECK("mouse: x +5", r[12] | r[13] << 8, 0x205);
	CHECK("mouse: y -3", r[14] | r[15] << 8, 0x1FD);
	CHECK("mouse: the wheel +1", r[16] | r[17] << 8, 0x201);
	CHECK("mouse: the axes it hasn't", r[18] | r[19] << 8 | r[26] << 16 | r[27] << 24, 0x02000200);
	r = send(&M, 3, 0, MAPLE_GET_CONDITION, p, 1, 0);
	CHECK("mouse: nothing since", r[12] | r[13] << 8, 0x200);
	M.port[3].moveX = -600;
	r = send(&M, 3, 0, MAPLE_GET_CONDITION, p, 1, 0);
	CHECK("mouse: ran over on x", r[10], 1);
	CHECK("mouse: as far as it goes", r[12] | r[13] << 8, 0);

	// the keyboard: the sheet's example, keys in the order they went down
	M.port[3].device = MAPLE_KEYBOARD;
	p[0] = MAPLE_FUNCTION_KEYBOARD;
	static const struct {
		uint8_t shift;
		uint8_t down[8];
		unsigned count;
		uint8_t want[8];
	} steps[] = {
		{ 0x40, { 0 }, 0, { 0x40, 0, 0, 0, 0, 0, 0, 0 } },
		{ 0x40, { 0x04 }, 1, { 0x40, 0, 0x04 } },
		{ 0x40, { 0x0B, 0x04 }, 2, { 0x40, 0, 0x04, 0x0B } },
		{ 0x42, { 0x0C, 0x10, 0x0B, 0x04 }, 4, { 0x42, 0, 0x04, 0x0B, 0x0C, 0x10 } },
		{ 0x42, { 0x04, 0x0B, 0x0C, 0x10, 0x12, 0x17 }, 6, { 0x42, 0, 0x04, 0x0B, 0x0C, 0x10, 0x12, 0x17 } },
		{ 0x42, { 0x04, 0x0B, 0x0C, 0x10, 0x12, 0x17, 0x14 }, 7, { 0x42, 0, 1, 1, 1, 1, 1, 1 } },
		{ 0x42, { 0x0B, 0x0C, 0x10, 0x12, 0x17 }, 5, { 0x42, 0, 0x0B, 0x0C, 0x10, 0x12, 0x17 } },
		{ 0x02, { 0x1C, 0x17 }, 2, { 0x02, 0, 0x17, 0x1C } },
	};
	for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
		mapleSetKeys(&M.port[3], steps[i].shift, steps[i].down, steps[i].count);
		r = send(&M, 3, 0, MAPLE_GET_CONDITION, p, 1, 0);
		CHECK("keyboard: 3 words", r[3], 3);
		CHECK("keyboard: the shift keys, lamps and keys", memcmp(r + 8, steps[i].want, 8), 0);
	}
	p[1] = 0x02;
	CHECK("keyboard: lamps set", send(&M, 3, 0, MAPLE_SET_CONDITION, p, 2, 0)[0], MAPLE_REPLY_OK);
	CHECK("keyboard: lamps kept", M.port[3].leds, 2);
}

// The light gun's patterns: 2 seizes the line, frames do nothing until 4 gives it back
static void testGunLine(void) {
	static struct Maple M;
	memset(&M, 0, sizeof(M));
	M.port[0].device = MAPLE_GUN;
	M.port[1].device = MAPLE_CONTROLLER;
	setRam32(0x100, 0x80000000u | 2u << 8 | 0u << 16);
	mapleDma(&M, 0x100, 200000, 0);
	CHECK("pattern 2: port A has the line", M.seized, 1);
	// a frame while seized: not sent; then the line given back, and a frame that is
	uint32_t function = MAPLE_FUNCTION_CONTROLLER;
	uint32_t at = transfer(0x100, 1, 0, MAPLE_GET_CONDITION, &function, 1, 0x1000);
	setRam32(at, 4u << 8 | 0u << 16);
	at = transfer(at + 4, 1, 0, MAPLE_GET_CONDITION, &function, 1, 0x1400);
	setRam32(at, 0x80000000u | 7u << 8);  // a wait, the last
	setRam32(0x1000, 0x12345678);
	mapleDma(&M, 0x100, 200000, 0);
	CHECK("while seized: nothing sent or written", ram32(0x1000), 0x12345678);
	CHECK("pattern 4: the line back", M.seized, 0);
	CHECK("after it: answered", ram[0x1400], MAPLE_REPLY_DATA);
	// pattern 3 resets a port's devices
	M.port[1].socket[0].device = MAPLE_VIBRATION;
	M.port[1].socket[0].vibration.source[0].pow = 0x70;
	setRam32(0x100, 0x80000000u | 3u << 8 | 1u << 16);
	mapleDma(&M, 0x100, 200000, 0);
	CHECK("pattern 3: the pack stopped", M.port[1].socket[0].vibration.source[0].pow, 0);
}

int main(void) {
	testController();
	testIdentities();
	testVmu();
	testVibration();
	testControllers();
	testMouseAndKeyboard();
	testGunLine();
	printf("mapletest: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
