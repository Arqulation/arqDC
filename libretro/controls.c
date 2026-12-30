/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "controls.h"
#include "osk.h"

#include <stdlib.h>
#include <string.h>

// The frontend's controllers as the Maple devices (src/maple/maple.h has what each sends). A RetroPad
// stands in for each pad, stick and wheel, with its buttons where they sit on the Dreamcast's controller:
// the bottom face button is A, the right one B, the left one X and the top one Y. The light gun, the
// mouse and the keyboard are the frontend's own.

#define DEVICE_ARCADE_STICK RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 0)
#define DEVICE_TWIN_STICK RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 1)
#define DEVICE_RACING RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 0)
#define DEVICE_RACING_PEDALS RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 1)
#define DEVICE_FISHING RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 2)
#define DEVICE_GUN RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_LIGHTGUN, 0)
#define DEVICE_MOUSE RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_MOUSE, 0)
#define DEVICE_KEYBOARD RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_KEYBOARD, 0)

// What each port has: a controller in the first until the frontend says otherwise
static unsigned portDevice[MAPLE_PORTS] = { MAPLE_CONTROLLER, MAPLE_NONE, MAPLE_NONE, MAPLE_NONE };

static struct retro_rumble_interface rumble;
static unsigned shaking[MAPLE_PORTS];

void controlsEnvironment(retro_environment_t environment) {
	static const struct retro_controller_description devices[] = {
		{ "Controller", RETRO_DEVICE_JOYPAD },
		{ "Arcade Stick", DEVICE_ARCADE_STICK },
		{ "Twin Stick", DEVICE_TWIN_STICK },
		{ "Racing Controller", DEVICE_RACING },
		{ "Racing Controller with Pedals", DEVICE_RACING_PEDALS },
		{ "Fishing Controller", DEVICE_FISHING },
		{ "Light Gun", DEVICE_GUN },
		{ "Mouse", DEVICE_MOUSE },
		{ "Keyboard", DEVICE_KEYBOARD },
		{ "None", RETRO_DEVICE_NONE },
	};
	static struct retro_controller_info ports[MAPLE_PORTS + 1];
	for (unsigned i = 0; i < MAPLE_PORTS; ++i) {
		ports[i] = (struct retro_controller_info) { devices, sizeof(devices) / sizeof(devices[0]) };
	}
	environment(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, ports);
	// Every RetroPad input any of the pads, sticks and wheels reads, named for the controller (and where
	// another device gives it its own use, that too), so that the frontend can remap them
#define J(port, id, name) { port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_##id, name }
#define A(port, index, id, name) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_##index, RETRO_DEVICE_ID_ANALOG_##id, name }
#define PORT(p) \
	J(p, UP, "D-Pad Up"), J(p, DOWN, "D-Pad Down"), J(p, LEFT, "D-Pad Left"), J(p, RIGHT, "D-Pad Right"), \
	J(p, B, "A"), J(p, A, "B"), J(p, Y, "X"), J(p, X, "Y"), J(p, START, "Start"), \
	J(p, L2, "L Trigger"), J(p, R2, "R Trigger"), { p, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, RETRO_DEVICE_ID_JOYPAD_L2, "L Trigger" }, \
	{ p, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, RETRO_DEVICE_ID_JOYPAD_R2, "R Trigger" }, \
	J(p, L, "Z (Arcade Stick), Left Lever (Wheel)"), J(p, R, "C (Arcade Stick), Right Lever (Wheel)"), \
	J(p, SELECT, p ? "D (Twin Stick)" : "On-Screen Keyboard, D (Twin Stick)"), \
	A(p, LEFT, X, "Analog X"), A(p, LEFT, Y, "Analog Y"), \
	A(p, RIGHT, X, "Right Lever X (Twin Stick), Tilt X (Fishing)"), \
	A(p, RIGHT, Y, "Right Lever Y (Twin Stick), Tilt Y (Fishing)")
	static const struct retro_input_descriptor descriptors[] = { PORT(0), PORT(1), PORT(2), PORT(3), { 0, 0, 0, 0, NULL } };
#undef PORT
#undef A
#undef J
	environment(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void*) descriptors);
}

// The Maple device for libretro's: its subclasses, or for a plain one the nearest
static unsigned mapleDevice(unsigned device) {
	switch (device) {
	case RETRO_DEVICE_JOYPAD:
	case RETRO_DEVICE_ANALOG:
		return MAPLE_CONTROLLER;
	case DEVICE_ARCADE_STICK:
		return MAPLE_ARCADE_STICK;
	case DEVICE_TWIN_STICK:
		return MAPLE_TWIN_STICK;
	case DEVICE_RACING:
		return MAPLE_RACING;
	case DEVICE_RACING_PEDALS:
		return MAPLE_RACING_PEDALS;
	case DEVICE_FISHING:
		return MAPLE_FISHING;
	case DEVICE_GUN:
	case RETRO_DEVICE_LIGHTGUN:
		return MAPLE_GUN;
	case DEVICE_MOUSE:
	case RETRO_DEVICE_MOUSE:
		return MAPLE_MOUSE;
	case DEVICE_KEYBOARD:
	case RETRO_DEVICE_KEYBOARD:
		return MAPLE_KEYBOARD;
	default:
		return MAPLE_NONE;
	}
}

// ---- The on-screen keyboard: it types on the first port's keyboard, from the pad in port A

static bool screenKeyboard;

static int typedPort(void) {
	for (int port = 0; port < MAPLE_PORTS; ++port) {
		if (portDevice[port] == MAPLE_KEYBOARD) {
			return port;
		}
	}
	return -1;
}

static void offerKeyboard(void) {
	static const struct OskPage* const pages[] = { &oskPcKeyboard, &oskPcNumbers };
	oskUse(pages, screenKeyboard && typedPort() >= 0 ? 2 : 0);
}

void controlsScreenKeyboard(bool wanted, bool buttons) {
	screenKeyboard = wanted;
	offerKeyboard();
	oskPadThumbs(buttons);
}

void controlsSetDevice(struct DC* dc, unsigned port, unsigned device) {
	if (port < MAPLE_PORTS) {
		portDevice[port] = mapleDevice(device);
		offerKeyboard();
		if (dc) {
			dcSetDevice(dc, port, portDevice[port]);
		}
	}
}

void controlsStart(struct DC* dc, retro_environment_t environment) {
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		dcSetDevice(dc, port, portDevice[port]);
		shaking[port] = 0;
	}
	if (!environment(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble)) {
		rumble.set_rumble_state = NULL;
	}
}

// ---- The pads, sticks and wheels

struct Button {
	unsigned id;
	uint16_t button;
};

static uint16_t buttons(retro_input_state_t state, unsigned port, const struct Button* map, size_t count) {
	uint16_t pressed = 0;
	for (size_t i = 0; i < count; ++i) {
		if (state(port, RETRO_DEVICE_JOYPAD, 0, map[i].id)) {
			pressed |= map[i].button;
		}
	}
	return pressed;
}

// The D-pad as four buttons, up the first (then down, left and right: the order of FT0's bits)
static uint16_t pad(retro_input_state_t state, unsigned port, uint16_t up) {
	static const unsigned ids[4] = { RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_RIGHT };
	uint16_t pressed = 0;
	for (unsigned i = 0; i < 4; ++i) {
		if (state(port, RETRO_DEVICE_JOYPAD, 0, ids[i])) {
			pressed |= (uint16_t) (up << i);
		}
	}
	return pressed;
}

// A stick (libretro's left or right) as four buttons as pad's, each on past half way
static uint16_t lever(retro_input_state_t state, unsigned port, unsigned index, uint16_t up) {
	int x = state(port, RETRO_DEVICE_ANALOG, index, RETRO_DEVICE_ID_ANALOG_X);
	int y = state(port, RETRO_DEVICE_ANALOG, index, RETRO_DEVICE_ID_ANALOG_Y);
	return (uint16_t) ((y < -0x4000 ? up : 0) | (y > 0x4000 ? up << 1 : 0) | (x < -0x4000 ? up << 2 : 0) | (x > 0x4000 ? up << 3 : 0));
}

// A stick's axis as a byte, 128 centred
static uint8_t stick(retro_input_state_t state, unsigned port, unsigned index, unsigned id) {
	int v = state(port, RETRO_DEVICE_ANALOG, index, id);
	return (uint8_t) ((v >> 8) + 128);
}

// A trigger, 0 released to 255: analogue where the frontend has it, else all or nothing
static uint8_t trigger(retro_input_state_t state, unsigned port, unsigned id) {
	int v = state(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, id);
	if (v <= 0 && state(port, RETRO_DEVICE_JOYPAD, 0, id)) {
		v = 0x7FFF;
	}
	return (uint8_t) (v <= 0 ? 0 : v >> 7);
}

// A button as a lever: all the way or not at all
static uint8_t full(retro_input_state_t state, unsigned port, unsigned id) {
	return state(port, RETRO_DEVICE_JOYPAD, 0, id) ? 255 : 0;
}

// The face buttons, as the controller's sit, and Start
#define FACE \
	{ RETRO_DEVICE_ID_JOYPAD_B, MAPLE_A }, { RETRO_DEVICE_ID_JOYPAD_A, MAPLE_B }, { RETRO_DEVICE_ID_JOYPAD_Y, MAPLE_X }, \
	{ RETRO_DEVICE_ID_JOYPAD_X, MAPLE_Y }, { RETRO_DEVICE_ID_JOYPAD_START, MAPLE_START }

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static void readPad(struct DC* dc, retro_input_state_t state, unsigned port, unsigned device) {
	const unsigned L = RETRO_DEVICE_INDEX_ANALOG_LEFT, R = RETRO_DEVICE_INDEX_ANALOG_RIGHT;
	switch (device) {
	case MAPLE_CONTROLLER: {
		// the D-pad, L2 and R2 the triggers, the left stick the stick
		static const struct Button map[] = { FACE };
		dcSetController(dc, port, buttons(state, port, map, COUNT(map)) | pad(state, port, MAPLE_UP),
			trigger(state, port, RETRO_DEVICE_ID_JOYPAD_R2), trigger(state, port, RETRO_DEVICE_ID_JOYPAD_L2),
			stick(state, port, L, RETRO_DEVICE_ID_ANALOG_X), stick(state, port, L, RETRO_DEVICE_ID_ANALOG_Y));
		break;
	}
	case MAPLE_ARCADE_STICK: {
		// A, B and C along the bottom (the RetroPad's B, A and R), X, Y and Z along the top (its Y, X
		// and L); the D-pad or the left stick the stick
		static const struct Button map[] = { FACE, { RETRO_DEVICE_ID_JOYPAD_R, MAPLE_C }, { RETRO_DEVICE_ID_JOYPAD_L, MAPLE_Z } };
		dcSetButtons(dc, port, buttons(state, port, map, COUNT(map)) | pad(state, port, MAPLE_UP) | lever(state, port, L, MAPLE_UP));
		break;
	}
	case MAPLE_TWIN_STICK: {
		// The left lever the D-pad or the left stick, the right lever the right stick; D is Select
		static const struct Button map[] = { FACE, { RETRO_DEVICE_ID_JOYPAD_SELECT, MAPLE_D } };
		dcSetButtons(dc, port, buttons(state, port, map, COUNT(map)) | pad(state, port, MAPLE_UP) | lever(state, port, L, MAPLE_UP) |
			lever(state, port, R, MAPLE_UP2));
		break;
	}
	case MAPLE_RACING:
	case MAPLE_RACING_PEDALS: {
		// The wheel the left stick, its up and down buttons the D-pad's (left and right go with the
		// wheel). Without the pedals R2 and L2 are the right and left levers; with them they are the
		// accelerator and the brake, and the levers R and L.
		static const struct Button map[] = {
			{ RETRO_DEVICE_ID_JOYPAD_B, MAPLE_A }, { RETRO_DEVICE_ID_JOYPAD_A, MAPLE_B }, { RETRO_DEVICE_ID_JOYPAD_START, MAPLE_START },
			{ RETRO_DEVICE_ID_JOYPAD_UP, MAPLE_UP }, { RETRO_DEVICE_ID_JOYPAD_DOWN, MAPLE_DOWN },
		};
		dcSetButtons(dc, port, buttons(state, port, map, COUNT(map)));
		dcSetAxis(dc, port, MAPLE_A3, stick(state, port, L, RETRO_DEVICE_ID_ANALOG_X));
		if (device == MAPLE_RACING) {
			dcSetAxis(dc, port, MAPLE_A1, trigger(state, port, RETRO_DEVICE_ID_JOYPAD_R2));
			dcSetAxis(dc, port, MAPLE_A2, trigger(state, port, RETRO_DEVICE_ID_JOYPAD_L2));
		} else {
			dcSetAxis(dc, port, MAPLE_A1, full(state, port, RETRO_DEVICE_ID_JOYPAD_R));
			dcSetAxis(dc, port, MAPLE_A2, full(state, port, RETRO_DEVICE_ID_JOYPAD_L));
			dcSetAxis(dc, port, MAPLE_A5, trigger(state, port, RETRO_DEVICE_ID_JOYPAD_R2));
			dcSetAxis(dc, port, MAPLE_A6, trigger(state, port, RETRO_DEVICE_ID_JOYPAD_L2));
		}
		break;
	}
	case MAPLE_FISHING: {
		// The stick the left stick (the D-pad pushes it all the way), the reel's speed R2, the tilt
		// sensor's x and y the right stick and its z L2 (from its home, H'80, to a firm pull, H'F0)
		static const struct Button map[] = { FACE };
		dcSetButtons(dc, port, buttons(state, port, map, COUNT(map)));
		uint16_t d = pad(state, port, MAPLE_UP);
		uint8_t x = d & MAPLE_LEFT ? 0 : d & MAPLE_RIGHT ? 255 : stick(state, port, L, RETRO_DEVICE_ID_ANALOG_X);
		uint8_t y = d & MAPLE_UP ? 0 : d & MAPLE_DOWN ? 255 : stick(state, port, L, RETRO_DEVICE_ID_ANALOG_Y);
		dcSetAxis(dc, port, MAPLE_A3, x);
		dcSetAxis(dc, port, MAPLE_A4, y);
		dcSetAxis(dc, port, MAPLE_A1, trigger(state, port, RETRO_DEVICE_ID_JOYPAD_R2));
		dcSetAxis(dc, port, MAPLE_A2, (uint8_t) (0x80 + trigger(state, port, RETRO_DEVICE_ID_JOYPAD_L2) * 0x70 / 255));
		dcSetAxis(dc, port, MAPLE_A5, stick(state, port, R, RETRO_DEVICE_ID_ANALOG_X));
		dcSetAxis(dc, port, MAPLE_A6, stick(state, port, R, RETRO_DEVICE_ID_ANALOG_Y));
		break;
	}
	}
}

// ---- The gun, the mouse and the keyboard

// The gun: where the frontend's points in the picture (the part shown of the frame's width), its
// trigger A, its other button the frontend's Aux A, Start, and the D-pad on its back. A reload is the
// trigger pulled off the screen.
static void readGun(struct DC* dc, retro_input_state_t state, unsigned port, double shown) {
	int sx = state(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X);
	int sy = state(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y);
	bool reload = state(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_RELOAD) != 0;
	bool off = reload || state(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN);
	static const struct { unsigned id; uint16_t button; } map[] = {
		{ RETRO_DEVICE_ID_LIGHTGUN_TRIGGER, MAPLE_A }, { RETRO_DEVICE_ID_LIGHTGUN_AUX_A, MAPLE_B },
		{ RETRO_DEVICE_ID_LIGHTGUN_START, MAPLE_START }, { RETRO_DEVICE_ID_LIGHTGUN_DPAD_UP, MAPLE_UP },
		{ RETRO_DEVICE_ID_LIGHTGUN_DPAD_DOWN, MAPLE_DOWN }, { RETRO_DEVICE_ID_LIGHTGUN_DPAD_LEFT, MAPLE_LEFT },
		{ RETRO_DEVICE_ID_LIGHTGUN_DPAD_RIGHT, MAPLE_RIGHT },
	};
	uint16_t pressed = reload ? MAPLE_A : 0;
	for (size_t i = 0; i < COUNT(map); ++i) {
		if (state(port, RETRO_DEVICE_LIGHTGUN, 0, map[i].id)) {
			pressed |= map[i].button;
		}
	}
	dcSetButtons(dc, port, pressed);
	double x = (sx + 0x7FFF) / 65534.0 / shown, y = (sy + 0x7FFF) / 65534.0;
	if (off || x < 0 || x >= 1 || y < 0 || y >= 1) {
		dcSetGun(dc, port, -1, -1);
	} else {
		dcSetGun(dc, port, (int) (x * 640), (int) (y * 480));
	}
}

// The mouse: its movement, its wheel (toward the player a notch down), and its left, right and wheel
// buttons A, B and Start
static void readMouse(struct DC* dc, retro_input_state_t state, unsigned port) {
	int dx = state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
	int dy = state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
	int dz = (state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_WHEELDOWN) != 0) - (state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_WHEELUP) != 0);
	dcMoveMouse(dc, port, dx, dy, dz);
	uint16_t pressed = (state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_LEFT) ? MAPLE_A : 0) |
		(state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_RIGHT) ? MAPLE_B : 0) |
		(state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_MIDDLE) ? MAPLE_START : 0);
	dcSetButtons(dc, port, pressed);
}

// The keyboard's keys as FT6's scan codes (its figures 4-9 to 4-11; the US 104-key keyboard's S3 is the
// frontend's Menu key)
static const struct {
	unsigned short key;
	uint8_t code;
} keys[] = {
	{ RETROK_a, 0x04 }, { RETROK_b, 0x05 }, { RETROK_c, 0x06 }, { RETROK_d, 0x07 }, { RETROK_e, 0x08 }, { RETROK_f, 0x09 },
	{ RETROK_g, 0x0A }, { RETROK_h, 0x0B }, { RETROK_i, 0x0C }, { RETROK_j, 0x0D }, { RETROK_k, 0x0E }, { RETROK_l, 0x0F },
	{ RETROK_m, 0x10 }, { RETROK_n, 0x11 }, { RETROK_o, 0x12 }, { RETROK_p, 0x13 }, { RETROK_q, 0x14 }, { RETROK_r, 0x15 },
	{ RETROK_s, 0x16 }, { RETROK_t, 0x17 }, { RETROK_u, 0x18 }, { RETROK_v, 0x19 }, { RETROK_w, 0x1A }, { RETROK_x, 0x1B },
	{ RETROK_y, 0x1C }, { RETROK_z, 0x1D }, { RETROK_1, 0x1E }, { RETROK_2, 0x1F }, { RETROK_3, 0x20 }, { RETROK_4, 0x21 },
	{ RETROK_5, 0x22 }, { RETROK_6, 0x23 }, { RETROK_7, 0x24 }, { RETROK_8, 0x25 }, { RETROK_9, 0x26 }, { RETROK_0, 0x27 },
	{ RETROK_RETURN, 0x28 }, { RETROK_ESCAPE, 0x29 }, { RETROK_BACKSPACE, 0x2A }, { RETROK_TAB, 0x2B }, { RETROK_SPACE, 0x2C },
	{ RETROK_MINUS, 0x2D }, { RETROK_EQUALS, 0x2E }, { RETROK_LEFTBRACKET, 0x2F }, { RETROK_RIGHTBRACKET, 0x30 },
	{ RETROK_BACKSLASH, 0x31 }, { RETROK_SEMICOLON, 0x33 }, { RETROK_QUOTE, 0x34 }, { RETROK_BACKQUOTE, 0x35 },
	{ RETROK_COMMA, 0x36 }, { RETROK_PERIOD, 0x37 }, { RETROK_SLASH, 0x38 }, { RETROK_CAPSLOCK, 0x39 },
	{ RETROK_F1, 0x3A }, { RETROK_F2, 0x3B }, { RETROK_F3, 0x3C }, { RETROK_F4, 0x3D }, { RETROK_F5, 0x3E }, { RETROK_F6, 0x3F },
	{ RETROK_F7, 0x40 }, { RETROK_F8, 0x41 }, { RETROK_F9, 0x42 }, { RETROK_F10, 0x43 }, { RETROK_F11, 0x44 }, { RETROK_F12, 0x45 },
	{ RETROK_PRINT, 0x46 }, { RETROK_SCROLLOCK, 0x47 }, { RETROK_PAUSE, 0x48 }, { RETROK_INSERT, 0x49 }, { RETROK_HOME, 0x4A },
	{ RETROK_PAGEUP, 0x4B }, { RETROK_DELETE, 0x4C }, { RETROK_END, 0x4D }, { RETROK_PAGEDOWN, 0x4E },
	// the arrows, as the USB keyboards' order has them (the figure's own arrows didn't survive)
	{ RETROK_RIGHT, 0x4F }, { RETROK_LEFT, 0x50 }, { RETROK_DOWN, 0x51 }, { RETROK_UP, 0x52 },
	{ RETROK_NUMLOCK, 0x53 }, { RETROK_KP_DIVIDE, 0x54 }, { RETROK_KP_MULTIPLY, 0x55 }, { RETROK_KP_MINUS, 0x56 },
	{ RETROK_KP_PLUS, 0x57 }, { RETROK_KP_ENTER, 0x58 }, { RETROK_KP1, 0x59 }, { RETROK_KP2, 0x5A }, { RETROK_KP3, 0x5B },
	{ RETROK_KP4, 0x5C }, { RETROK_KP5, 0x5D }, { RETROK_KP6, 0x5E }, { RETROK_KP7, 0x5F }, { RETROK_KP8, 0x60 },
	{ RETROK_KP9, 0x61 }, { RETROK_KP0, 0x62 }, { RETROK_KP_PERIOD, 0x63 }, { RETROK_MENU, 0x65 },
};

// The shift keys, as FT6's first byte has them
static const unsigned short shiftKeys[8] = {
	RETROK_LCTRL, RETROK_LSHIFT, RETROK_LALT, RETROK_LSUPER, RETROK_RCTRL, RETROK_RSHIFT, RETROK_RALT, RETROK_RSUPER,
};

// typed: the on-screen keyboard's keys are this one's too
static void readKeyboard(struct DC* dc, retro_input_state_t state, unsigned port, bool typed) {
	uint8_t shift = 0;
	for (unsigned i = 0; i < 8; ++i) {
		if (state(port, RETRO_DEVICE_KEYBOARD, 0, shiftKeys[i]) || (typed && oskHeld(OSK_PC, shiftKeys[i]))) {
			shift |= (uint8_t) (1 << i);
		}
	}
	uint8_t down[MAPLE_KEYS_HELD];
	unsigned count = 0;
	for (size_t i = 0; i < COUNT(keys) && count < MAPLE_KEYS_HELD; ++i) {
		if (state(port, RETRO_DEVICE_KEYBOARD, 0, keys[i].key) || (typed && oskHeld(OSK_PC, keys[i].key))) {
			down[count++] = keys[i].code;
		}
	}
	dcSetKeys(dc, port, shift, down, count);
}

// Nothing pressed or pointed at
static int16_t idle(unsigned port, unsigned device, unsigned index, unsigned id) {
	(void) port;
	(void) device;
	(void) index;
	(void) id;
	return 0;
}

void controlsRead(struct DC* dc, retro_input_state_t frontend, double shown) {
	int typed = oskHas() ? typedPort() : -1;
	if (typed >= 0) {
		// Select opens it, or L3 where Select is the twin stick's D
		unsigned opens = portDevice[0] == MAPLE_TWIN_STICK ? RETRO_DEVICE_ID_JOYPAD_L3 : RETRO_DEVICE_ID_JOYPAD_SELECT;
		oskUpdate(oskButtons(frontend, 0, frontend(0, RETRO_DEVICE_JOYPAD, 0, opens)));
	}
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		// (touches on the keys aren't a gun's or a mouse's either)
		bool pointed = portDevice[port] == MAPLE_GUN || portDevice[port] == MAPLE_MOUSE;
		retro_input_state_t state = oskTakesPad() && portDevice[port] != MAPLE_KEYBOARD && (!port || pointed) ? idle : frontend;
		switch (portDevice[port]) {
		case MAPLE_NONE:
			break;
		case MAPLE_GUN:
			readGun(dc, state, port, shown);
			break;
		case MAPLE_MOUSE:
			readMouse(dc, state, port);
			break;
		case MAPLE_KEYBOARD:
			readKeyboard(dc, state, port, (int) port == typed);
			break;
		default:
			readPad(dc, state, port, portDevice[port]);
			break;
		}
	}
}

// ---- Rumble: the vibration's 8 levels as the motor's strength, the same for the strong and the weak

void controlsRumble(struct DC* dc) {
	if (!rumble.set_rumble_state) {
		return;
	}
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		unsigned level = dcVibration(dc, port);
		if (level != shaking[port]) {
			shaking[port] = level;
			uint16_t strength = (uint16_t) (level * 0xFFFF / 7);
			rumble.set_rumble_state(port, RETRO_RUMBLE_STRONG, strength);
			rumble.set_rumble_state(port, RETRO_RUMBLE_WEAK, strength);
		}
	}
}

void controlsStop(void) {
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		if (shaking[port] && rumble.set_rumble_state) {
			rumble.set_rumble_state(port, RETRO_RUMBLE_STRONG, 0);
			rumble.set_rumble_state(port, RETRO_RUMBLE_WEAK, 0);
		}
		shaking[port] = 0;
	}
}
