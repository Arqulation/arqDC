/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The Maple bus's DMA and its devices (maple.h). The machine includes this file with
//   MAPLE_READ(M, a)       a 32-bit word of memory at the physical address a
//   MAPLE_WRITE(M, a, v)   and a write of one
// defined, and calls mapleDma() when Holly starts a Maple DMA.
//
// The DMA list in RAM (Comstedt; KallistiOS's maple_queue.c builds it): for each transfer, a word with
// bit 31 set on the last, the port in bits 16-17, the pattern in bits 8-10 (0 a frame; others, the light
// gun's, send nothing) and the frame's length less 1 in words in bits 0-7; then the physical address its
// reply goes to; then the frame. A frame's first word, as it lies in RAM: the command or reply code in
// bits 0-7, the recipient's address in 8-15, the sender's in 16-23, the words after it in 24-31. An
// address has the port in bits 6-7, bit 5 for the device plugged into the port, bits 0-4 for the five
// it may have plugged into it, and none for the console. The bus carries a frame's words most
// significant byte first and the DMA lays them in RAM byte by byte, so the numbers in a frame are big
// endian in RAM (the function codes), and the structures are laid as the devices send them. A device
// that doesn't answer leaves H'FFFFFFFF as the reply.

// The bus moves a word in 16 microseconds (2 Mbps), 3200 of the CPU's clocks; a frame each way takes its
// words and one more for its start, end and check byte. docs/OPEN.md 18.
#define MAPLE_WORD_CLOCKS 3200u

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
	MAPLE_REPLY_BAD_FUNCTION = 0xFE,  // -2
	MAPLE_REPLY_BAD_COMMAND = 0xFD,   // -3
};

// The controller's function code (bit 0 of the function word), as it lies in RAM
#define MAPLE_FUNCTION_CONTROLLER 0x01000000u

// The standard controller's identity, the 112 bytes of its device information as they lie in RAM: its
// function (the controller), the controller's function data (B, A, Start, the pad, Y, X, the two analogue
// triggers and the stick: Comstedt's bits, big endian), the area code H'FF (every region) and the
// connector's direction 0, its name and maker's line padded with spaces, and its current in standby and
// at most in tenths of a milliampere (430 and 500, little endian). The values are DreamPicoPort's; the
// extended information adds its 80-byte version line.
static void mapleControllerInfo(uint8_t info[192]) {
	static const uint8_t head[18] = { 0, 0, 0, 1, 0x00, 0x0F, 0x06, 0xFE, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0 };
	memcpy(info, head, sizeof(head));
	memset(info + 18, ' ', 90);
	memcpy(info + 18, "Dreamcast Controller", 20);
	memcpy(info + 48, "Produced By or Under License From SEGA ENTERPRISES,LTD.", 55);
	static const uint8_t current[4] = { 0xAE, 0x01, 0xF4, 0x01 };
	memcpy(info + 108, current, 4);
	memcpy(info + 112, "Version 1.010,1998/09/28,315-6211-AB   ,Analog Module : The 4th Edition.5/8  +DF", 80);
}

// A standard controller's reply to a frame sent to it on port, into reply (its words as they go into
// RAM, the first word included); how many words, or 0 for none.
static unsigned mapleController(const struct MaplePort* P, unsigned port, const uint32_t* frame, unsigned words, uint32_t* reply) {
	uint32_t command = frame[0] & 0xFF, to = (frame[0] >> 8) & 0xFF, from = (frame[0] >> 16) & 0xFF;
	if ((to & 0x3F) != 0x20) {
		return 0;  // a device plugged into it: none yet
	}
	uint32_t self = port << 6 | 0x20;
	unsigned length = 0;
	switch (command) {
	case MAPLE_DEVICE_INFO:
	case MAPLE_ALL_INFO: {
		uint8_t info[192];
		mapleControllerInfo(info);
		length = command == MAPLE_DEVICE_INFO ? 28 : 48;
		memcpy(reply + 1, info, length * 4);
		command = command == MAPLE_DEVICE_INFO ? MAPLE_REPLY_DEVICE_INFO : MAPLE_REPLY_ALL_INFO;
		break;
	}
	case MAPLE_RESET:
	case MAPLE_SHUTDOWN: command = MAPLE_REPLY_OK; break;
	case MAPLE_GET_CONDITION:
		if (words < 2 || frame[1] != MAPLE_FUNCTION_CONTROLLER) {
			command = MAPLE_REPLY_BAD_FUNCTION;
			break;
		}
		// the function, then the buttons (a 0 for each pressed), the right and left triggers, and the
		// sticks: Comstedt's and KallistiOS's layout
		reply[1] = MAPLE_FUNCTION_CONTROLLER;
		reply[2] = (uint32_t) (uint16_t) ~P->buttons | (uint32_t) P->rightTrigger << 16 | (uint32_t) P->leftTrigger << 24;
		reply[3] = P->x | (uint32_t) P->y << 8 | (uint32_t) P->x2 << 16 | (uint32_t) P->y2 << 24;
		length = 3;
		command = MAPLE_REPLY_DATA;
		break;
	default: command = MAPLE_REPLY_BAD_COMMAND; break;
	}
	reply[0] = command | from << 8 | self << 16 | length << 24;
	return length + 1;
}

// Runs the DMA list at a: every frame sent, every reply (or H'FFFFFFFF) written. How many of the CPU's
// clocks the bus is busy for; a device that doesn't answer costs timeout clocks more.
static uint64_t mapleDma(struct Maple* M, uint32_t a, uint64_t timeout) {
	uint64_t clocks = 0;
	for (unsigned transfers = 0; transfers < 256; ++transfers) {
		uint32_t control = MAPLE_READ(M, a);
		bool last = control & 0x80000000;
		unsigned port = (control >> 16) & 3, words = (control & 0xFF) + 1;
		if ((control >> 8) & 7) {
			// the light gun's: nothing sent (its latch isn't here yet)
			if (last) {
				break;
			}
			a += 4;
			continue;
		}
		uint32_t to = MAPLE_READ(M, a + 4), frame[256], reply[257];
		for (unsigned i = 0; i < words; ++i) {
			frame[i] = MAPLE_READ(M, a + 8 + 4 * i);
		}
		clocks += (uint64_t) (words + 1) * MAPLE_WORD_CLOCKS;
		unsigned replied = 0;
		if (M->port[port].device == MAPLE_CONTROLLER) {
			replied = mapleController(&M->port[port], port, frame, words, reply);
		}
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
