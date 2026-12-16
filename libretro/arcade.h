/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

// The arcade boards in the core: an Atomiswave, NAOMI or NAOMI 2 set loaded from its zip (src/board/
// romset.h finds its files and BIOS), its controls read from the frontend's RetroPads, and what the
// board keeps with its power off (battery-backed RAM, EEPROMs, the card reader's cards) kept in files of
// the game's own in the saves folder.

#include "dc.h"
#include "libretro.h"

#include <stdbool.h>
#include <stddef.h>

// Whether the file is an arcade set's zip (and not, say, a zipped disc)
bool arcadeIsSet(const char* path);
// The set loaded into the machine (its system, BIOS, cartridge, EEPROMs and the cabinet's boards),
// then what the saves folder keeps for it. False, with why in error, when it can't be.
bool arcadeOpen(struct DC* dc, const char* path, retro_environment_t environment, char* error, size_t errorSize);
// Whether a set is loaded
bool arcadeLoaded(void);
// Every frame: the RetroPads as the cabinet's controls (the NAOMI's JVS I/O board; an Atomiswave's
// controls are Maple devices, controls.c's, and only its coins are read here)
void arcadeRead(struct DC* dc, retro_input_state_t state);
// Every frame (now false): what the board keeps, saved once it has been left alone for two seconds
// after a change; on unloading (now true), at once
void arcadeSave(struct DC* dc, bool now);
// On unloading: the set's memory freed
void arcadeClose(void);
// The input descriptors the arcade controls use, given to the frontend in place of the Dreamcast's
void arcadeDescribe(retro_environment_t environment);
