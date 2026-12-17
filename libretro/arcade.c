/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "arcade.h"

#include "board/romset.h"
#include "files.h"
#include "vmu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif

// The set as loaded (its ROM stays with the machine while it runs) and its controls
static struct BoardImage set;
static bool loaded;
// The files kept for it: <saves>/arqDC/<the zip's name>.nvmem (the battery-backed RAM: a NAOMI's 32 KB,
// an Atomiswave's 128 KB), .eeprom (the main board's, the MIE's and the cartridge's, one after the
// other), .cards (the card reader/writers' two cards), .card (the player's magnetic card) and .hopper (a
// medal cabinet's hopper board's settings and counts, which its own battery keeps)
static char nvmemPath[4096], eepromPath[4096], cardsPath[4096], kartPath[4096], hopperPath[4096];
enum { HOPPER_KEPT = offsetof(struct Hopper, length) };
static uint8_t hopperSaved[HOPPER_KEPT];
static uint8_t nvmemSaved[DC_FLASH_SIZE];
static size_t nvmemSize;
// Saving: once what's kept has changed (dirty), when it has been quiet for 2 s, or 10 s after the first
// change kept no later (a game may keep its battery-backed RAM changing all the time)
static bool dirty;
static unsigned quiet, waiting;
// The rotary encoders' counts
static int32_t rotary[4];

enum { EEPROM_MAIN = 128, EEPROM_MIE = 128, EEPROM_CART = 132, EEPROM_FILE = EEPROM_MAIN + EEPROM_MIE + EEPROM_CART };

bool arcadeIsSet(const char* path) {
	return boardIsSet(path);
}

bool arcadeLoaded(void) {
	return loaded;
}

// The name a set's files take: the zip's, without the folder or the extension
static void setName(const char* path, char* name, size_t size) {
	const char* base = path;
	for (const char* c = path; *c; ++c) {
		if (*c == '/' || *c == '\\') {
			base = c + 1;
		}
	}
	snprintf(name, size, "%s", base);
	char* dot = strrchr(name, '.');
	if (dot && dot != name) {
		*dot = 0;
	}
}

static void loadSaved(struct DC* dc) {
	size_t size;
	uint8_t* data = nvmemPath[0] ? arqReadFile(nvmemPath, &size) : NULL;
	if (data && size == nvmemSize) {
		memcpy(dc->flash, data, size);
	}
	free(data);
	data = eepromPath[0] ? arqReadFile(eepromPath, &size) : NULL;
	if (data && size == EEPROM_FILE) {
		dcLoadEeprom(dc, 0, data, EEPROM_MAIN);
		dcLoadEeprom(dc, 1, data + EEPROM_MAIN, EEPROM_MIE);
		dcLoadEeprom(dc, 2, data + EEPROM_MAIN + EEPROM_MIE, EEPROM_CART);
	}
	free(data);
	data = cardsPath[0] ? arqReadFile(cardsPath, &size) : NULL;
	if (data && size == sizeof(dc->board.cards.data)) {
		memcpy(dc->board.cards.data, data, size);
	}
	free(data);
	data = kartPath[0] ? arqReadFile(kartPath, &size) : NULL;
	unsigned reader = set.controls == BOARD_CONTROLS_KART ? KART_CR1231R
	                : set.controls == BOARD_CONTROLS_DRIVE_CARDS ? KART_CRP1231BR : 0;
	dcSetKartCards(dc, reader, data && size == dcKartCardSize(reader) ? data : NULL);
	dcSetFloorMat(dc, set.controls == BOARD_CONTROLS_FLOOR_MAT);
	if (set.controls == BOARD_CONTROLS_MICROPHONE) {
		dcSetDevice(dc, 1, MAPLE_CONTROLLER);
		dcSetSocket(dc, 1, 0, MAPLE_MICROPHONE);
	}
	free(data);
	data = hopperPath[0] ? arqReadFile(hopperPath, &size) : NULL;
	if (data && size == HOPPER_KEPT) {
		memcpy(&dc->board.hopper, data, size);
		dc->board.hopper.started = 0;
	}
	free(data);
	memcpy(nvmemSaved, dc->flash, nvmemSize);
	memcpy(hopperSaved, &dc->board.hopper, HOPPER_KEPT);
}

bool arcadeOpen(struct DC* dc, const char* path, retro_environment_t environment, char* error, size_t errorSize) {
	const char* system = NULL;
	if (!environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system) || !system || !system[0]) {
		system = NULL;
	}
	if (!boardOpen(path, system, &set, error, errorSize)) {
		return false;
	}
	if (set.system != DC_SYSTEM_ATOMISWAVE && !set.mie) {
		snprintf(error, errorSize, "No MIE boot ROM (CRC 9B197E35) in the NAOMI BIOS's zip: MAME's naomi.zip has it.");
		boardClose(&set);
		return false;
	}
	dcSetSystem(dc, set.system);
	if (!dcLoadBios(dc, set.bios, set.biosSize)) {
		snprintf(error, errorSize, "The set's BIOS isn't the size the board takes.");
		boardClose(&set);
		return false;
	}
	dcInsertCart(dc, set.rom, (uint32_t) set.romSize, set.board, set.key, set.id, set.mie);
	dcSetEncoderBoard(dc, set.controls == BOARD_CONTROLS_ROTARY ? MIE_ENCODERS
	                      : set.controls == BOARD_CONTROLS_TURNTABLE ? MIE_TURNTABLES : 0);
	if (set.eeprom && set.eepromSize == EEPROM_MAIN) {
		// MAME's file is big-endian words
		uint8_t e[EEPROM_MAIN];
		for (unsigned i = 0; i < EEPROM_MAIN; i += 2) {
			e[i] = set.eeprom[i + 1];
			e[i + 1] = set.eeprom[i];
		}
		dcLoadEeprom(dc, 0, e, sizeof(e));
	}
	if (set.bdEeprom) {
		dcLoadEeprom(dc, 2, set.bdEeprom, set.bdEepromSize);
	}
	nvmemSize = set.system == DC_SYSTEM_ATOMISWAVE ? DC_FLASH_SIZE : 0x8000;
	nvmemPath[0] = eepromPath[0] = cardsPath[0] = kartPath[0] = hopperPath[0] = 0;
	const char* saves = NULL;
	if (environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saves) && saves && saves[0]) {
		char name[512], folder[4096];
		setName(path, name, sizeof(name));
		snprintf(folder, sizeof(folder), "%s/arqDC", saves);
#ifdef _WIN32
		_mkdir(folder);
#else
		mkdir(folder, 0755);
#endif
		snprintf(nvmemPath, sizeof(nvmemPath), "%s/arqDC/%s.nvmem", saves, name);
		snprintf(eepromPath, sizeof(eepromPath), "%s/arqDC/%s.eeprom", saves, name);
		snprintf(cardsPath, sizeof(cardsPath), "%s/arqDC/%s.cards", saves, name);
		snprintf(kartPath, sizeof(kartPath), "%s/arqDC/%s.card", saves, name);
		snprintf(hopperPath, sizeof(hopperPath), "%s/arqDC/%s.hopper", saves, name);
	}
	loadSaved(dc);
	memset(rotary, 0, sizeof(rotary));
	dirty = false;
	quiet = waiting = 0;
	loaded = true;
	return true;
}

void arcadeClose(void) {
	if (loaded) {
		boardClose(&set);
		loaded = false;
	}
}

void arcadeSave(struct DC* dc, bool now) {
	if (!loaded) {
		return;
	}
	bool main, mie, cart;
	dcEeprom(dc, 0, &main);
	dcEeprom(dc, 1, &mie);
	dcEeprom(dc, 2, &cart);
	bool cards = dc->board.cards.changed, kart;
	dc->board.cards.changed = 0;
	const uint8_t* card = dcKartCard(dc, &kart);
	if (kart && card && kartPath[0]) {
		vmuWriteWhole(kartPath, card, dcKartCardSize(dc->board.kart.present));  // (at once: just written)
	}
	bool hopper = memcmp(hopperSaved, &dc->board.hopper, HOPPER_KEPT) != 0;
	if (main || mie || cart || cards || hopper || memcmp(nvmemSaved, dc->flash, nvmemSize)) {
		waiting = dirty ? waiting : 0;
		dirty = true;
		quiet = 0;
		memcpy(nvmemSaved, dc->flash, nvmemSize);
		memcpy(hopperSaved, &dc->board.hopper, HOPPER_KEPT);
	} else if (dirty) {
		++quiet;
	}
	waiting += dirty;
	if (!dirty || !(now || quiet >= 120 || waiting >= 600) || !nvmemPath[0]) {
		return;
	}
	dirty = false;
	uint8_t e[EEPROM_FILE];
	memcpy(e, dcEeprom(dc, 0, NULL), EEPROM_MAIN);
	memcpy(e + EEPROM_MAIN, dcEeprom(dc, 1, NULL), EEPROM_MIE);
	memcpy(e + EEPROM_MAIN + EEPROM_MIE, dcEeprom(dc, 2, NULL), EEPROM_CART);
	vmuWriteWhole(nvmemPath, nvmemSaved, nvmemSize);
	vmuWriteWhole(eepromPath, e, sizeof(e));
	if (dc->board.cards.present) {
		vmuWriteWhole(cardsPath, &dc->board.cards.data[0][0], sizeof(dc->board.cards.data));
	}
	if (dc->board.hopper.kind) {
		vmuWriteWhole(hopperPath, hopperSaved, HOPPER_KEPT);
	}
}

// ---- The controls

// The JVS switches of a player (src/board/mie.c sends them high byte first): Start, Service, the stick's
// four ways, then six buttons
enum {
	JVS_START = 0x8000, JVS_SERVICE = 0x4000, JVS_UP = 0x2000, JVS_DOWN = 0x1000, JVS_LEFT = 0x0800, JVS_RIGHT = 0x0400,
	JVS_B1 = 0x0200, JVS_B2 = 0x0100, JVS_B3 = 0x0080, JVS_B4 = 0x0040, JVS_B5 = 0x0020, JVS_B6 = 0x0010,
	JVS_TEST = 0x80,  // the system byte's
};

static bool held(retro_input_state_t state, unsigned port, unsigned id) {
	return state(port, RETRO_DEVICE_JOYPAD, 0, id) != 0;
}

// An axis (-32768 to 32767) as the board's 16-bit channel, H'8000 centred
static uint16_t channel(int v) {
	return (uint16_t) (v + 0x8000);
}

// A trigger, 0 released to H'FFFF: analogue where the frontend has it, else all or nothing
static uint16_t pedal(retro_input_state_t state, unsigned port, unsigned id) {
	int v = state(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, id);
	if (v <= 0 && held(state, port, id)) {
		v = 0x7FFF;
	}
	return (uint16_t) (v <= 0 ? 0 : v * 2 + 1);
}

void arcadeRead(struct DC* dc, retro_input_state_t state) {
	if (!loaded) {
		return;
	}
	// Select puts a coin in the port's slot
	uint8_t coins = 0;
	for (unsigned p = 0; p < 4; ++p) {
		coins |= held(state, p, RETRO_DEVICE_ID_JOYPAD_SELECT) ? (uint8_t) (1u << p) : 0;
	}
	if (set.system == DC_SYSTEM_ATOMISWAVE) {
		dc->coins = coins;
		return;
	}
	struct ArcadeInputs* in = &dc->arcadeIn;
	in->coins = coins;
	// L3 the test button, R3 the service button (the board's and the I/O board's)
	in->test = held(state, 0, RETRO_DEVICE_ID_JOYPAD_L3);
	in->service = held(state, 0, RETRO_DEVICE_ID_JOYPAD_R3);
	in->system = in->test ? JVS_TEST : 0;
	static const struct { unsigned id; uint16_t bit; } map[] = {
		{ RETRO_DEVICE_ID_JOYPAD_START, JVS_START }, { RETRO_DEVICE_ID_JOYPAD_UP, JVS_UP }, { RETRO_DEVICE_ID_JOYPAD_DOWN, JVS_DOWN },
		{ RETRO_DEVICE_ID_JOYPAD_LEFT, JVS_LEFT }, { RETRO_DEVICE_ID_JOYPAD_RIGHT, JVS_RIGHT }, { RETRO_DEVICE_ID_JOYPAD_B, JVS_B1 },
		{ RETRO_DEVICE_ID_JOYPAD_A, JVS_B2 }, { RETRO_DEVICE_ID_JOYPAD_Y, JVS_B3 }, { RETRO_DEVICE_ID_JOYPAD_X, JVS_B4 },
		{ RETRO_DEVICE_ID_JOYPAD_L, JVS_B5 }, { RETRO_DEVICE_ID_JOYPAD_R, JVS_B6 }, { RETRO_DEVICE_ID_JOYPAD_R3, JVS_SERVICE },
	};
	const unsigned L = RETRO_DEVICE_INDEX_ANALOG_LEFT, R = RETRO_DEVICE_INDEX_ANALOG_RIGHT;
	for (unsigned p = 0; p < 4; ++p) {
		uint16_t v = 0;
		for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); ++i) {
			v |= held(state, p, map[i].id) ? map[i].bit : 0;
		}
		// the left stick past half way as the stick too
		int x = state(p, RETRO_DEVICE_ANALOG, L, RETRO_DEVICE_ID_ANALOG_X), y = state(p, RETRO_DEVICE_ANALOG, L, RETRO_DEVICE_ID_ANALOG_Y);
		v |= (y < -0x4000 ? JVS_UP : 0) | (y > 0x4000 ? JVS_DOWN : 0) | (x < -0x4000 ? JVS_LEFT : 0) | (x > 0x4000 ? JVS_RIGHT : 0);
		in->players[p] = v;
	}
	if (set.analog) {
		// each channel as MAME's ports have it: a wheel or a stick's axis the player's left stick, a
		// rudder the right stick's x, the accelerator R2 and the brake L2, a gun where it points
		for (unsigned c = 0; c < 8; ++c) {
			uint8_t a = (uint8_t) (set.analog >> (8 * c));
			unsigned p = a & BOARD_ANALOG_P2 ? 1 : 0;
			int v = 0;
			switch (a & BOARD_ANALOG_KIND) {
			case BOARD_ANALOG_WHEEL:
			case BOARD_ANALOG_X: v = state(p, RETRO_DEVICE_ANALOG, L, RETRO_DEVICE_ID_ANALOG_X); break;
			case BOARD_ANALOG_Y: v = state(p, RETRO_DEVICE_ANALOG, L, RETRO_DEVICE_ID_ANALOG_Y); break;
			case BOARD_ANALOG_Z: v = state(p, RETRO_DEVICE_ANALOG, R, RETRO_DEVICE_ID_ANALOG_X); break;
			case BOARD_ANALOG_ACCEL: v = pedal(state, p, RETRO_DEVICE_ID_JOYPAD_R2) >> 1; break;
			case BOARD_ANALOG_BRAKE: v = pedal(state, p, RETRO_DEVICE_ID_JOYPAD_L2) >> 1; break;
			case BOARD_ANALOG_GUN_X: v = state(p, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X); break;
			case BOARD_ANALOG_GUN_Y: v = state(p, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y); break;
			}
			in->analog[c] = a ? boardAnalog(a, v) : 0x8000;
		}
	} else if (set.controls == BOARD_CONTROLS_WHEEL) {
		// the wheel the left stick, the accelerator R2 and the brake L2
		in->analog[0] = channel(state(0, RETRO_DEVICE_ANALOG, L, RETRO_DEVICE_ID_ANALOG_X));
		in->analog[1] = pedal(state, 0, RETRO_DEVICE_ID_JOYPAD_R2);
		in->analog[2] = pedal(state, 0, RETRO_DEVICE_ID_JOYPAD_L2);
		for (unsigned c = 3; c < 8; ++c) {
			in->analog[c] = 0x8000;
		}
	} else {
		// without MAME's word: each of the first two players' sticks, left x and y, right x and y
		for (unsigned p = 0; p < 2; ++p) {
			in->analog[4 * p + 0] = channel(state(p, RETRO_DEVICE_ANALOG, L, RETRO_DEVICE_ID_ANALOG_X));
			in->analog[4 * p + 1] = channel(state(p, RETRO_DEVICE_ANALOG, L, RETRO_DEVICE_ID_ANALOG_Y));
			in->analog[4 * p + 2] = channel(state(p, RETRO_DEVICE_ANALOG, R, RETRO_DEVICE_ID_ANALOG_X));
			in->analog[4 * p + 3] = channel(state(p, RETRO_DEVICE_ANALOG, R, RETRO_DEVICE_ID_ANALOG_Y));
		}
	}
	if (set.controls == BOARD_CONTROLS_ROTARY || set.controls == BOARD_CONTROLS_TURNTABLE) {
		// the encoders: the mouse's movement, or the right stick turning them (the first two), and
		// the left stick's y the third
		int mx = state(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X), my = state(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
		int rx = state(0, RETRO_DEVICE_ANALOG, R, RETRO_DEVICE_ID_ANALOG_X), ry = state(0, RETRO_DEVICE_ANALOG, R, RETRO_DEVICE_ID_ANALOG_Y);
		int ly = state(0, RETRO_DEVICE_ANALOG, L, RETRO_DEVICE_ID_ANALOG_Y);
		rotary[0] += 3 * mx + rx / 2048;
		rotary[1] -= 3 * my + ry / 2048;
		rotary[2] -= ly / 2048;
		for (unsigned c = 0; c < 4; ++c) {
			in->rotary[c] = (int16_t) rotary[c];
		}
	}
}

void arcadeDescribe(retro_environment_t environment) {
#define J(port, id, name) { port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_##id, name }
#define A(port, index, id, name) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_##index, RETRO_DEVICE_ID_ANALOG_##id, name }
#define PORT(p) \
	J(p, UP, "Up"), J(p, DOWN, "Down"), J(p, LEFT, "Left"), J(p, RIGHT, "Right"), J(p, B, "Button 1"), J(p, A, "Button 2"), \
	J(p, Y, "Button 3"), J(p, X, "Button 4"), J(p, L, "Button 5"), J(p, R, "Button 6"), J(p, START, "Start"), J(p, SELECT, "Coin"), \
	J(p, L2, "Brake (Wheel)"), J(p, R2, "Accelerator (Wheel)"), J(p, L3, "Test"), J(p, R3, "Service"), \
	A(p, LEFT, X, "Stick X, Wheel"), A(p, LEFT, Y, "Stick Y"), A(p, RIGHT, X, "Right Stick X, Dial X"), A(p, RIGHT, Y, "Right Stick Y, Dial Y")
	static const struct retro_input_descriptor descriptors[] = { PORT(0), PORT(1), PORT(2), PORT(3), { 0, 0, 0, 0, NULL } };
#undef PORT
#undef A
#undef J
	environment(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void*) descriptors);
}
