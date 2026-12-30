/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "vmu.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif

// The VMUs' files: each socket's, <saves>/arqDC/vmu_A1.bin (port A, socket 1) to vmu_D2.bin, or with a
// game's own set <saves>/arqDC/<game>.vmu_A1.bin and so on. A file is the flash's 128 KB as the console
// reads it, block 0 first.

static char paths[MAPLE_PORTS][MAPLE_SOCKETS][4096];
// Written since the file was, and the frames since the last write
static bool dirty[MAPLE_PORTS][MAPLE_SOCKETS];
static unsigned quiet[MAPLE_PORTS][MAPLE_SOCKETS];
// A state loaded while the VMU wasn't in use left it an older copy than its file
static bool older[MAPLE_PORTS][MAPLE_SOCKETS];
static retro_log_printf_t logged;

static void makeFolder(const char* path) {
#ifdef _WIN32
	_mkdir(path);
#else
	mkdir(path, 0755);
#endif
}

// A file that isn't a VMU's is kept under the first free name of .kept, .kept2 to .kept9, given in aside.
// Returns whether its own name is free.
static bool setAside(const char* path, char aside[4096 + 8]) {
	for (unsigned i = 1; i < 10; ++i) {
		snprintf(aside, 4096 + 8, i == 1 ? "%s.kept" : "%s.kept%u", path, i);
		struct stat there;
		if (stat(aside, &there)) {
			return errno == ENOENT && !rename(path, aside);
		}
	}
	return false;
}

// The socket's VMU from its file, or a new one when there is none. A file that can't be read is never
// written over: it is set aside, or else this VMU has no file.
static void readFile(struct DC* dc, unsigned port, unsigned socket) {
	char* path = paths[port][socket];
	struct MapleVmu* V = dcVmu(dc, port, socket);
	errno = 0;
	FILE* f = path[0] ? fopen(path, "rb") : NULL;
	bool there = f || (path[0] && errno != ENOENT);
	size_t got = f ? fread(V->flash, 1, sizeof(V->flash), f) : 0;
	if (f) {
		fclose(f);
	}
	if (got != sizeof(V->flash)) {
		if (there) {
			char aside[4096 + 8];
			bool moved = setAside(path, aside);
			if (logged && moved) {
				logged(RETRO_LOG_WARN, "arqDC: %s can't be read as a VMU's 128 KB; it is kept as %s, and a new VMU is in its place\n", path, aside);
			} else if (logged) {
				logged(RETRO_LOG_WARN, "arqDC: %s can't be read as a VMU's 128 KB; it is left as it is, and this VMU won't be saved\n", path);
			}
			if (!moved) {
				path[0] = 0;
			}
		}
		dcFormatVmu(dc, port, socket);
	}
	V->changed = false;
	older[port][socket] = false;
}

void vmuOpen(struct DC* dc, retro_environment_t environment, retro_log_printf_t log, const char* game) {
	logged = log;
	const char* saves = NULL;
	char folder[4096] = "";
	if (environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saves) && saves && saves[0]) {
		snprintf(folder, sizeof(folder), "%s/arqDC", saves);
		makeFolder(folder);
	}
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		for (unsigned socket = 0; socket < MAPLE_SOCKETS; ++socket) {
			char* path = paths[port][socket];
			path[0] = 0;
			dirty[port][socket] = false;
			if (folder[0]) {
				int n = snprintf(path, sizeof(paths[0][0]), "%s/%s%svmu_%c%u.bin", folder, game ? game : "", game ? "." : "", 'A' + port, socket + 1);
				if (n < 0 || (size_t) n >= sizeof(paths[0][0])) {
					path[0] = 0;
				}
			}
			readFile(dc, port, socket);
		}
	}
}

void vmuPutIn(struct DC* dc, unsigned port, unsigned socket) {
	if (older[port][socket] && paths[port][socket][0]) {
		readFile(dc, port, socket);
	}
}

void vmuStateLoaded(struct DC* dc, bool used[MAPLE_PORTS][MAPLE_SOCKETS]) {
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		for (unsigned socket = 0; socket < MAPLE_SOCKETS; ++socket) {
			struct MapleVmu* V = dcVmu(dc, port, socket);
			if (used[port][socket]) {
				V->changed |= older[port][socket];
				older[port][socket] = false;
			} else if (V->changed) {
				V->changed = false;
				older[port][socket] = true;
			}
		}
	}
}

bool vmuWriteWhole(const char* path, const uint8_t* data, size_t size) {
	char part[4096 + 8];
	snprintf(part, sizeof(part), "%s.part", path);
	FILE* f = fopen(part, "wb");
	bool done = f && fwrite(data, 1, size, f) == size;
	if (f && fclose(f)) {
		done = false;
	}
#ifdef _WIN32
	if (done) {
		remove(path);
	}
#endif
	if (!done || rename(part, path)) {
		remove(part);
		return false;
	}
	return true;
}

static void write(struct DC* dc, unsigned port, unsigned socket) {
	const char* path = paths[port][socket];
	dirty[port][socket] = false;
	if (path[0] && !vmuWriteWhole(path, dcVmu(dc, port, socket)->flash, MAPLE_VMU_SIZE) && logged) {
		logged(RETRO_LOG_ERROR, "arqDC: couldn't save the VMU in %s\n", path);
	}
}

void vmuSave(struct DC* dc, bool now) {
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		for (unsigned socket = 0; socket < MAPLE_SOCKETS; ++socket) {
			struct MapleVmu* V = dcVmu(dc, port, socket);
			if (V->changed) {
				V->changed = false;
				dirty[port][socket] = true;
				quiet[port][socket] = 0;
			} else if (dirty[port][socket]) {
				++quiet[port][socket];
			}
			if (dirty[port][socket] && (now || quiet[port][socket] >= 120)) {
				write(dc, port, socket);
			}
		}
	}
}

// ---- The screen

// The LCD's colours: its pale ground and its dark dots
enum { LCD_GROUND = 0xA9C4B2, LCD_DOT = 0x1A2A40 };
// The dots, and the ground around them (2 dots each side)
enum { LCD_WIDTH = 48, LCD_HEIGHT = 32, LCD_EDGE = 2 };

// A dot's size in the frame's pixels: size's height in a 480-line picture, and as wide as makes it
// square on the screen (the picture is shown 4:3 whatever its own size)
static void dotSize(unsigned size, unsigned width, unsigned height, unsigned* dx, unsigned* dy) {
	*dy = (height * size + 240) / 480;
	if (!*dy) {
		*dy = 1;
	}
	*dx = (*dy * 3 * width + 2 * height) / (4 * height);
	if (!*dx) {
		*dx = 1;
	}
}

unsigned vmuFrameWidth(unsigned place, unsigned size, unsigned width, unsigned height) {
	if (place != VMU_SCREEN_BESIDE || !height) {
		return width;
	}
	unsigned dx, dy;
	dotSize(size, width, height, &dx, &dy);
	unsigned frame = width + (LCD_WIDTH + 2 * LCD_EDGE) * dx + 2 * LCD_EDGE * dx;
	return frame <= VMU_FRAME_MAX ? frame : width;
}

bool vmuArea(unsigned frameWidth, unsigned width, unsigned height, unsigned place, unsigned size, unsigned area[4]) {
	if (place == VMU_SCREEN_OFF || !height) {
		return false;
	}
	unsigned dx, dy;
	dotSize(size, width, height, &dx, &dy);
	unsigned w = (LCD_WIDTH + 2 * LCD_EDGE) * dx, h = (LCD_HEIGHT + 2 * LCD_EDGE) * dy;
	unsigned mx = LCD_EDGE * dx, my = LCD_EDGE * dy;
	if (place == VMU_SCREEN_BESIDE) {
		if (frameWidth < width + w + 2 * mx) {
			return false;
		}
		area[0] = width;
		area[1] = 0;
		area[2] = frameWidth - width;
		area[3] = height;
		return true;
	}
	if (w + 2 * mx > width || h + 2 * my > height) {
		return false;
	}
	area[0] = place == VMU_SCREEN_TOP_LEFT || place == VMU_SCREEN_BOTTOM_LEFT ? mx : width - w - mx;
	area[1] = place == VMU_SCREEN_TOP_LEFT || place == VMU_SCREEN_TOP_RIGHT ? my : height - h - my;
	area[2] = w;
	area[3] = h;
	return true;
}

void vmuDraw(uint32_t* frame, unsigned frameWidth, unsigned width, unsigned height, unsigned place, unsigned size, const uint8_t* lcd) {
	unsigned area[4];
	if (!lcd || !vmuArea(frameWidth, width, height, place, size, area)) {
		return;
	}
	unsigned dx, dy;
	dotSize(size, width, height, &dx, &dy);
	unsigned h = (LCD_HEIGHT + 2 * LCD_EDGE) * dy;
	unsigned mx = LCD_EDGE * dx;
	if (place == VMU_SCREEN_BESIDE) {
		// the space beside the picture black, the screen in its middle
		for (unsigned y = 0; y < height; ++y) {
			memset(&frame[(size_t) y * frameWidth + width], 0, (frameWidth - width) * sizeof(frame[0]));
		}
	}
	unsigned x0 = place == VMU_SCREEN_BESIDE ? width + mx : area[0];
	unsigned y0 = place == VMU_SCREEN_BESIDE ? (height > h ? (height - h) / 2 : 0) : area[1];
	for (unsigned row = 0; row < LCD_HEIGHT + 2 * LCD_EDGE; ++row) {
		for (unsigned col = 0; col < LCD_WIDTH + 2 * LCD_EDGE; ++col) {
			uint32_t colour = LCD_GROUND;
			if (row >= LCD_EDGE && row < LCD_EDGE + LCD_HEIGHT && col >= LCD_EDGE && col < LCD_EDGE + LCD_WIDTH) {
				// turned half round: the VMU sits upside down in a controller, so games draw for that
				// (docs/OPEN.md 18)
				unsigned x = LCD_WIDTH - 1 - (col - LCD_EDGE), y = LCD_HEIGHT - 1 - (row - LCD_EDGE);
				if (lcd[y * 6 + x / 8] >> (7 - x % 8) & 1) {
					colour = LCD_DOT;
				}
			}
			for (unsigned py = 0; py < dy && y0 + row * dy + py < height; ++py) {
				uint32_t* out = &frame[(size_t) (y0 + row * dy + py) * frameWidth + x0 + col * dx];
				for (unsigned px = 0; px < dx; ++px) {
					out[px] = colour;
				}
			}
		}
	}
}
