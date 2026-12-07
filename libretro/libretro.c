/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "dc.h"
#include "files.h"
#include "libretro.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The libretro core. For now it boots the Dreamcast's BIOS from the system folder (dc/dc_boot.bin,
// and dc/dc_flash.bin if it is there) and runs the CPU a frame at a time; the picture is black and the
// sound silent until the PowerVR2 and the AICA are in, and discs aren't read yet.

#ifndef ARQ_DC_VERSION
#define ARQ_DC_VERSION "0.1"
#endif

enum { WIDTH = 640, HEIGHT = 480, SAMPLE_RATE = 44100 };
#define FPS 59.94

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_log_printf_t log_cb;

static struct DC* dc;
static uint32_t frame[WIDTH * HEIGHT];
static int16_t silence[2 * (SAMPLE_RATE / 59 + 1)];
static double samplesOwed;

void retro_set_environment(retro_environment_t cb) {
	environ_cb = cb;
	bool noGame = true;
	cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &noGame);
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
	info->valid_extensions = "chd|gdi|cdi|m3u";
	info->need_fullpath = true;
	info->block_extract = false;
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	memset(info, 0, sizeof(*info));
	info->geometry.base_width = WIDTH;
	info->geometry.base_height = HEIGHT;
	info->geometry.max_width = WIDTH;
	info->geometry.max_height = HEIGHT;
	info->geometry.aspect_ratio = 4.0f / 3.0f;
	info->timing.fps = FPS;
	info->timing.sample_rate = SAMPLE_RATE;
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	(void) port, (void) device;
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
	dcReset(dc);
	if (game && game->path && log_cb) {
		log_cb(RETRO_LOG_INFO, "arqDC: discs aren't read yet; the BIOS runs alone\n");
	}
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
}

unsigned retro_get_region(void) {
	return RETRO_REGION_NTSC;
}

void retro_run(void) {
	input_poll_cb();
	if (dc) {
		dcRunFrame(dc);
	}
	video_cb(frame, WIDTH, HEIGHT, WIDTH * sizeof(frame[0]));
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
