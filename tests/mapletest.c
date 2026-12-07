/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// mapletest: the Maple DMA and a standard controller's replies, with a DMA list built the way
// KallistiOS's maple_queue.c builds one and the replies read the way its drivers read them.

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
	struct Maple M;
	memset(&M, 0, sizeof(M));
	M.port[0] = (struct MaplePort) { MAPLE_CONTROLLER, MAPLE_A | MAPLE_START, 0x40, 0, 0x80, 0xFF, 0x80, 0x80 };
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
	uint64_t clocks = mapleDma(&M, 0x100, 200000);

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

int main(void) {
	testController();
	printf("mapletest: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
