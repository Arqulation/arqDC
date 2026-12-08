/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// flashtest: the flash's commands against AMD's Am29LV001B datasheet (src/flash/flash.h): reading,
// autoselect, a byte programmed with its status (Data# polling, the toggle bit), a 0 that a program
// can't make 1, a sector erase with its timer (DQ3) and DQ2, another sector added in the timer's time,
// suspend and resume, a chip erase, unlock bypass, and sequences broken off.

#include <stdio.h>
#include <string.h>

#include "flash/flash.inc"

static int failures, checks;

#define CHECK(what, got, want) \
	do { \
		++checks; \
		unsigned long long g_ = (unsigned long long) (got), w_ = (unsigned long long) (want); \
		if (g_ != w_) { \
			printf("FAIL %s: got %llX, want %llX\n", what, g_, w_); \
			++failures; \
		} \
	} while (0)

static struct FlashChip F;
static uint8_t bytes[FLASH_SIZE];
static uint64_t now;

static void put(uint32_t offset, uint8_t v) {
	flashWrite(&F, bytes, offset, v, now);
	now += 10;
}

static uint8_t get(uint32_t offset) {
	now += 10;
	return flashRead(&F, bytes, offset, now, true);
}

// The unlock cycles and a command, at the addresses the console's BIOS uses (bits 11-16 set: they
// don't count)
static void command(uint8_t v) {
	put(0x5555, 0xAA);
	put(0x2AAA, 0x55);
	put(0x5555, v);
}

static void testReadAndAutoselect(void) {
	CHECK("reads the array", flashReadsArray(&F, bytes, now), 1);
	CHECK("a byte as it is", get(0x1A001), 0x5A);
	command(0x90);
	CHECK("autoselect: not the array", flashReadsArray(&F, bytes, now), 0);
	CHECK("autoselect: maker", get(0x00000), 0x01);
	CHECK("autoselect: device (top boot)", get(0x00001), 0xED);
	CHECK("autoselect: sector unprotected", get(0x1C002), 0x00);
	put(0, 0xF0);
	CHECK("reset: the array again", get(0x1A001), 0x5A);
}

static void testProgram(void) {
	command(0xA0);
	put(0x1FFC0, 0x12);
	CHECK("programming: not the array", flashReadsArray(&F, bytes, now), 0);
	uint8_t a = get(0x1FFC0), b = get(0x1FFC0);
	CHECK("Data# polling: DQ7 the complement", a & 0x80, 0x80);
	CHECK("DQ6 toggles", (a ^ b) & 0x40, 0x40);
	CHECK("DQ2 doesn't", (a ^ b) & 0x04, 0);
	CHECK("a write while busy is ignored", (put(0x1FFC1, 0x00), bytes[0x1FFC1]), 0xFF);
	now += 9 * 200;
	CHECK("done after 9 us: the byte", get(0x1FFC0), 0x12);
	CHECK("changed", F.changed, 1);
	F.changed = false;
	command(0xA0);
	put(0x1FFC0, 0xFF);
	now += 9 * 200;
	CHECK("a 0 stays 0", get(0x1FFC0), 0x12);
	CHECK("nothing changed", F.changed, 0);
}

static void testSectorErase(void) {
	memset(bytes + 0x1C000, 0x00, 0x4000);
	memset(bytes + 0x18000, 0x00, 0x2000);
	bytes[0x1A000] = bytes[0x17FFF] = 0x00;
	command(0x80);
	put(0x5555, 0xAA);
	put(0x2AAA, 0x55);
	put(0x1C123, 0x30);
	uint8_t a = get(0x1C000), b = get(0x1C000);
	CHECK("erasing: DQ7 0", a & 0x80, 0);
	CHECK("erasing: DQ6 toggles", (a ^ b) & 0x40, 0x40);
	CHECK("erasing: DQ2 toggles in the sector", (a ^ b) & 0x04, 0x04);
	CHECK("erasing: DQ3 0 while the timer runs", a & 0x08, 0);
	a = get(0x00000), b = get(0x00000);
	CHECK("erasing: DQ2 doesn't toggle elsewhere", (a ^ b) & 0x04, 0);
	// another sector, in the timer's time
	put(0x18000, 0x30);
	now += 50 * 200;
	CHECK("DQ3 1 once the timer has run out", get(0x1C000) & 0x08, 0x08);
	CHECK("a sector added later is ignored", (put(0x10000, 0x30), F.sectors), 0x14);
	// suspended: the other sectors read, the erased ones status; resumed
	put(0, 0xB0);
	CHECK("suspended: another sector reads", get(0x1A001), 0x5A);
	CHECK("suspended: DQ7 1 in an erased one", get(0x1C000) & 0x80, 0x80);
	now += 5000000;
	uint64_t left = F.timer;
	put(0, 0x30);
	CHECK("resumed: the time left kept", F.done - (now - 10), left);
	now = F.done - 20;
	CHECK("not done just before its time", get(0x1C000) & 0x80, 0);
	now = F.done;
	CHECK("done: the byte read", get(0x1C000), 0xFF);
	CHECK("done: both sectors ones", bytes[0x1FFFF] & bytes[0x18000] & bytes[0x19FFF], 0xFF);
	CHECK("the sectors around untouched", bytes[0x1A000] | bytes[0x17FFF], 0x00);
	CHECK("reads the array", flashReadsArray(&F, bytes, now), 1);
}

static void testOthers(void) {
	// a command other than another sector in the timer's time: back to reading, nothing erased
	bytes[0x00000] = 0x00;
	command(0x80);
	put(0x5555, 0xAA);
	put(0x2AAA, 0x55);
	put(0x00000, 0x30);
	put(0x5555, 0xAA);
	now += 2000000000;
	CHECK("an erase broken off in the timer: not erased", get(0x00000), 0x00);
	// a broken unlock sequence: the next byte isn't programmed
	put(0x5555, 0xAA);
	put(0x1234, 0x55);
	put(0x5555, 0xA0);
	put(0x00001, 0x00);
	CHECK("a broken sequence programs nothing", bytes[0x00001], 0xFF);
	// unlock bypass: H'A0 and the byte; H'90 H'00 leaves
	command(0x20);
	put(0x00010, 0xA0);
	put(0x00010, 0x3C);
	now += 9 * 200;
	CHECK("unlock bypass program", get(0x00010), 0x3C);
	put(0, 0x90);
	put(0, 0x00);
	put(0x00011, 0xA0);
	put(0x00011, 0x00);
	CHECK("bypass left: H'A0 alone programs nothing", bytes[0x00011], 0xFF);
	// the chip
	command(0x80);
	put(0x5555, 0xAA);
	put(0x2AAA, 0x55);
	put(0x5555, 0x10);
	CHECK("chip erase: DQ3 1 at once", get(0x10000) & 0x08, 0x08);
	now += 7000000ull * 200;
	CHECK("chip erase: done", get(0x00000), 0xFF);
	CHECK("chip erase: every byte ones", bytes[0x00000] & bytes[0x00010] & bytes[0x1A001] & bytes[0x1FFC0], 0xFF);
}

int main(void) {
	memset(bytes, 0xFF, sizeof(bytes));
	bytes[0x1A001] = 0x5A;
	testReadAndAutoselect();
	testProgram();
	testSectorErase();
	testOthers();
	printf("flashtest: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
