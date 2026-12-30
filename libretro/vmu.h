/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

// The VMUs: their flash kept in files in the saves folder, and one's screen drawn with the picture.

#include "dc.h"
#include "libretro.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// On loading: every socket's VMU read from its file, or formatted as a new one when there is none.
// game is the name for a set of the game's own (its file's name without the folder or extension); NULL
// for the set every game shares.
void vmuOpen(struct DC* dc, retro_environment_t environment, retro_log_printf_t log, const char* game);
// Every frame (now false): a VMU written to is saved once it has been left alone for two seconds; on
// unloading (now true), at once.
void vmuSave(struct DC* dc, bool now);
// Before a VMU is put in a socket while a game runs: read from its file again, if a state has left an
// older copy in the machine.
void vmuPutIn(struct DC* dc, unsigned port, unsigned socket);
// After a state is loaded: used says which sockets' VMUs it brings back. The others' files are left as
// they are.
void vmuStateLoaded(struct DC* dc, bool used[MAPLE_PORTS][MAPLE_SOCKETS]);

// A file written whole, through a second file (path.part) so that a write cut short leaves the old
// one (the flash's file too). False when it couldn't be.
bool vmuWriteWhole(const char* path, const uint8_t* data, size_t size);

// Where the screen goes
enum { VMU_SCREEN_OFF, VMU_SCREEN_TOP_LEFT, VMU_SCREEN_TOP_RIGHT, VMU_SCREEN_BOTTOM_LEFT, VMU_SCREEN_BOTTOM_RIGHT, VMU_SCREEN_BESIDE };
// How big: its dots' height in a 480-line picture
enum { VMU_SCREEN_SMALL = 2, VMU_SCREEN_MEDIUM = 3, VMU_SCREEN_LARGE = 4 };
// The widest the frame gets: the widest picture (640) with the largest screen beside it
enum { VMU_FRAME_MAX = 640 + 256 };

// The frame's width for a picture width by height: wider by the screen and its margins when it goes
// beside the picture, else the picture's.
unsigned vmuFrameWidth(unsigned place, unsigned size, unsigned width, unsigned height);
// Where vmuDraw() draws in the frame: the screen's place (x, y, width, height), or beside the picture
// the whole of the space beside it. False when it draws nothing.
bool vmuArea(unsigned frameWidth, unsigned width, unsigned height, unsigned place, unsigned size, unsigned area[4]);
// The screen (lcd: MapleVmu's) drawn into the frame, frameWidth pixels a row, with the picture width by
// height at its left.
void vmuDraw(uint32_t* frame, unsigned frameWidth, unsigned width, unsigned height, unsigned place, unsigned size, const uint8_t* lcd);
