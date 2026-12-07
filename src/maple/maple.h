/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The Maple bus: the four controller ports and what is plugged into them. For now each port has a
// standard controller or nothing; the memory card, the vibration pack and the other devices come
// later. maple.inc is the code: the DMA list Holly sends and the devices' replies.
//
// Written from Marcus Comstedt's Maple bus and controller pages (mc.pp.se/dc), KallistiOS's Maple
// driver (BSD-3-Clause: dc/maple.h, hardware/maple/) and, for a controller's identity, DreamPicoPort
// (MIT, a Maple device for real consoles); docs/OPEN.md 18 has the choices.

#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { MAPLE_PORTS = 4 };

// What a port has: nothing, or a standard controller
enum { MAPLE_NONE, MAPLE_CONTROLLER };

// A standard controller's buttons, a 1 for each pressed (the bus sends them inverted)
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
};

// A port's device and its state: the buttons pressed, the triggers (0 released to 255), the stick (0 to
// 255 each way, 128 centred) and the second stick, which the standard controller hasn't (128).
struct MaplePort {
	uint8_t device;
	uint16_t buttons;
	uint8_t rightTrigger, leftTrigger;
	uint8_t x, y, x2, y2;
};

struct Maple {
	struct MaplePort port[MAPLE_PORTS];
};
