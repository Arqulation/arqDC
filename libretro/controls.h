/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

// The frontend's controllers as the Dreamcast's Maple devices: the devices each port can have, each
// one's input every frame, and the vibration back.

#include "dc.h"
#include "libretro.h"

#include <stdbool.h>

// The devices the ports can have, given to the frontend
void controlsEnvironment(retro_environment_t environment);
// The frontend's choice of device for a port (libretro's number), kept, and given to the machine if
// there is one
void controlsSetDevice(struct DC* dc, unsigned port, unsigned device);
// On loading: the devices given to the new machine, and the frontend's rumble found
void controlsStart(struct DC* dc, retro_environment_t environment);
// Every frame: the ports' input given to the machine. shown is the part of the frame's width the
// picture takes (less than 1 when the VMU's screen is beside it), for where the gun points. While the
// on-screen keyboard is open, the pad in port A is its.
void controlsRead(struct DC* dc, retro_input_state_t state, double shown);
// As the options change: whether the on-screen keyboard may be used (it needs a keyboard in a
// port), and whether two thumbs type on it with the D-pad and the face buttons
void controlsScreenKeyboard(bool wanted, bool buttons);
// Every frame: the vibration packs' (and the fishing controller's) shaking, as rumble
void controlsRumble(struct DC* dc);
// On unloading: the rumble stopped
void controlsStop(void);
