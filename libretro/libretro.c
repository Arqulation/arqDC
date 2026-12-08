/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "controls.h"
#include "dc.h"
#include "disc/gdimage.h"
#include "files.h"
#include "libretro.h"
#include "options.h"
#include "vmu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// The libretro core. For now it boots the Dreamcast's BIOS from the system folder (dc/dc_boot.bin,
// and dc/dc_flash.bin if it is there) and runs the machine a frame at a time, with the devices the
// frontend chose in the ports (controls.c) and the VMUs and vibration packs the options put in their
// sockets (vmu.c keeps the VMUs' files), with the disc it was given in the drive (src/disc/gdimage.h's
// kinds; none: the BIOS's own screens). The picture is the framebuffer as it stands in video RAM, which
// the software renderer draws, with the first VMU's screen on it or beside it if the options say; the
// sound is silent until the AICA's channels are in.

#ifndef ARQ_DC_VERSION
#define ARQ_DC_VERSION "0.1"
#endif

// The picture: 640 by 480 until the BIOS sets its own, at most 640 by 576 (PAL interlaced); the frame
// wider with the VMU's screen beside it
enum { WIDTH = 640, HEIGHT = 480, MAX_WIDTH = 640, MAX_HEIGHT = 576, MAX_FRAME_WIDTH = VMU_FRAME_MAX, SAMPLE_RATE = 44100 };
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
static int16_t sound[2 * AICA_OUT_MAX];
// The part of the frame's width the picture takes (for where the gun points), and the frame's shape
static double shown = 1;
static float aspect = 4.0f / 3.0f;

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

// ---- Options (arqulators/docs/OPTIONS.md's sections)

#define CHOICES(...) { __VA_ARGS__, { NULL, NULL } }
static struct retro_core_option_v2_category categories[] = {
	{ "system", "System", "How the CPU is emulated." },
	{ "video", "Video", "The video cable and the VMU's screen." },
	{ "input", "Input", "What is in the controllers' sockets." },
	{ "media", "Media and Saves", "The VMUs' files." },
	{ NULL, NULL, NULL },
};

#define SOCKETS "VMU", NULL }, { "Vibration Pack", NULL }, { "Empty", NULL
#define FIRST_SOCKET(port) \
	{ "arq_dc_socket_" #port "1", "Port " #port " Socket 1", NULL, \
		"What is in the first socket of the device in port " #port ". The arcade stick, twin stick, racing controller and gun " \
		"have only this one; the fishing controller, mouse and keyboard have none.", \
		NULL, "input", CHOICES({ SOCKETS }), "VMU" }
#define SECOND_SOCKET(port) \
	{ "arq_dc_socket_" #port "2", "Port " #port " Socket 2", NULL, "What is in the second socket of the controller in port " #port ".", \
		NULL, "input", CHOICES({ SOCKETS }), "Vibration Pack" }

static struct retro_core_option_v2_definition optionDefinitions[] = {
	{ "arq_dc_cpu", "CPU Emulation", NULL,
		"The recompiler is much faster; the interpreter is there for checking a problem. Applies on Restart.",
		NULL, "system", CHOICES({ "Recompiler", NULL }, { "Interpreter", NULL }), "Recompiler" },
	{ "arq_dc_cable", "Video Cable", NULL,
		"What the console is connected to the screen with. Every game plays over Composite and RGB; VGA gives a sharper "
		"picture (480p) in the games that allow it, and the rest refuse it. Applies on Restart.",
		NULL, "video", CHOICES({ "Composite", NULL }, { "RGB", NULL }, { "VGA", NULL }), "Composite" },
	{ "arq_dc_vmu_screen", "VMU Screen", NULL,
		"Shows the screen of the first VMU in port A's controller in a corner of the picture, or beside it (which makes "
		"the picture wider).",
		NULL, "video",
		CHOICES({ "Off", NULL }, { "Top Left", NULL }, { "Top Right", NULL }, { "Bottom Left", NULL }, { "Bottom Right", NULL }, { "Beside", NULL }), "Off" },
	{ "arq_dc_vmu_screen_size", "VMU Screen Size", NULL, "How big the VMU's screen is shown.",
		NULL, "video", CHOICES({ "Small", NULL }, { "Medium", NULL }, { "Large", NULL }), "Medium" },
	FIRST_SOCKET(A), SECOND_SOCKET(A), FIRST_SOCKET(B), SECOND_SOCKET(B),
	FIRST_SOCKET(C), SECOND_SOCKET(C), FIRST_SOCKET(D), SECOND_SOCKET(D),
	{ "arq_dc_vmu_files", "VMU Files", NULL,
		"Shared keeps each socket's VMU in one file for every game, as the console's VMUs are: arqDC/vmu_A1.bin and so "
		"on in the saves folder. Per Game gives each game a set of its own. Applies on Restart.",
		NULL, "media", CHOICES({ "Shared", NULL }, { "Per Game", NULL }), "Shared" },
	{ NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL },
};
static struct retro_core_options_v2 options = { categories, optionDefinitions };

// The VMU's screen: where (VMU_SCREEN_OFF and the others) and how big
static unsigned vmuPlace = VMU_SCREEN_OFF, vmuSize = VMU_SCREEN_MEDIUM;

static unsigned cableOption(void) {
	static const struct OptionChoice cables[] = { { "Composite", DC_CABLE_COMPOSITE }, { "RGB", DC_CABLE_RGB }, { "VGA", DC_CABLE_VGA } };
	return (unsigned) optionChoice(environ_cb, "arq_dc_cable", cables, 3, DC_CABLE_COMPOSITE);
}

// The options read (every frame: the frontend says when one changed): the VMU's screen, and what is in
// the sockets (a VMU taken out saved first)
static void readOptions(void) {
	optionsRefresh(environ_cb);
	static const struct OptionChoice places[] = {
		{ "Off", VMU_SCREEN_OFF }, { "Top Left", VMU_SCREEN_TOP_LEFT }, { "Top Right", VMU_SCREEN_TOP_RIGHT },
		{ "Bottom Left", VMU_SCREEN_BOTTOM_LEFT }, { "Bottom Right", VMU_SCREEN_BOTTOM_RIGHT }, { "Beside", VMU_SCREEN_BESIDE },
	};
	static const struct OptionChoice sizes[] = { { "Small", VMU_SCREEN_SMALL }, { "Medium", VMU_SCREEN_MEDIUM }, { "Large", VMU_SCREEN_LARGE } };
	static const struct OptionChoice sockets[] = { { "VMU", MAPLE_VMU }, { "Vibration Pack", MAPLE_VIBRATION }, { "Empty", MAPLE_EMPTY } };
	vmuPlace = (unsigned) optionChoice(environ_cb, "arq_dc_vmu_screen", places, 6, VMU_SCREEN_OFF);
	vmuSize = (unsigned) optionChoice(environ_cb, "arq_dc_vmu_screen_size", sizes, 3, VMU_SCREEN_MEDIUM);
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		for (unsigned socket = 0; socket < MAPLE_SOCKETS; ++socket) {
			char key[32];
			snprintf(key, sizeof(key), "arq_dc_socket_%c%u", 'A' + port, socket + 1);
			unsigned device = (unsigned) optionChoice(environ_cb, key, sockets, 3, socket ? MAPLE_VIBRATION : MAPLE_VMU);
			if (device != dc->maple.port[port].socket[socket].device) {
				vmuSave(dc, true);
				dcSetSocket(dc, port, socket, device);
			}
		}
	}
}

// The VMU screen's size shows only while the screen is on
static bool showOptions(void) {
	struct retro_core_option_display display = { "arq_dc_vmu_screen_size", !optionIs(environ_cb, "arq_dc_vmu_screen", "Off") };
	environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &display);
	return true;
}

// ---- The flash: the console's settings, kept in <saves>/arqDC/dc_flash.bin once the console changes
// them (the system folder's dc/dc_flash.bin is only read), saved as the VMUs are

static char flashPath[4096];
static bool flashDirty;
static unsigned flashQuiet;

static void openFlash(void) {
	const char* saves = NULL;
	flashPath[0] = 0;
	flashDirty = false;
	if (environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saves) && saves && saves[0]) {
		snprintf(flashPath, sizeof(flashPath), "%s/arqDC/dc_flash.bin", saves);
	}
	size_t size;
	uint8_t* data = flashPath[0] ? arqReadFile(flashPath, &size) : NULL;
	if (data && !dcLoadFlash(dc, data, size) && log_cb) {
		log_cb(RETRO_LOG_WARN, "arqDC: %s isn't 128 KB; the system folder's flash is used\n", flashPath);
	}
	free(data);
}

static void saveFlash(bool now) {
	if (dc->flashChip.changed) {
		dc->flashChip.changed = false;
		flashDirty = true;
		flashQuiet = 0;
	} else if (flashDirty) {
		++flashQuiet;
	}
	if (flashDirty && (now || flashQuiet >= 120)) {
		flashDirty = false;
		if (flashPath[0] && !vmuWriteWhole(flashPath, dc->flash, DC_FLASH_SIZE) && log_cb) {
			log_cb(RETRO_LOG_ERROR, "arqDC: couldn't save the flash in %s\n", flashPath);
		}
	}
}

// The screen shown: port A's first VMU's, if it has one
static const uint8_t* shownVmu(void) {
	for (unsigned socket = 0; dc && socket < MAPLE_SOCKETS; ++socket) {
		if (dc->maple.port[0].socket[socket].device == MAPLE_VMU) {
			return dc->maple.port[0].socket[socket].vmu.lcd;
		}
	}
	return NULL;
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
	controlsEnvironment(cb);
	optionsGive(cb, &options);
	static struct retro_core_options_update_display_callback update = { showOptions };
	cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK, &update);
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
	info->geometry.max_width = MAX_FRAME_WIDTH;
	info->geometry.max_height = MAX_HEIGHT;
	info->geometry.aspect_ratio = 4.0f / 3.0f;
	info->timing.fps = FPS;
	info->timing.sample_rate = SAMPLE_RATE;
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	controlsSetDevice(dc, port, device);
}

void retro_reset(void) {
	if (dc) {
		dc->cable = (uint8_t) cableOption();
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
	controlsStart(dc, environ_cb);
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
	readOptions();
	dc->cable = (uint8_t) cableOption();
	if (!optionIs(environ_cb, "arq_dc_cpu", "Interpreter") && !dcSetRecompiler(dc, true) && log_cb) {
		log_cb(RETRO_LOG_INFO, "arqDC: no recompiler for this CPU; the interpreter runs the games\n");
	}
	dcReset(dc);
	dcSetClock(dc, dcLocalTime(time(NULL)));
	// the VMUs: the set every game shares, or the game's own (named as its file, without the folder or
	// the extension)
	char name[256] = "";
	if (game && game->path && optionIs(environ_cb, "arq_dc_vmu_files", "Per Game")) {
		const char* base = gamePath;
		for (const char* c = gamePath; *c; ++c) {
			if (*c == '/' || *c == '\\') {
				base = c + 1;
			}
		}
		snprintf(name, sizeof(name), "%.*s", (int) sizeof(name) - 1, base);
		char* dot = strrchr(name, '.');
		if (dot && dot != name) {
			*dot = 0;
		}
	}
	vmuOpen(dc, environ_cb, log_cb, name[0] ? name : NULL);
	openFlash();
	shown = 1;
	aspect = 4.0f / 3.0f;
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t num) {
	(void) type, (void) info, (void) num;
	return false;
}

void retro_unload_game(void) {
	if (dc) {
		vmuSave(dc, true);
		saveFlash(true);
	}
	controlsStop();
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
		readOptions();
		controlsRead(dc, input_state_cb, shown);
		dcRunFrame(dc);
		controlsRumble(dc);
		vmuSave(dc, false);
		saveFlash(false);
	}
	unsigned width = WIDTH, height = HEIGHT;
	if (!dc || !dcFramebuffer(dc, frame, &width, &height) || width > MAX_WIDTH || height > MAX_HEIGHT) {
		// the output off, or a size the frontend wasn't told of: black
		width = WIDTH;
		height = HEIGHT;
		memset(frame, 0, (size_t) width * height * sizeof(frame[0]));
	}
	// The VMU's screen, on the picture or beside it: then the rows spread out to the frame's width, the
	// last first so that none is written over before it moves
	const uint8_t* lcd = shownVmu();
	unsigned place = lcd ? vmuPlace : VMU_SCREEN_OFF;
	unsigned frameWidth = vmuFrameWidth(place, vmuSize, width, height);
	if (frameWidth != width) {
		for (unsigned y = height; y-- > 0;) {
			memmove(&frame[(size_t) y * frameWidth], &frame[(size_t) y * width], width * sizeof(frame[0]));
		}
	}
	vmuDraw(frame, frameWidth, width, height, place, vmuSize, lcd);
	shown = (double) width / frameWidth;
	float wanted = (float) (4.0 / 3.0 * frameWidth / width);
	if (wanted != aspect) {
		aspect = wanted;
		struct retro_game_geometry geometry = { frameWidth, height, MAX_FRAME_WIDTH, MAX_HEIGHT, aspect };
		environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
	}
	video_cb(frame, frameWidth, height, frameWidth * sizeof(frame[0]));
	size_t samples = dcTakeAudio(dc, sound, AICA_OUT_MAX);
	if (samples) {
		audio_batch_cb(sound, samples);
	}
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
