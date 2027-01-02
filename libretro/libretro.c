/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "arcade.h"
#include "controls.h"
#include "dc.h"
#include "archive.h"
#include "gdimage.h"
#include "files.h"
#include "jit/jit.h"
#include "libretro.h"
#include "options.h"
#include "osk.h"
#include "vmu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef ARQ_DC_GPU
#include "gfx-egl.h"
#include "gfx-gl.h"
#include "gfx-vulkan.h"
#include "gpu/gpu.h"
#include <pthread.h>
#endif

// The libretro core. It boots the Dreamcast's BIOS from the system folder (dc/dc_boot.bin, and
// dc/dc_flash.bin if it is there, or those files in the system folder itself), or arqDC's own, and runs the machine a frame at a time, with the devices the
// frontend chose in the ports (controls.c) and the VMUs and vibration packs the options put in their
// sockets (vmu.c keeps the VMUs' files), with the disc it was given in the drive (Arqulators' disc/gdimage.h's
// kinds; none: the BIOS's own screens). The picture is the framebuffer as it stands in video RAM, which
// the software renderer draws, or with the Vulkan or OpenGL renderer the GPU's render of it (src/gpu) in
// the frontend's own picture, at the resolution the options say; the first VMU's screen is on it or
// beside it if the options say. An Atomiswave, NAOMI or NAOMI 2 set's zip runs that board instead
// (arcade.c), its BIOS from its zip.

#ifndef ARQ_DC_VERSION
#define ARQ_DC_VERSION "1.2"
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
// The archive the disc is in, and its path: open until a disc of another archive goes in, or the game ends
static struct Archive* archive;
static char archivePath[4096];
static uint32_t frame[DC_SHOT_MAX];
static int16_t sound[2 * AICA_OUT_MAX];
// The part of the frame's width the picture takes (for where the gun points), and the frame's shape
static double shown = 1;
static float aspect = 4.0f / 3.0f;
// The frame rate the frontend was told (the SPG's, once it holds a new one for a while: followRate())
static double fps = FPS;
static unsigned rateFrames;
// The flash's region code as its file has it (the options' code goes in the machine's alone)
static uint8_t flashCode[2][DC_FLASH_REGION_CODE];

static bool readSector(void* image, uint32_t fad, uint8_t* sector) {
	return gdImageRead(image, fad, sector);
}

// ---- Discs: an .m3u's, changed with the lid open

const char* arqDcImage(const char* path) {
	return archive && !strcmp(path, archivePath) ? archiveImage(archive) : path;
}

// A disc of the file at path, its archive opened as the Archives option says. An archive stays open for its
// other discs and the achievements' reader, so it's unpacked once. told: the player reads what became of it.
static struct GdImage* openImage(const char* path, int index, bool told, char* error, size_t size) {
	if (archiveIs(path) && !(archive && !strcmp(path, archivePath))) {
		static const struct OptionChoice modes[] = {
			{ "In Place", ARCHIVE_IN_PLACE }, { "RAM", ARCHIVE_RAM }, { "RAM, compressed", ARCHIVE_RAM_COMPRESSED }, { "Storage", ARCHIVE_STORAGE },
		};
		const char* saves = NULL;
		if (!environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saves)) {
			saves = NULL;
		}
		archiveClose(archive);
		archive = archiveOpen(path, (enum ArchiveMode) optionChoice(environ_cb, "arq_dc_archives", modes, 4, ARCHIVE_IN_PLACE), saves, error, size);
		if (!archive) {
			return NULL;
		}
		snprintf(archivePath, sizeof(archivePath), "%s", path);
		char text[512];
		archiveDescribe(archive, text, sizeof(text));
		if (log_cb) {
			log_cb(RETRO_LOG_INFO, "arqDC: %s\n", text);
		}
		if (told && archiveMode(archive) != ARCHIVE_IN_PLACE) {
			struct retro_message message = { text, 600 };
			environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
		}
	}
	struct GdImage* image = gdImageOpenIndex(arqDcImage(path), index, error, size);
	if (!image && told) {
		archiveClose(archive);
		archive = NULL;
	}
	return image;
}

// The disc chosen into the drive, the lid closed (none: the drive empty)
static void closeLid(void) {
	char error[512];
	gdImageClose(disc);
	disc = NULL;
	if (discIndex < listed) {
		disc = openImage(gamePath, discIndex, false, error, sizeof(error));
	} else if (discIndex < discs && added[discIndex - listed][0]) {
		disc = openImage(added[discIndex - listed], 0, false, error, sizeof(error));
	} else {
		error[0] = 0;
	}
	if (disc) {
		dcInsertDisc(dc, gdImageToc(disc), readSector, disc);
	} else {
		dcEjectDisc(dc);
		if (error[0]) {
			struct retro_message message = { error, 600 };
			environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
			if (log_cb) {
				log_cb(RETRO_LOG_ERROR, "arqDC: %s\n", error);
			}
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
	{ "system", "System", "The console's region and TV standard, and how the CPU is emulated." },
	{ "system_performance", "System: Performance", "How the emulation uses the host's processor cores." },
	{ "video", "Video", "The renderer, the video cable and the VMU's screen." },
	{ "input", "Input", "What is in the controllers' sockets." },
	{ "media", "Media and Saves", "The VMUs' files, and how archives are read." },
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
	{ "arq_dc_mode", "Mode", NULL,
		"Exact works the floating point as the console's chip does, bit for bit, and draws every pixel as the console "
		"does. Balanced works single precision in the host's own floating point: much faster, a hair different in "
		"the last bits, which few games show. Fast adds the GPU's own texture filtering and shading on the Vulkan and "
		"OpenGL renderers, lighter on handheld GPUs and now and then a shade different. "
		"Turbo is Fast without the sound chip's effects (echo, reverb), for a device that can't keep up: some sounds are missing or plainer. Applies on Restart.",
		NULL, "system", CHOICES({ "Turbo", NULL }, { "Fast", NULL }, { "Balanced", NULL }, { "Exact", NULL }), "Fast" },
	{ "arq_dc_region", "Region", NULL,
		"A console starts only the discs made for its own region. Auto keeps the flash's region when the disc is made for "
		"it, and otherwise takes one the disc is made for. Applies on Restart.",
		NULL, "system", CHOICES({ "Auto", NULL }, { "Japan", NULL }, { "USA", NULL }, { "Europe", NULL }), "Auto" },
	{ "arq_dc_tv", "TV Standard", NULL,
		"NTSC shows 60 fields a second, PAL 50, as a European console does. Auto takes the region's: PAL for Europe, "
		"NTSC for the others. Applies on Restart.",
		NULL, "system", CHOICES({ "Auto", NULL }, { "NTSC", NULL }, { "PAL", NULL }), "Auto" },
	{ "arq_dc_cpu", "CPU Emulation", NULL,
		"The recompiler is much faster; the interpreter is there for checking a problem. Applies on Restart.",
		NULL, "system", CHOICES({ "Recompiler", NULL }, { "Interpreter", NULL }), "Recompiler" },
	{ "arq_dc_gl_thread", "OpenGL Renderer Thread", NULL,
		"OpenGL. On: the renderer draws on a thread and OpenGL context of its own beside the emulation, sharing the "
		"frontend's where its EGL allows, which is faster with a core to spare. Off: it draws in the frontend's own "
		"context, on the emulation's thread, for a frontend whose shared contexts misbehave. Applies when a game next "
		"starts.",
		NULL, "system_performance", CHOICES({ "Off", NULL }, { "On", NULL }), "On" },
	{ "arq_dc_frame_late", "One Frame Late", NULL,
		"Faster when drawing is what slows the game down, for one frame more input lag: each picture is shown a frame "
		"after it was made. Auto does it only while the game runs too slowly or fast-forwards. Not with run-ahead. Needs "
		"the OpenGL Renderer Thread.",
		NULL, "system_performance", CHOICES({ "Auto", NULL }, { "Off", NULL }, { "On", NULL }), "Auto" },
	{ "arq_dc_frame_skip", "Frame Skip", NULL,
		"Leaves out drawing pictures to keep up: Auto when sound is about to run short, or this many after each picture "
		"shown. The game itself runs the same. Not with run-ahead.",
		NULL, "system_performance", CHOICES({ "Off", NULL }, { "Auto", NULL }, { "1", NULL }, { "2", NULL }, { "3", NULL }), "Off" },
	{ "arq_dc_renderer", "Renderer", NULL,
		"Auto draws on the GPU with whatever the frontend draws with (Vulkan or OpenGL), else on the CPU. Software "
		"draws on the CPU. Vulkan and OpenGL draw on the GPU, at the Resolution below, and leave the CPU much "
		"more time. Under a frontend with neither, the core opens an OpenGL of its own, at 1x. Applies when a "
		"game next starts.",
		NULL, "video", CHOICES({ "Auto", NULL }, { "Software", NULL }, { "Vulkan", NULL }, { "OpenGL", NULL }), "Auto" },
	{ "arq_dc_resolution", "Resolution", NULL,
		"How many times the console's resolution the Vulkan and OpenGL renderers draw at. Applies when a game next starts.",
		NULL, "video",
		CHOICES({ "1x", NULL }, { "2x", NULL }, { "3x", NULL }, { "4x", NULL }, { "5x", NULL }, { "6x", NULL }, { "7x", NULL }, { "8x", NULL }), "1x" },
	{ "arq_dc_texture_filtering", "Texture Filtering", NULL,
		"Exact blends a smooth texture's texels as the console does, to the last bit. Fast lets the GPU blend them, "
		"which is quicker on handheld GPUs and now and then a shade different. Auto follows the "
		"Mode (Fast in Fast and Turbo). "
		"For the Vulkan and OpenGL renderers.",
		NULL, "video", CHOICES({ "Auto", NULL }, { "Exact", NULL }, { "Fast", NULL }), "Auto" },
	{ "arq_dc_shading", "Shading", NULL,
		"Exact shades every pixel as the console does, to the last bit. Fast shades in the GPU's own arithmetic and "
		"blends smooth textures with its filter: much lighter on handheld GPUs, which the exact shading keeps busy in "
		"some games, and now and then a shade different. Auto follows the Mode (Fast in Fast "
		"and Turbo). For the Vulkan and OpenGL renderers.",
		NULL, "video", CHOICES({ "Auto", NULL }, { "Exact", NULL }, { "Fast", NULL }), "Auto" },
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
	{ "arq_dc_osk", "On-Screen Keyboard", NULL,
		"With a keyboard in a port, Select opens one over the picture (L3 with a twin stick in port A). Each stick moves "
		"over half of it and L2 and R2 type, or the D-pad and A. Y holds a key down, X deletes, Start enters, and L and R "
		"change pages. On a touch screen, touch the keys.",
		NULL, "input", CHOICES({ "Off", NULL }, { "On", NULL }), "On" },
	{ "arq_dc_osk_thumbs", "Two-Thumb Typing", NULL,
		"How two thumbs type on the on-screen keyboard. Buttons, for a controller without sticks: the D-pad moves over the "
		"left half and A, B, X and Y over the right, and L and R type.",
		NULL, "input", CHOICES({ "Sticks", NULL }, { "Buttons", NULL }), "Sticks" },
	{ "arq_dc_osk_type", "Keyboard Typing Buttons", NULL,
		"Which buttons type the highlighted keys. The other two change pages, or delete and hold with two thumbs on the "
		"buttons. Auto is L2 and R2 with sticks, L and R without.",
		NULL, "input", CHOICES({ "auto", "Auto" }, { "l_r", "L and R" }, { "l2_r2", "L2 and R2" }), "auto" },
	{ "arq_dc_osk_opacity", "Keyboard Opacity", NULL,
		"How much of the picture the on-screen keyboard's keys hide. At 100% nothing shows through.",
		NULL, "input", CHOICES(OSK_OPACITY_VALUES), "50" },
	{ "arq_dc_osk_place", "Keyboard Position", NULL,
		"Where the on-screen keyboard opens. Top is for games that show what is typed at the bottom. R3, or a touch on the "
		"arrow in its corner, moves it to the other end.",
		NULL, "input", CHOICES({ "bottom", "Bottom" }, { "top", "Top" }), "bottom" },
	{ "arq_dc_vmu_files", "VMU Files", NULL,
		"Shared keeps each socket's VMU in one file for every game, as the console's VMUs are: arqDC/vmu_A1.bin and so "
		"on in the saves folder. Per Game gives each game a set of its own. Applies on Restart.",
		NULL, "media", CHOICES({ "Shared", NULL }, { "Per Game", NULL }), "Shared" },
	{ "arq_dc_archives", "Archives", NULL,
		"How a disc in a .zip or .7z is read. In Place reads it from the archive as it is (a .7z, or a CHD inside, goes to "
		"RAM). RAM refuses a disc it has no room for; Compressed RAM needs about a quarter less. Applies when a game next "
		"starts.",
		NULL, "media", { { "In Place", NULL }, { "RAM", NULL }, { "RAM, compressed", "Compressed RAM" }, { "Storage", NULL }, { NULL, NULL } }, "In Place" },
	{ NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL },
};
static struct retro_core_options_v2 options = { categories, optionDefinitions };

// The VMU's screen: where (VMU_SCREEN_OFF and the others) and how big
static unsigned vmuPlace = VMU_SCREEN_OFF, vmuSize = VMU_SCREEN_MEDIUM;

static unsigned cableOption(void) {
	static const struct OptionChoice cables[] = { { "Composite", DC_CABLE_COMPOSITE }, { "RGB", DC_CABLE_RGB }, { "VGA", DC_CABLE_VGA } };
	return (unsigned) optionChoice(environ_cb, "arq_dc_cable", cables, 3, DC_CABLE_COMPOSITE);
}

// What a socket's option puts in it
static unsigned socketOption(unsigned port, unsigned socket) {
	// (names that last: optionValue keeps their addresses)
	static const char* const keys[MAPLE_PORTS][MAPLE_SOCKETS] = {
		{ "arq_dc_socket_A1", "arq_dc_socket_A2" }, { "arq_dc_socket_B1", "arq_dc_socket_B2" },
		{ "arq_dc_socket_C1", "arq_dc_socket_C2" }, { "arq_dc_socket_D1", "arq_dc_socket_D2" },
	};
	static const struct OptionChoice devices[] = { { "VMU", MAPLE_VMU }, { "Vibration Pack", MAPLE_VIBRATION }, { "Empty", MAPLE_EMPTY } };
	return (unsigned) optionChoice(environ_cb, keys[port][socket], devices, 3, socket ? MAPLE_VIBRATION : MAPLE_VMU);
}

// The sockets follow their options. While a game runs, a device is taken out (a VMU saved first) and the
// next put in a second later, as a player would: a game asks what is in a socket only after it has seen
// it empty. The frames left are in the machine's state, so run-ahead, rewind and netplay keep them.
enum { SWAP_FRAMES = 60 };
static void readSockets(bool running) {
	// (an arcade board's controls have no sockets)
	for (unsigned port = 0; port < MAPLE_PORTS && !arcadeLoaded(); ++port) {
		for (unsigned socket = 0; socket < MAPLE_SOCKETS; ++socket) {
			struct MapleSocket* K = &dc->maple.port[port].socket[socket];
			unsigned device = socketOption(port, socket);
			if (K->swap && --K->swap) {
				continue;
			}
			if (device == K->device) {
				continue;
			}
			if (running && K->device != MAPLE_EMPTY) {
				vmuSave(dc, true);
				K->swap = SWAP_FRAMES;
				device = MAPLE_EMPTY;
			} else if (device == MAPLE_VMU) {
				vmuPutIn(dc, port, socket);
			}
			dcSetSocket(dc, port, socket, device);
		}
	}
}

// The options read (every frame: the frontend says when one changed): the VMU's screen
static void readOptions(void) {
	optionsRefresh(environ_cb);
	static const struct OptionChoice places[] = {
		{ "Off", VMU_SCREEN_OFF }, { "Top Left", VMU_SCREEN_TOP_LEFT }, { "Top Right", VMU_SCREEN_TOP_RIGHT },
		{ "Bottom Left", VMU_SCREEN_BOTTOM_LEFT }, { "Bottom Right", VMU_SCREEN_BOTTOM_RIGHT }, { "Beside", VMU_SCREEN_BESIDE },
	};
	static const struct OptionChoice sizes[] = { { "Small", VMU_SCREEN_SMALL }, { "Medium", VMU_SCREEN_MEDIUM }, { "Large", VMU_SCREEN_LARGE } };
	vmuPlace = (unsigned) optionChoice(environ_cb, "arq_dc_vmu_screen", places, 6, VMU_SCREEN_OFF);
	vmuSize = (unsigned) optionChoice(environ_cb, "arq_dc_vmu_screen_size", sizes, 3, VMU_SCREEN_MEDIUM);
	controlsScreenKeyboard(dc && !arcadeLoaded() && !optionIs(environ_cb, "arq_dc_osk", "Off"), optionIs(environ_cb, "arq_dc_osk_thumbs", "Buttons"));
	static const struct OptionChoice typing[] = { { "auto", OSK_TYPE_AUTO }, { "l_r", OSK_TYPE_L_R }, { "l2_r2", OSK_TYPE_L2_R2 } };
	oskTypeWith((enum OskType) optionChoice(environ_cb, "arq_dc_osk_type", typing, 3, OSK_TYPE_AUTO));
	const char* percent = optionValue(environ_cb, "arq_dc_osk_opacity");
	oskOpacity(percent ? (unsigned) atoi(percent) : 50);
	oskAtTop(optionIs(environ_cb, "arq_dc_osk_place", "top"));
}

// The Mode's parts: Balanced and Fast work floats in the host's; Fast filters and shades in the GPU's own
// way unless Texture Filtering or Shading says otherwise
static bool modeIs(const char* mode) {
	return optionIs(environ_cb, "arq_dc_mode", mode) || (!strcmp(mode, "Fast") && !optionValue(environ_cb, "arq_dc_mode"));
}

// Turbo is Fast and more
static bool fastMode(void) {
	return modeIs("Fast") || modeIs("Turbo");
}

static bool fastGpuOption(const char* key) {
	return optionIs(environ_cb, key, "Fast") || (!optionIs(environ_cb, key, "Exact") && fastMode());
}

// The VMU screen's size shows only while the screen is on, the resolution and texture filtering only
// with a GPU renderer
static bool showOptions(void) {
	struct retro_core_option_display display = { "arq_dc_vmu_screen_size", !optionIs(environ_cb, "arq_dc_vmu_screen", "Off") };
	environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &display);
	struct retro_core_option_display resolution = { "arq_dc_resolution", !optionIs(environ_cb, "arq_dc_renderer", "Software") };
	environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &resolution);
	struct retro_core_option_display filtering = { "arq_dc_texture_filtering", !optionIs(environ_cb, "arq_dc_renderer", "Software") };
	environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &filtering);
	struct retro_core_option_display shading = { "arq_dc_shading", !optionIs(environ_cb, "arq_dc_renderer", "Software") };
	environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &shading);
	struct retro_core_option_display thread = { "arq_dc_gl_thread", !optionIs(environ_cb, "arq_dc_renderer", "Software") && !optionIs(environ_cb, "arq_dc_renderer", "Vulkan") };
	environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &thread);
	struct retro_core_option_display late = { "arq_dc_frame_late", thread.visible && !optionIs(environ_cb, "arq_dc_gl_thread", "Off") };
	environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &late);
	return true;
}

// ---- The GPU renderer: Arqulators' gfx on the frontend's Vulkan device or OpenGL context, the renders
// drawn there (src/gpu) and the picture drawn straight into the frontend's

// How many times the console's resolution the picture is (1 with the software renderer)
static int scale = 1;
#ifdef ARQ_DC_GPU
static struct retro_hw_render_callback hw;
static const struct retro_hw_render_interface_vulkan* vulkan;
static GfxDevice* device;
static struct Gpu* gpu;
// Compiled programs (GL program binaries, Vulkan pipelines) are kept in system/arqDC/cache, so a game
// started again doesn't compile them again.
static char cacheDir[4096];

static void gfxSaid(void* user, const char* message) {
	(void) user;
	if (log_cb) {
		log_cb(RETRO_LOG_WARN, "arqDC: gfx: %s\n", message);
	}
}

// The core's own context, where the frontend gives none (ownStart()), current on a thread of its own
static struct GfxEgl* ownEgl;

static void* glProc(const char* name) {
	return ownEgl ? gfxEglProc(ownEgl, name) : (void*) hw.get_proc_address(name);
}

// With OpenGL Renderer Thread, the context the renderer draws in on its thread, sharing the frontend's
// objects (gfx-egl.h), and the one its programs are built in beside it (gpuBuildBeside())
static struct GfxEgl *egl, *buildEgl;

static struct GfxGlOptions glOptions(void) {
	return (struct GfxGlOptions) { .getProcAddress = glProc, .log = gfxSaid, .cacheDirectory = cacheDir[0] ? cacheDir : NULL, .zeroToOne = true };
}

static GfxDevice* threadMake(void* user, char* error, size_t errorSize) {
	const struct GfxGlOptions options = glOptions();
	return gfxEglDevice(*(struct GfxEgl**) user, &options, error, errorSize);
}

static void threadDrop(void* user, GfxDevice* made) {
	gfxDestroy(made);
	gfxEglRelease(*(struct GfxEgl**) user);
}

static const struct GfxHost threadHost = { .make = threadMake, .drop = threadDrop, .user = &egl };
static const struct GfxHost buildHost = { .make = threadMake, .drop = threadDrop, .user = &buildEgl };

static void gpuStop(void) {
	if (dc) {
		dcSetRenderer(dc, NULL, NULL);
	}
	gpuDestroy(gpu);
	gpu = NULL;
	if (device) {
		gfxDestroy(device);
	}
	device = NULL;
	gfxEglDestroy(egl);
	gfxEglDestroy(buildEgl);
	egl = buildEgl = NULL;
}

// The renderer on the device the frontend's context gave, or why there's none (the CPU's renders are
// shown then)
static void gpuStart(GfxDevice* made, const char* error) {
	char why[256] = "";
	device = made;
	gpu = NULL;
	if (made && gfxCaps(made)->gl && (ownEgl || !optionIs(environ_cb, "arq_dc_gl_thread", "Off"))) {
		egl = gfxEglCreateShared(glProc, why, sizeof(why));
		gpu = egl ? gpuCreateThreaded(&threadHost, made, scale, why, sizeof(why)) : NULL;
		if (!gpu) {
			gfxEglDestroy(egl);
			egl = NULL;
			if (log_cb) {
				log_cb(RETRO_LOG_INFO, "arqDC: no OpenGL context for a renderer thread: %s\n", why);
			}
		}
	}
	if (made && !gpu && !ownEgl) {
		gpu = gpuCreate(made, scale, why, sizeof(why));
	}
	if (!gpu) {
		if (log_cb) {
			log_cb(RETRO_LOG_ERROR, "arqDC: GPU renderer: %s; the software renderer draws\n", made ? why : error);
		}
		return;
	}
	if (log_cb) {
		log_cb(RETRO_LOG_INFO, "arqDC: GPU renderer on %s, at %dx%s\n", gfxCaps(made)->renderer, scale, egl ? ", on a thread of its own" : "");
	}
	gpuSetFastFiltering(gpu, fastGpuOption("arq_dc_texture_filtering"));
	gpuSetFastShading(gpu, fastGpuOption("arq_dc_shading"));
	if (egl && cacheDir[0] && (buildEgl = gfxEglCreateShared(glProc, why, sizeof(why)))) {
		gpuBuildBeside(gpu, &buildHost);
	}
	if (dc) {
		dcSetRenderer(dc, gpuRender, gpu);
		dcSetRendererFetch(dc, gpuFetch);
		dcSetRendererLate(dc, egl != NULL);
	}
}

// Some frontends have no context for a core (small launchers on handhelds), and some take the request but
// never make one. The core then makes its own and the pictures are read back into the frame, as if the
// software renderer had drawn them. The context, the device that shows and what's on it stay on a thread of
// their own, so whatever the frontend has current on the core's is left alone; the core's waits for each job.
static struct {
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t changed;
	void (*job)(void);
	bool on, wanted, ended;
	GfxTexture* picture;
	// Two reads in turn: when late, a picture's is given a frame later, so the core needn't wait for the GPU
	GfxReadback* readback[2];
	unsigned turn;
	bool late, stays, pending;
	int width, height;
	bool shown;
} own;

static void* ownThread(void* unused) {
	(void) unused;
	pthread_mutex_lock(&own.lock);
	while (!own.ended) {
		if (own.job) {
			own.job();
			own.job = NULL;
			pthread_cond_broadcast(&own.changed);
		}
		if (!own.ended) {
			pthread_cond_wait(&own.changed, &own.lock);
		}
	}
	pthread_mutex_unlock(&own.lock);
	return NULL;
}

static void ownDo(void (*job)(void)) {
	pthread_mutex_lock(&own.lock);
	own.job = job;
	pthread_cond_broadcast(&own.changed);
	while (own.job) {
		pthread_cond_wait(&own.changed, &own.lock);
	}
	pthread_mutex_unlock(&own.lock);
}

static void ownRoom(int width, int height) {
	if (own.picture) {
		gfxDestroyTexture(device, own.picture);
	}
	for (unsigned i = 0; i < 2; ++i) {
		if (own.readback[i]) {
			gfxDestroyReadback(device, own.readback[i]);
		}
		own.readback[i] = width ? gfxCreateReadback(device, (size_t) width * (size_t) height * 4) : NULL;
	}
	own.picture = NULL;
	own.pending = false;
	own.width = width;
	own.height = height;
	if (width) {
		own.picture = gfxCreateTexture(device, &(struct GfxTextureInfo) { width, height, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET, 1 });
	}
}

static void ownMake(void) {
	char error[256] = "";
	const struct GfxGlOptions options = glOptions();
	ownEgl = gfxEglCreate(false, error, sizeof(error));
	GfxDevice* made = ownEgl ? gfxEglDevice(ownEgl, &options, error, sizeof(error)) : NULL;
	if (made && (strstr(gfxCaps(made)->renderer, "llvmpipe") || strstr(gfxCaps(made)->renderer, "softpipe"))) {
		// (OpenGL drawn by the CPU, slower than the software renderer)
		snprintf(error, sizeof(error), "no GPU behind OpenGL");
		gfxDestroy(made);
		made = NULL;
	}
	gpuStart(made, error);
}

static void ownUnmake(void) {
	if (device) {
		ownRoom(0, 0);
	}
	gpuStop();
	gfxEglDestroy(ownEgl);
	ownEgl = NULL;
}

static void ownStop(void) {
	own.wanted = false;
	if (!own.on) {
		return;
	}
	ownDo(ownUnmake);
	pthread_mutex_lock(&own.lock);
	own.ended = true;
	pthread_cond_broadcast(&own.changed);
	pthread_mutex_unlock(&own.lock);
	pthread_join(own.thread, NULL);
	pthread_mutex_destroy(&own.lock);
	pthread_cond_destroy(&own.changed);
	own.on = own.ended = false;
}

// Before the first frame, when the frontend's context would have come
static void ownStart(void) {
	own.wanted = own.late = own.stays = false;
	scale = 1;
	pthread_mutex_init(&own.lock, NULL);
	pthread_cond_init(&own.changed, NULL);
	own.on = pthread_create(&own.thread, NULL, ownThread, NULL) == 0;
	if (!own.on) {
		pthread_mutex_destroy(&own.lock);
		pthread_cond_destroy(&own.changed);
		return;
	}
	if (log_cb) {
		log_cb(RETRO_LOG_INFO, "arqDC: no OpenGL or Vulkan from the frontend; trying a context of the core's own\n");
	}
	ownDo(ownMake);
	if (!gpu) {
		ownStop();
	}
}

static void ownShow(void) {
	unsigned width, height;
	own.shown = false;
	if (!dcFramebuffer(dc, NULL, &width, &height) || width > MAX_WIDTH || height > MAX_HEIGHT) {
		return;
	}
	if (!own.picture || own.width != (int) width || own.height != (int) height) {
		ownRoom((int) width, (int) height);
	}
	if (!own.picture || !own.readback[0] || !own.readback[1] || !gpuShow(gpu, dc, own.picture)) {
		own.pending = false;
		return;
	}
	GfxReadback* now = own.readback[own.turn ^= 1];
	gfxReadTexture(device, now, own.picture, 0, 0, (int) width, (int) height);
	gfxFlush(device);
	const uint8_t* rgba = gfxReadbackWait(device, own.late && own.pending ? own.readback[own.turn ^ 1] : now);
	own.pending = true;
	if (!rgba) {
		return;
	}
	for (size_t i = 0; i < (size_t) width * height; ++i) {
		frame[i] = 0xFF000000 | (uint32_t) rgba[4 * i] << 16 | (uint32_t) rgba[4 * i + 1] << 8 | rgba[4 * i + 2];
	}
	own.shown = true;
}

// The picture in the frame, as dcFramebuffer() gives the software renderer's
static bool ownPicture(unsigned* width, unsigned* height) {
	ownDo(ownShow);
	*width = (unsigned) own.width;
	*height = (unsigned) own.height;
	return own.shown;
}

static void glReset(void) {
	char error[256] = "";
	ownStop();
	gpuStop();
	const struct GfxGlOptions options = glOptions();
	gpuStart(gfxGlCreate(&options, error, sizeof(error)), error);
}

static void vulkanReset(void) {
	char error[256] = "the frontend's Vulkan interface is missing or of another version";
	ownStop();
	gpuStop();
	vulkan = NULL;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void*) &vulkan) || !vulkan ||
	    vulkan->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN || vulkan->interface_version != RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION) {
		vulkan = NULL;
		gpuStart(NULL, error);
		return;
	}
	const struct GfxVkOptions options = { .log = gfxSaid, .cacheDirectory = cacheDir[0] ? cacheDir : NULL };
	gpuStart(gfxVkCreateLibretro(vulkan, &options, error, sizeof(error)), error);
}

static void contextDestroy(void) {
	ownStop();
	gpuStop();
	vulkan = NULL;
}

// The app's cache folder for compiled programs, or system/arqDC/cache under other frontends.
static void cacheFolder(void) {
	const char* const folder = arqCacheDirectory(environ_cb, "arqDC");
	snprintf(cacheDir, sizeof(cacheDir), "%s", folder ? folder : "");
}

// A context like the frontend's: GLES 3.0, or a 3.3 core profile (both run gfx's GLSL)
static bool askContext(void) {
	cacheFolder();
	unsigned preferred = RETRO_HW_CONTEXT_NONE;
	environ_cb(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
	bool core = preferred == RETRO_HW_CONTEXT_OPENGL_CORE || preferred == RETRO_HW_CONTEXT_OPENGL;
	hw = (struct retro_hw_render_callback) { 0 };
	hw.context_type = core ? RETRO_HW_CONTEXT_OPENGL_CORE : RETRO_HW_CONTEXT_OPENGLES3;
	hw.version_major = 3;
	hw.version_minor = core ? 3 : 0;
	hw.context_reset = glReset;
	hw.context_destroy = contextDestroy;
	hw.bottom_left_origin = true;
	if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		return true;
	}
	hw.context_type = core ? RETRO_HW_CONTEXT_OPENGLES3 : RETRO_HW_CONTEXT_OPENGL_CORE;
	hw.version_minor = core ? 0 : 3;
	if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		return true;
	}
	hw.context_type = RETRO_HW_CONTEXT_NONE;
	return false;
}

// The frontend's Vulkan device. Where the frontend lets the core have a say in making it, gfx asks for
// what it draws better with.
static bool askVulkan(void) {
	cacheFolder();
	hw = (struct retro_hw_render_callback) { 0 };
	hw.context_type = RETRO_HW_CONTEXT_VULKAN;
	hw.version_major = VK_API_VERSION_1_0;
	hw.context_reset = vulkanReset;
	hw.context_destroy = contextDestroy;
	if (!environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		hw.context_type = RETRO_HW_CONTEXT_NONE;
		return false;
	}
	struct retro_hw_render_context_negotiation_interface support = { RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN, 0 };
	if (environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &support) && support.interface_version >= 2) {
		static const VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "arqDC", 1, "arqDC", 1, VK_API_VERSION_1_1 };
		environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, (void*) gfxVkNegotiation(&app));
	}
	return true;
}

// The frontend's picture for this frame, w by h: with GL its frame buffer, drawn bottom row first as GL
// shows it; with Vulkan the image set_image hands over (pictureGiven)
static GfxTexture* pictureTarget(int w, int h) {
	if (!gpu) {
		return NULL;
	}
	if (hw.context_type == RETRO_HW_CONTEXT_VULKAN) {
		return gfxVkPicture(device, w, h, GFX_FORMAT_RGBA8);
	}
	return gfxGlScreen(device, (unsigned) hw.get_current_framebuffer(), w, h);
}

// Whether the frontend's OpenGL context is drawn in, here or for its picture: between frames it's the frontend's
static bool sharesGl(void) {
	return gpu && hw.context_type != RETRO_HW_CONTEXT_NONE && hw.context_type != RETRO_HW_CONTEXT_VULKAN;
}

static void pictureGiven(GfxTexture* picture) {
	if (hw.context_type == RETRO_HW_CONTEXT_VULKAN) {
		gfxVkShow(device, picture);
	} else {
		gfxGlPresent(device);
	}
}

// The renderer the options ask for, at its resolution, if the frontend gives it a context
static void askRenderer(void) {
	scale = 1;
	hw.context_type = RETRO_HW_CONTEXT_NONE;
	bool wantVulkan = optionIs(environ_cb, "arq_dc_renderer", "Vulkan"), wantGl = optionIs(environ_cb, "arq_dc_renderer", "OpenGL");
	if (!wantVulkan && !wantGl && !optionIs(environ_cb, "arq_dc_renderer", "Software")) {
		// Auto (or no answer): the frontend's own kind of context, OpenGL unless it draws with Vulkan
		unsigned preferred = RETRO_HW_CONTEXT_NONE;
		environ_cb(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
		wantVulkan = preferred == RETRO_HW_CONTEXT_VULKAN;
		wantGl = !wantVulkan;
	}
	if (!wantVulkan && !wantGl) {
		return;
	}
	own.wanted = true;
	const char* resolution = optionValue(environ_cb, "arq_dc_resolution");
	int asked = resolution ? atoi(resolution) : 1;
	asked = asked < 1 ? 1 : asked > 8 ? 8 : asked;
	if ((wantVulkan && askVulkan()) || (wantGl && askContext()) || (wantVulkan && askContext())) {
		scale = asked;
	} else {
		cacheFolder();
	}
}
#else
static void askRenderer(void) {
	scale = 1;
}
#endif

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
		// (with the region code the file had)
		static uint8_t written[DC_FLASH_SIZE];
		memcpy(written, dc->flash, DC_FLASH_SIZE);
		memcpy(written + DC_FLASH_SYSTEM, flashCode[0], DC_FLASH_REGION_CODE);
		memcpy(written + DC_FLASH_SYSTEM_COPY, flashCode[1], DC_FLASH_REGION_CODE);
		if (flashPath[0] && !vmuWriteWhole(flashPath, written, DC_FLASH_SIZE) && log_cb) {
			log_cb(RETRO_LOG_ERROR, "arqDC: couldn't save the flash in %s\n", flashPath);
		}
	}
}

// The console's region and TV standard as the options say, in the machine's flash. At load, the rate the
// frontend paces by starts at the standard's (later, followRate() tells it).
static void applyRegion(bool atLoad) {
	static const struct OptionChoice regions[] = {
		{ "Auto", -1 }, { "Japan", DC_REGION_JAPAN }, { "USA", DC_REGION_USA }, { "Europe", DC_REGION_EUROPE },
	};
	static const struct OptionChoice standards[] = { { "Auto", -1 }, { "NTSC", DC_TV_NTSC }, { "PAL", DC_TV_PAL } };
	int region = optionChoice(environ_cb, "arq_dc_region", regions, 4, -1);
	if (region < 0) {
		region = dcAutoRegion(dc);
	}
	int tv = optionChoice(environ_cb, "arq_dc_tv", standards, 3, -1);
	if (tv < 0) {
		tv = region == DC_REGION_EUROPE ? DC_TV_PAL : DC_TV_NTSC;
	}
	dcSetRegion(dc, region, tv);
	if (atLoad) {
		fps = tv == DC_TV_PAL ? 50.0 : FPS;
	}
	rateFrames = 0;
}

// The SPG's rate, once it has held one of its own for half a second (the boot ROM and the games set the
// video up in steps): the frontend is told, and paces by it. (The geometry goes again with the next
// picture.)
static void followRate(void) {
	double rate = dcFieldRate(dc);
	if (rate < 45 || rate > 65 || (rate > fps - 0.5 && rate < fps + 0.5)) {
		rateFrames = 0;
		return;
	}
	if (++rateFrames < 30) {
		return;
	}
	rateFrames = 0;
	fps = rate;
	struct retro_system_av_info info;
	retro_get_system_av_info(&info);
	if (environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info)) {
		aspect = 0;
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
	info->valid_extensions = "chd|gdi|cdi|cue|iso|ccd|mds|ecm|m3u|zip|7z";
	info->need_fullpath = true;
	info->block_extract = true;  // archives are read here (arq_dc_archives)
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	memset(info, 0, sizeof(*info));
	info->geometry.base_width = WIDTH;
	info->geometry.base_height = HEIGHT;
	info->geometry.max_width = MAX_FRAME_WIDTH * scale;
	info->geometry.max_height = MAX_HEIGHT * scale;
	info->geometry.aspect_ratio = 4.0f / 3.0f;
	info->timing.fps = fps;
	info->timing.sample_rate = SAMPLE_RATE;
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	controlsSetDevice(dc, port, device);
}

void retro_reset(void) {
	if (dc) {
		dc->cable = (uint8_t) cableOption();
		if (!arcadeLoaded()) {
			applyRegion(false);
		}
		dcReset(dc);
	}
}

// A file of the console's from the system folder: in its dc folder, as Flycast and ROCKNIX keep them, or
// else in the system folder itself, where some setups put them
static uint8_t* systemFile(const char* name, size_t* size) {
	char path[256];
	snprintf(path, sizeof(path), "dc/%s", name);
	uint8_t* data = arqSystemFile(environ_cb, path, size);
	return data ? data : arqSystemFile(environ_cb, name, size);
}

bool retro_load_game(const struct retro_game_info* game) {
	enum retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
	if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
		arqLoadError(environ_cb, log_cb, "arqDC", "the frontend can't show 32-bit pixels");
		return false;
	}
	size_t size;
	bool arcade = game && game->path && arcadeIsSet(game->path);
	dc = dcCreate();
	if (!dc) {
		arqLoadError(environ_cb, log_cb, "arqDC", "no memory for the machine");
		return false;
	}
	if (arcade) {
		char error[512];
		if (!arcadeOpen(dc, game->path, environ_cb, error, sizeof(error))) {
			arqLoadError(environ_cb, log_cb, "arqDC", "%s", error);
			dcDestroy(dc);
			dc = NULL;
			return false;
		}
		snprintf(gamePath, sizeof(gamePath), "%s", game->path);
	} else {
		uint8_t* bios = systemFile("dc_boot.bin", &size);
		if (!bios || !dcLoadBios(dc, bios, size)) {
			if (log_cb) {
				log_cb(bios ? RETRO_LOG_WARN : RETRO_LOG_INFO, "arqDC: %s; arqDC's own BIOS is used\n",
				       bios ? "dc_boot.bin isn't 2 MB" : "no dc_boot.bin in the system folder");
			}
			dcOwnBios(dc);
			dcSetClock(dc, dcLocalTime(time(NULL)));  // (the date the new flash says was set)
			dcNewFlash(dc);
		}
		free(bios);
	}
	askRenderer();
	uint8_t* flash = arcade ? NULL : systemFile("dc_flash.bin", &size);
	if (flash && !dcLoadFlash(dc, flash, size) && log_cb) {
		log_cb(RETRO_LOG_WARN, "arqDC: dc_flash.bin isn't 128 KB; left out\n");
	}
	free(flash);
	controlsStart(dc, environ_cb);
	discs = listed = discIndex = 0;
	lidOpen = false;
	if (game && game->path && !arcade) {
		char error[512];
		snprintf(gamePath, sizeof(gamePath), "%s", game->path);
		optionsRefresh(environ_cb);
		disc = openImage(gamePath, 0, true, error, sizeof(error));
		if (!disc) {
			arqLoadError(environ_cb, log_cb, "arqDC", "%s", error);
			dcDestroy(dc);
			dc = NULL;
			return false;
		}
		discs = listed = gdImageCount(arqDcImage(gamePath));
		dcInsertDisc(dc, gdImageToc(disc), readSector, disc);
	}
	readOptions();
	readSockets(false);
	dc->cable = (uint8_t) cableOption();
	dcSetLeanFloat(dc, !modeIs("Exact"));
	dcSetSoundEffects(dc, !modeIs("Turbo"));
	dcSetTaThread(dc, fastMode() && !getenv("ARQDC_NOTATHREAD"));
	dcSetSoundThread(dc, fastMode() && !getenv("ARQDC_NOSOUNDTHREAD"));
	dcSetRenderThreads(dc, fastMode() && !getenv("ARQDC_NORENDERTHREADS") ? 2 : 0);  // (the software renderer's tiles)
	if (!optionIs(environ_cb, "arq_dc_cpu", "Interpreter") && !dcSetRecompiler(dc, true)) {
		bool blocks = dcSetBlocks(dc, true);
		if (log_cb) {
			log_cb(RETRO_LOG_INFO, "arqDC: no recompiler for this CPU; the interpreter runs the games%s\n", blocks ? ", from blocks decoded once" : "");
		}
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
	if (arcade) {
		arcadeDescribe(environ_cb);
	} else {
		vmuOpen(dc, environ_cb, log_cb, name[0] ? name : NULL);
		openFlash();
		memcpy(flashCode[0], dc->flash + DC_FLASH_SYSTEM, DC_FLASH_REGION_CODE);
		memcpy(flashCode[1], dc->flash + DC_FLASH_SYSTEM_COPY, DC_FLASH_REGION_CODE);
		applyRegion(true);
		dcStampSettings(dc);
	}
	shown = 1;
	aspect = 4.0f / 3.0f;
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t num) {
	(void) type, (void) info, (void) num;
	return false;
}

void retro_unload_game(void) {
	if (dc && arcadeLoaded()) {
		arcadeSave(dc, true);
		dcSetRenderer(dc, NULL, NULL);
	} else if (dc) {
		vmuSave(dc, true);
		saveFlash(true);
		dcSetRenderer(dc, NULL, NULL);
	}
	arcadeClose();
	controlsStop();
#ifdef ARQ_DC_GPU
	ownStop();
#endif
	dcDestroy(dc);
	dc = NULL;
	gdImageClose(disc);
	disc = NULL;
	archiveClose(archive);
	archive = NULL;
}

unsigned retro_get_region(void) {
	return RETRO_REGION_NTSC;
}

static void cheatsApply(void);

static double secondsNow(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (double) now.tv_sec + (double) now.tv_nsec / 1e9;
}

// Whether the console's frames took this device longer than the console over the last second
static bool behind;
// Frames left until the last one the frontend ran without showing it is a second ago
static unsigned hiddenFrames;

// How full the frontend's sound buffer is, as it reports it while Frame Skip is on Auto
static bool soundActive, soundShort;
static unsigned soundFull;

static void soundBufferStatus(bool active, unsigned occupancy, bool underrunLikely) {
	soundActive = active;
	soundFull = occupancy;
	soundShort = underrunLikely;
}

// Frame Skip for the next frame: with Auto while the sound is about to run short (without a frontend that says
// so, while the console's frames take too long), at most two pictures in a row
static void frameSkip(void) {
	static const struct OptionChoice skips[] = { { "Auto", -1 }, { "1", 1 }, { "2", 2 }, { "3", 3 } };
	static int asked;
	int const skip = (int) optionChoice(environ_cb, "arq_dc_frame_skip", skips, 4, 0);
	if ((skip < 0) != (asked < 0)) {
		struct retro_audio_buffer_status_callback status = { skip < 0 ? soundBufferStatus : NULL };
		environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, &status);
		soundActive = false;
	}
	asked = skip;
	bool const low = soundActive ? soundShort || soundFull <= 33 : behind;
	dcSetFrameSkip(dc, hiddenFrames || oskOpen() ? 0 : skip < 0 ? (low ? 2 : 0) : (unsigned) skip);
}

// Whether pictures are shown a frame late, for speed (One Frame Late): on Auto while the frontend goes fast
// forward, or the console's frames have taken this device longer than the console over the last second. Not
// while the frontend runs frames it doesn't show (run-ahead), which are there to take a frame's delay away.
static bool showLater(double seconds) {
	static double spent;
	static unsigned frames;
	bool fast = false;
	int enabled = 3;
	if (environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &enabled) && !(enabled & 1)) {
		hiddenFrames = 60;
	} else if (hiddenFrames) {
		--hiddenFrames;
	}
	spent += seconds;
	if (++frames == 60) {
		double had = frames / dcFieldRate(dc);
		behind = spent > had * (behind ? 0.6 : 0.97);
		spent = 0;
		frames = 0;
	}
	if (hiddenFrames || optionIs(environ_cb, "arq_dc_frame_late", "Off")) {
		return false;
	}
	return optionIs(environ_cb, "arq_dc_frame_late", "On") || (behind || (environ_cb(RETRO_ENVIRONMENT_GET_FASTFORWARDING, &fast) && fast));
}

#ifdef ARQ_DC_GPU
// The same for the pictures read back. Most of a frame's time may be the wait for its picture, which is gone
// while they're late, so once behind they stay late for the rest of the game.
static void ownLate(bool later) {
	own.stays |= behind;
	own.late = later || (own.stays && !hiddenFrames && !optionIs(environ_cb, "arq_dc_frame_late", "Off"));
}
#endif

#ifdef ARQ_DC_GPU
// The on-screen keyboard over the GPU's picture. Drawn once on black and once on white: what it shows on black
// is its colours times their alpha, and how much less the white has changed is the alpha.
static void keyboardOver(GfxTexture* target, unsigned width, unsigned height) {
	if (!oskOpen()) {
		return;
	}
	static uint32_t* on;
	static size_t room;
	size_t count = (size_t) width * height;
	if (room < count) {
		free(on);
		on = malloc(2 * count * sizeof(*on));
		room = on ? count : 0;
		if (!on) {
			return;
		}
	}
	uint32_t* white = on + count;
	for (size_t i = 0; i < count; ++i) {
		on[i] = 0xFF000000;
		white[i] = 0xFFFFFFFF;
	}
	// (its rows: down to the one given at the top of the picture, from it on at the bottom)
	unsigned edge = oskDraw32(on, width, width, height);
	oskDraw32(white, width, width, height);
	unsigned first = oskIsAtTop() ? 0 : edge, rows = oskIsAtTop() ? edge : height - edge;
	for (size_t i = (size_t) first * width; i < (size_t) (first + rows) * width; ++i) {
		int through = (int) (white[i] >> 8 & 255) - (int) (on[i] >> 8 & 255);
		on[i] = (uint32_t) (255 - (through > 0 ? through : 0)) << 24 | (on[i] & 0xFFFFFF);
	}
	if (rows) {
		gpuOver(gpu, target, on + (size_t) first * width, width, rows, (const int[4]) { 0, (int) first * scale, (int) width * scale, (int) rows * scale });
	}
}
#endif

// The frames run so far, for wholeState()
static unsigned runs;

void retro_run(void) {
	++runs;
	double began = secondsNow();
#ifdef ARQ_DC_GPU
	if (own.wanted && dc) {
		ownStart();
	}
	if (sharesGl()) {
		gfxGlForget(device);  // (the frontend has drawn since)
	}
#endif
	input_poll_cb();
	if (dc) {
		readOptions();
		readSockets(true);
		controlsRead(dc, input_state_cb, shown);
		arcadeRead(dc, input_state_cb);
		cheatsApply();
		frameSkip();
		dcRunFrame(dc);
		followRate();
		controlsRumble(dc);
		if (arcadeLoaded()) {
			arcadeSave(dc, false);
		} else {
			vmuSave(dc, false);
			saveFlash(false);
		}
	}
	unsigned width = WIDTH, height = HEIGHT;
#ifdef ARQ_DC_GPU
	bool onGpu = gpu && !own.on;
	if (gpu) {
		gpuSetFastFiltering(gpu, fastGpuOption("arq_dc_texture_filtering"));
		gpuSetFastShading(gpu, fastGpuOption("arq_dc_shading"));
	}
#else
	bool onGpu = false;
#endif
	// (on the GPU, the picture is drawn there: here only its size; and of one left out too)
	bool on = false, again = dc && dcFrameLeftOut(dc);
#ifdef ARQ_DC_GPU
	if (dc && own.on && !again) {
		on = ownPicture(&width, &height);
		ownLate(showLater(secondsNow() - began));
	} else
#endif
	on = dc && dcFramebuffer(dc, onGpu || again ? NULL : frame, &width, &height) && width <= MAX_WIDTH && height <= MAX_HEIGHT;
	if (!on) {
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
	if (frameWidth != width && !onGpu && !again) {
		for (unsigned y = height; y-- > 0;) {
			memmove(&frame[(size_t) y * frameWidth], &frame[(size_t) y * width], width * sizeof(frame[0]));
		}
	}
	vmuDraw(frame, frameWidth, width, height, place, vmuSize, lcd);
	shown = (double) width / frameWidth;
	float wanted = (float) (4.0 / 3.0 * frameWidth / width);
	if (wanted != aspect) {
		aspect = wanted;
		struct retro_game_geometry geometry = { frameWidth * scale, height * scale, MAX_FRAME_WIDTH * scale, MAX_HEIGHT * scale, aspect };
		environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
	}
	if (again) {
		showLater(secondsNow() - began);
#ifdef ARQ_DC_GPU
		if (sharesGl()) {
			gfxGlPresent(device);  // (it draws the last picture again)
		}
#endif
		video_cb(NULL, frameWidth * scale, height * scale, onGpu ? 0 : frameWidth * sizeof(frame[0]));
		goto shownAgain;
	}
#ifdef ARQ_DC_GPU
	GfxTexture* target = onGpu ? pictureTarget((int) frameWidth * scale, (int) height * scale) : NULL;
	if (target) {
		if (!on || !gpuShow(gpu, dc, target)) {
			gfxClearTexture(device, target, (const float[4]) { 0, 0, 0, 1 });
		}
		unsigned area[4];
		if (lcd && vmuArea(frameWidth, width, height, place, vmuSize, area)) {
			int to[4] = { (int) area[0] * scale, (int) area[1] * scale, (int) area[2] * scale, (int) area[3] * scale };
			gpuPixels(gpu, target, frame + (size_t) area[1] * frameWidth + area[0], area[2], area[3], frameWidth, to);
		}
		keyboardOver(target, frameWidth, height);
		// (before the frontend's part, which may wait for the display)
		gpuSetShowLater(gpu, dc && showLater(secondsNow() - began));
		pictureGiven(target);
		video_cb(RETRO_HW_FRAME_BUFFER_VALID, frameWidth * scale, height * scale, 0);
	} else if (onGpu) {
		if (sharesGl()) {
			gfxGlPresent(device);
		}
		video_cb(NULL, frameWidth * scale, height * scale, 0);  // (the last picture again)
	} else
#endif
	{
		oskDraw32(frame, frameWidth, frameWidth, height);
#ifdef ARQ_DC_GPU
		if (!own.on)
#endif
		if (dc) {
			showLater(secondsNow() - began);  // (for Frame Skip, whether the console's frames take too long)
		}
		video_cb(frame, frameWidth, height, frameWidth * sizeof(frame[0]));
	}
shownAgain:;
	size_t samples = dcTakeAudio(dc, sound, AICA_OUT_MAX);
	if (samples) {
		audio_batch_cb(sound, samples);
	}
}

size_t retro_serialize_size(void) {
	return dc ? dcStateSize(dc) + OSK_STATE_SIZE : 0;
}

// Run-ahead goes back to its states at once and draws again whatever it went past, and netplay's go to
// another machine every frame: neither needs the picture that is only on the GPU, whose reading back takes
// longer than a frame on slow devices. Any other state does, and any of a frontend that doesn't say, but for
// rewind, whose states are given as normal ones: from the third state on, each within a second of the last,
// they come as it makes them, and it goes back to them while the GPU may still have the picture.
static bool wholeState(void) {
	int context = RETRO_SAVESTATE_CONTEXT_NORMAL;
	if (environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &context) && context != RETRO_SAVESTATE_CONTEXT_NORMAL) {
		return false;
	}
	static unsigned savedAt, following;
	following = runs - savedAt <= 60 ? following + 1 : 0;
	savedAt = runs;
	return following < 2;
}

bool retro_serialize(void* data, size_t size) {
	if (!dc || size < dcStateSize(dc) + OSK_STATE_SIZE) {
		return false;
	}
	oskSave((uint8_t*) data + dcStateSize(dc));
	if (wholeState()) {
#ifdef ARQ_DC_GPU
		if (sharesGl()) {
			gfxGlForget(device);
		}
#endif
		dcStateSaveWhole(dc, data);
#ifdef ARQ_DC_GPU
		if (sharesGl()) {
			gfxGlPresent(device);  // (the frontend's context is its own again)
		}
#endif
	} else {
		dcStateSave(dc, data);
	}
	return true;
}

// The on-screen keyboard's part, after the machine's: none in an older state, which closes it
static bool keyboardLoaded(const void* data, size_t size) {
	oskLoad((const uint8_t*) data + dcStateSize(dc), size - dcStateSize(dc));
	return true;
}

bool retro_unserialize(const void* data, size_t size) {
	const struct Maple* M = dc && !arcadeLoaded() ? dcStateMaple(dc, data, size) : NULL;
	if (!M) {
		return dc && dcStateLoad(dc, data, size) && keyboardLoaded(data, size);
	}
	// A state's VMU replaces a socket's, and its file, only where the state has a VMU in that socket and the
	// option still puts one there. What a VMU that isn't in use then holds is an older copy than its file.
	bool used[MAPLE_PORTS][MAPLE_SOCKETS], leaves = false;
	for (unsigned port = 0; port < MAPLE_PORTS; ++port) {
		for (unsigned socket = 0; socket < MAPLE_SOCKETS; ++socket) {
			used[port][socket] = M->port[port].socket[socket].device == MAPLE_VMU && socketOption(port, socket) == MAPLE_VMU;
			leaves |= !used[port][socket] && dc->maple.port[port].socket[socket].device == MAPLE_VMU;
		}
	}
	if (leaves) {
		vmuSave(dc, true);
	}
	if (!dcStateLoad(dc, data, size)) {
		return false;
	}
	vmuStateLoaded(dc, used);
	return keyboardLoaded(data, size);
}

// Cheats from the frontend: writes to system RAM, made again before every frame. A code is one or more
// pairs of hex numbers, an address and a value, split by spaces, plus signs, semicolons or new lines. The
// address's top byte gives the write's size, as in the cheat devices' plain codes: 00 a byte, 01 a
// halfword, 02 a word, at the RAM's offset in its low 24 bits; a plain RAM address (0C, 8C or AC in its
// top byte) writes a word. "ADDRESS:VALUE" works too, sized by the value's digits (2, 4 or 8).
enum { CHEAT_WRITES = 1024 };
struct CheatWrite {
	unsigned index;
	uint32_t offset, value;
	uint8_t size;
};
static struct CheatWrite cheatWrites[CHEAT_WRITES];
static size_t cheatCount;

static void cheatsApply(void) {
	if (!dc) {
		return;
	}
	for (size_t i = 0; i < cheatCount; i++) {
		struct CheatWrite const* w = &cheatWrites[i];
		uint32_t const offset = w->offset & dc->ramMask & ~(uint32_t) (w->size - 1);
		uint8_t bytes[4] = { (uint8_t) w->value, (uint8_t) (w->value >> 8), (uint8_t) (w->value >> 16),
			(uint8_t) (w->value >> 24) };
		if (memcmp(dc->ram + offset, bytes, w->size)) {
			memcpy(dc->ram + offset, bytes, w->size);
			// What was compiled or decoded from these bytes goes, as for any write by the CPU
			dcRamWritten(dc, 0x0C000000 + offset, w->size);
		}
	}
}

static void cheatsDrop(unsigned index) {
	size_t kept = 0;
	for (size_t i = 0; i < cheatCount; i++) {
		if (cheatWrites[i].index != index) {
			cheatWrites[kept++] = cheatWrites[i];
		}
	}
	cheatCount = kept;
}

void retro_cheat_reset(void) {
	cheatCount = 0;
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	cheatsDrop(index);
	if (!enabled || !code) {
		return;
	}
	char const* p = code;
	for (;;) {
		while (*p && !((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))) {
			p++;
		}
		if (!*p) {
			return;
		}
		char* end;
		uint32_t address = (uint32_t) strtoul(p, &end, 16);
		bool const colon = *end == ':';
		p = end;
		while (*p && !((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))) {
			p++;
		}
		if (!*p) {
			return;
		}
		uint32_t const value = (uint32_t) strtoul(p, &end, 16);
		size_t const digits = (size_t) (end - p);
		p = end;
		uint8_t size;
		if (colon) {
			size = digits <= 2 ? 1 : digits <= 4 ? 2 : 4;
		} else if ((address >> 24 & 0x1E) == 0x0C) {
			size = 4;  // (0D too, for an arcade board's 32 megabytes)
		} else {
			unsigned const kind = address >> 24;
			if (kind > 2) {
				continue;  // a device's conditional or other code this doesn't do
			}
			size = (uint8_t) (1 << kind);
		}
		if (cheatCount < CHEAT_WRITES) {
			uint32_t const offset = address >> 24 > 2 ? address & 0x01FFFFFF : address & 0x00FFFFFF;
			cheatWrites[cheatCount++] = (struct CheatWrite) { index, offset, value, size };
		}
	}
}

void* retro_get_memory_data(unsigned id) {
	return id == RETRO_MEMORY_SYSTEM_RAM && dc ? dc->ram : NULL;
}

size_t retro_get_memory_size(unsigned id) {
	return id == RETRO_MEMORY_SYSTEM_RAM && dc ? (size_t) dc->ramMask + 1 : 0;
}
