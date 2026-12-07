/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "dc.h"
#include "disc/gdimage.h"
#include "files.h"
#include "libretro.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The libretro core. For now it boots the Dreamcast's BIOS from the system folder (dc/dc_boot.bin,
// and dc/dc_flash.bin if it is there) and runs the machine a frame at a time, with the RetroPads as
// controllers, with the disc it was given in the drive (src/disc/gdimage.h's kinds; none: the BIOS's
// own screens). The picture is the framebuffer as it stands in video RAM, which the software renderer
// draws; the sound is silent until the AICA's channels are in.

#ifndef ARQ_DC_VERSION
#define ARQ_DC_VERSION "0.1"
#endif

// The picture: 640 by 480 until the BIOS sets its own, at most 640 by 576 (PAL interlaced)
enum { WIDTH = 640, HEIGHT = 480, MAX_WIDTH = 640, MAX_HEIGHT = 576, SAMPLE_RATE = 44100 };
#define FPS 59.94

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_log_printf_t log_cb;

static struct DC* dc;
// The disc in the drive; the game's path; its discs (an .m3u's, or the one) first, then those the
// frontend added; which is chosen, and whether the lid is open
static struct GdImage* disc;
static char gamePath[4096];
static int discs, discIndex, listed;
static char added[8][4096];
static bool lidOpen;
static uint32_t frame[DC_SHOT_MAX];
static int16_t silence[2 * (SAMPLE_RATE / 59 + 1)];
static double samplesOwed;

static bool readSector(void* image, uint32_t fad, uint8_t* sector) {
	return gdImageRead(image, fad, sector);
}

// ---- Discs: an .m3u's, changed with the lid open

// The disc chosen into the drive, the lid closed (none: the drive empty)
static void closeLid(void) {
	char error[512];
	gdImageClose(disc);
	disc = NULL;
	if (discIndex < listed) {
		disc = gdImageOpenIndex(gamePath, discIndex, error, sizeof(error));
	} else if (discIndex < discs && added[discIndex - listed][0]) {
		disc = gdImageOpen(added[discIndex - listed], error, sizeof(error));
	} else {
		error[0] = 0;
	}
	if (disc) {
		dcInsertDisc(dc, gdImageToc(disc), readSector, disc);
	} else {
		dcEjectDisc(dc);
		if (error[0] && log_cb) {
			log_cb(RETRO_LOG_ERROR, "arqDC: %s\n", error);
		}
	}
}

static bool setEject(bool eject) {
	if (eject == lidOpen) {
		return true;
	}
	lidOpen = eject;
	if (dc) {
		if (eject) {
			dcOpenLid(dc);
			gdImageClose(disc);
			disc = NULL;
		} else {
			closeLid();
		}
	}
	return true;
}

static bool getEject(void) {
	return lidOpen;
}

static unsigned getImageIndex(void) {
	return (unsigned) discIndex;
}

static bool setImageIndex(unsigned index) {
	if (!lidOpen || (int) index > discs) {
		return false;
	}
	discIndex = (int) index;  // discs: none chosen
	return true;
}

static unsigned getNumImages(void) {
	return (unsigned) discs;
}

static bool replaceImage(unsigned index, const struct retro_game_info* info) {
	if ((int) index < listed || (int) index >= discs) {
		return false;
	}
	snprintf(added[index - listed], sizeof(added[0]), "%s", info && info->path ? info->path : "");
	return true;
}

static bool addImage(void) {
	if (discs - listed >= 8) {
		return false;
	}
	added[discs++ - listed][0] = 0;
	return true;
}

void retro_set_environment(retro_environment_t cb) {
	environ_cb = cb;
	bool noGame = true;
	cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &noGame);
	static struct retro_disk_control_callback diskControl = {
		setEject, getEject, getImageIndex, setImageIndex, getNumImages, replaceImage, addImage,
	};
	cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE, &diskControl);
	struct retro_log_callback logging;
	if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging)) {
		log_cb = logging.log;
	}
}

void retro_set_video_refresh(retro_video_refresh_t cb) {
	video_cb = cb;
}

void retro_set_audio_sample(retro_audio_sample_t cb) {
	(void) cb;
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
	audio_batch_cb = cb;
}

void retro_set_input_poll(retro_input_poll_t cb) {
	input_poll_cb = cb;
}

void retro_set_input_state(retro_input_state_t cb) {
	input_state_cb = cb;
}

void retro_init(void) {
}

void retro_deinit(void) {
}

unsigned retro_api_version(void) {
	return RETRO_API_VERSION;
}

void retro_get_system_info(struct retro_system_info* info) {
	memset(info, 0, sizeof(*info));
	info->library_name = "arqDC";
	info->library_version = ARQ_DC_VERSION;
	info->valid_extensions = "chd|gdi|cdi|zip|cue|m3u";
	info->need_fullpath = true;
	info->block_extract = true;  // a zipped .gdi is read where it is
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	memset(info, 0, sizeof(*info));
	info->geometry.base_width = WIDTH;
	info->geometry.base_height = HEIGHT;
	info->geometry.max_width = MAX_WIDTH;
	info->geometry.max_height = MAX_HEIGHT;
	info->geometry.aspect_ratio = 4.0f / 3.0f;
	info->timing.fps = FPS;
	info->timing.sample_rate = SAMPLE_RATE;
}

// What each port has: a controller on the first until the frontend says otherwise
static unsigned portDevice[MAPLE_PORTS] = { MAPLE_CONTROLLER, MAPLE_NONE, MAPLE_NONE, MAPLE_NONE };

void retro_set_controller_port_device(unsigned port, unsigned device) {
	if (port < MAPLE_PORTS) {
		portDevice[port] = device == RETRO_DEVICE_NONE ? MAPLE_NONE : MAPLE_CONTROLLER;
		if (dc) {
			dcSetDevice(dc, port, portDevice[port]);
		}
	}
}

// A RetroPad as a Dreamcast controller: B (the bottom face button) is A, A is B, Y is X and X is Y, as
// they sit; L2 and R2 the triggers (analogue where the frontend has them); the left stick the stick.
static void readControllers(void) {
	static const struct { unsigned id; uint16_t button; } map[] = {
		{ RETRO_DEVICE_ID_JOYPAD_B, MAPLE_A },
		{ RETRO_DEVICE_ID_JOYPAD_A, MAPLE_B },
		{ RETRO_DEVICE_ID_JOYPAD_Y, MAPLE_X },
		{ RETRO_DEVICE_ID_JOYPAD_X, MAPLE_Y },
		{ RETRO_DEVICE_ID_JOYPAD_START, MAPLE_START },
		{ RETRO_DEVICE_ID_JOYPAD_UP, MAPLE_UP },
		{ RETRO_DEVICE_ID_JOYPAD_DOWN, MAPLE_DOWN },
		{ RETRO_DEVICE_ID_JOYPAD_LEFT, MAPLE_LEFT },
		{ RETRO_DEVICE_ID_JOYPAD_RIGHT, MAPLE_RIGHT },
	};
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		if (portDevice[port] != MAPLE_CONTROLLER) {
			continue;
		}
		uint16_t buttons = 0;
		for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); ++i) {
			if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, map[i].id)) {
				buttons |= map[i].button;
			}
		}
		uint8_t trigger[2];
		static const unsigned triggerId[2] = { RETRO_DEVICE_ID_JOYPAD_R2, RETRO_DEVICE_ID_JOYPAD_L2 };
		for (unsigned i = 0; i < 2; ++i) {
			int v = input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, triggerId[i]);
			if (v <= 0 && input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, triggerId[i])) {
				v = 0x7FFF;
			}
			trigger[i] = (uint8_t) (v <= 0 ? 0 : v >> 7);
		}
		int x = input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
		int y = input_state_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
		dcSetController(dc, port, buttons, trigger[0], trigger[1], (uint8_t) ((x >> 8) + 128), (uint8_t) ((y >> 8) + 128));
	}
}

void retro_reset(void) {
	if (dc) {
		dcReset(dc);
	}
}

bool retro_load_game(const struct retro_game_info* game) {
	enum retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
	if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
		arqLoadError(environ_cb, log_cb, "arqDC", "the frontend can't show 32-bit pixels");
		return false;
	}
	size_t size;
	uint8_t* bios = arqSystemFile(environ_cb, "dc/dc_boot.bin", &size);
	if (!bios) {
		arqLoadError(environ_cb, log_cb, "arqDC", "dc/dc_boot.bin, the Dreamcast's BIOS, isn't in the system folder");
		return false;
	}
	dc = dcCreate();
	if (!dc || !dcLoadBios(dc, bios, size)) {
		free(bios);
		arqLoadError(environ_cb, log_cb, "arqDC", dc ? "dc/dc_boot.bin isn't 2 MB" : "no memory for the machine");
		dcDestroy(dc);
		dc = NULL;
		return false;
	}
	free(bios);
	uint8_t* flash = arqSystemFile(environ_cb, "dc/dc_flash.bin", &size);
	if (flash && !dcLoadFlash(dc, flash, size) && log_cb) {
		log_cb(RETRO_LOG_WARN, "arqDC: dc/dc_flash.bin isn't 128 KB; left out\n");
	}
	free(flash);
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		dcSetDevice(dc, port, portDevice[port]);
	}
	discs = listed = discIndex = 0;
	lidOpen = false;
	if (game && game->path) {
		char error[512];
		snprintf(gamePath, sizeof(gamePath), "%s", game->path);
		disc = gdImageOpenIndex(gamePath, 0, error, sizeof(error));
		if (!disc) {
			arqLoadError(environ_cb, log_cb, "arqDC", "%s", error);
			dcDestroy(dc);
			dc = NULL;
			return false;
		}
		discs = listed = gdImageCount(gamePath);
		dcInsertDisc(dc, gdImageToc(disc), readSector, disc);
	}
	dcReset(dc);
	samplesOwed = 0;
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t num) {
	(void) type, (void) info, (void) num;
	return false;
}

void retro_unload_game(void) {
	dcDestroy(dc);
	dc = NULL;
	gdImageClose(disc);
	disc = NULL;
}

unsigned retro_get_region(void) {
	return RETRO_REGION_NTSC;
}

void retro_run(void) {
	input_poll_cb();
	if (dc) {
		readControllers();
		dcRunFrame(dc);
	}
	unsigned width = WIDTH, height = HEIGHT;
	if (!dc || !dcFramebuffer(dc, frame, &width, &height) || width > MAX_WIDTH || height > MAX_HEIGHT) {
		// the output off, or a size the frontend wasn't told of: black
		width = WIDTH;
		height = HEIGHT;
		memset(frame, 0, (size_t) width * height * sizeof(frame[0]));
	}
	video_cb(frame, width, height, width * sizeof(frame[0]));
	samplesOwed += SAMPLE_RATE / FPS;
	size_t samples = (size_t) samplesOwed;
	samplesOwed -= (double) samples;
	audio_batch_cb(silence, samples);
}

size_t retro_serialize_size(void) {
	return 0;
}

bool retro_serialize(void* data, size_t size) {
	(void) data, (void) size;
	return false;
}

bool retro_unserialize(const void* data, size_t size) {
	(void) data, (void) size;
	return false;
}

void retro_cheat_reset(void) {
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	(void) index, (void) enabled, (void) code;
}

void* retro_get_memory_data(unsigned id) {
	return id == RETRO_MEMORY_SYSTEM_RAM && dc ? dc->ram : NULL;
}

size_t retro_get_memory_size(unsigned id) {
	return id == RETRO_MEMORY_SYSTEM_RAM && dc ? DC_RAM_SIZE : 0;
}
