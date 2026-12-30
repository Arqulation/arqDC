/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The Maple bus: the four controller ports, what is plugged into them, and what is plugged into those
// (the expansion sockets: the VMU, or the vibration pack). maple.inc is the code: the DMA list Holly
// sends and the devices' replies.
//
// Written from Sega's "Maple Bus 1.0" function type specifications (FT0 controller, FT1 storage, FT2
// LCD, FT3 timer, FT6 keyboard, FT7 light gun, FT8 vibration, FT9 pointing) and peripheral hardware
// specifications (the controller, the Visual Memory, the vibration pack, the arcade stick, the twin
// stick, the racing controller, the fishing controller, the gun, the mouse, the US keyboard), the
// system architecture manual's peripheral interface, Marcus Comstedt's Maple bus pages (mc.pp.se/dc),
// KallistiOS's Maple drivers (BSD-3-Clause) and, for identities the sheets leave open, DreamPicoPort
// (MIT, a Maple device for real consoles); docs/OPEN.md 18 has the choices.

#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { MAPLE_PORTS = 4, MAPLE_SOCKETS = 2 };

// What a port has
enum {
	MAPLE_NONE,
	MAPLE_CONTROLLER,     // the standard controller: two sockets
	MAPLE_ARCADE_STICK,   // one socket
	MAPLE_TWIN_STICK,     // one socket
	MAPLE_RACING,         // the racing controller (the wheel and its two levers): one socket
	MAPLE_RACING_PEDALS,  // the racing controller with its accelerator and brake unit
	MAPLE_FISHING,        // the fishing controller, with its own vibration inside: no socket
	MAPLE_GUN,            // the Dreamcast Gun: one socket
	MAPLE_MOUSE,          // no socket
	MAPLE_KEYBOARD,       // the US 104-key keyboard: no socket
	MAPLE_DEVICES
};

// What a socket has
enum { MAPLE_EMPTY, MAPLE_VMU, MAPLE_VIBRATION, MAPLE_MICROPHONE, MAPLE_SOCKET_DEVICES };

// The controllers' buttons, a 1 for each pressed (the bus sends them inverted). The bits are FT0's: the
// first 8 its first byte, the rest its second. A device sends only the ones it has. The gun's trigger
// is its A, and its other button B; the mouse's left button is A, its right B and its wheel's START.
enum {
	MAPLE_C = 1 << 0,
	MAPLE_B = 1 << 1,
	MAPLE_A = 1 << 2,
	MAPLE_START = 1 << 3,
	MAPLE_UP = 1 << 4,
	MAPLE_DOWN = 1 << 5,
	MAPLE_LEFT = 1 << 6,
	MAPLE_RIGHT = 1 << 7,
	MAPLE_Z = 1 << 8,
	MAPLE_Y = 1 << 9,
	MAPLE_X = 1 << 10,
	MAPLE_D = 1 << 11,
	MAPLE_UP2 = 1 << 12,  // the twin stick's right stick
	MAPLE_DOWN2 = 1 << 13,
	MAPLE_LEFT2 = 1 << 14,
	MAPLE_RIGHT2 = 1 << 15,
};

// FT0's six analogue axes, each a byte. A1 and A2 rest at 0, the others at 128 (centred). The standard
// controller: the right and left triggers, then the stick's x and y. The racing controller: the right
// and left levers, the wheel (A3, 0 full left), and with the pedal unit the accelerator and brake (A5,
// A6). The fishing controller: the reel's speed (A1), the stick (A3, A4), and the tilt sensor's z, x
// and y (A2, A5, A6).
enum { MAPLE_A1, MAPLE_A2, MAPLE_A3, MAPLE_A4, MAPLE_A5, MAPLE_A6, MAPLE_AXES };

// A vibration source (FT8): the setting Set Condition last gave it (CTRL, POW, Freq and Inc; all 0
// before the first), when it was given, in the CPU's clocks, and its auto-stop time (AST: a quarter of
// a second, and a quarter more for each).
struct MapleVibrationSource {
	uint8_t ctrl, pow, freq, inc;
	uint8_t stop;
	uint64_t since;
};

// The vibration pack, or the fishing controller's: its sources (1 and 2), and the sources its auto-stop
// times were last written for (ASR).
struct MapleVibration {
	struct MapleVibrationSource source[2];
	uint16_t stopSources;
};

// The VMU (Visual Memory): its flash, its screen and its clock.
enum { MAPLE_VMU_SIZE = 128 << 10, MAPLE_VMU_BLOCK = 512, MAPLE_VMU_LCD = 192 };
struct MapleVmu {
	// The 256 blocks of 512 bytes, block 0 first, each as the console reads it. changed is set by every
	// write, for the frontend to save the file and clear.
	uint8_t flash[MAPLE_VMU_SIZE];
	bool changed;
	// The screen: 32 rows of 48 dots, 6 bytes a row, the first row the top as the VMU's own coordinates
	// have it, each byte's bit 7 the leftmost of its 8; a 1 is black. lcdChanged as changed.
	uint8_t lcd[MAPLE_VMU_LCD];
	bool lcdChanged;
	// A block being written in its 4 phases of 128 bytes, and the next phase it takes (0: none under way)
	uint8_t written[MAPLE_VMU_BLOCK];
	uint16_t writeBlock;
	uint8_t writePhase;
	// The storage function's error from the last command (FT1's function error code, as it lies in RAM)
	uint32_t lastError;
	// The clock: seconds since 1950 at the CPU's clock clockSince. The alarm's setting (ALw0 ALd0 ALw1
	// ALd1), kept but not sounded.
	uint32_t clock;
	uint64_t clockSince;
	uint8_t alarm[4];
};

// The microphone: whether it's sampling, at 8 kHz (or 11.025), its amplifier's gain, and the CPU's clock
// its samples have been taken up to
struct MapleMicrophone {
	uint8_t sampling, slow, gain, spare;
	uint64_t sampled;
};

struct MapleSocket {
	uint8_t device;  // MAPLE_EMPTY and the others
	uint8_t swap;    // the frames the frontend still leaves it empty, between two devices
	struct MapleVibration vibration;
	struct MapleVmu vmu;
	struct MapleMicrophone microphone;
};

// The most keys the keyboard keeps, in the order they went down; it sends 6
enum { MAPLE_KEYS_HELD = 16 };

// A port's device and its state.
struct MaplePort {
	uint8_t device;
	uint16_t buttons;            // MAPLE_A and the others, a 1 for each pressed
	uint8_t axis[MAPLE_AXES];    // FT0's A1-A6
	uint16_t directions;         // the fishing controller's stick as its directions (they have a margin)
	int16_t aimX, aimY;          // the gun: where it points in the 640 by 480 picture, -1 off the screen
	int32_t moveX, moveY, moveZ; // the mouse: how far it has moved since the console last read it
	uint8_t shift, leds;         // the keyboard: its shift keys (FT6's bits), and the lamps set
	uint8_t keyCount;            // its keys down, in the order they went down
	uint8_t keys[MAPLE_KEYS_HELD];
	struct MapleVibration vibration;  // the fishing controller's
	struct MapleSocket socket[MAPLE_SOCKETS];
};

struct Maple {
	struct MaplePort port[MAPLE_PORTS];
	uint8_t seized;  // the port that has the light gun's line (SDCKB), plus 1; 0 none
};
