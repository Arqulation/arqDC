/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// dcrun --bios folder [--disc image] [--frames n] [--trace n] [--trace-regs n] [--shot file.ppm] [--packets]
//       [--press button@frame ...] [--clock now|seconds] [--device port=kind ...] [--socket A1=kind ...]
//       [--vmu A1=file ...] [--lcd] [--flash file] [--wav file.wav] [--aica-writes n] [--jit] [--hashes n]
//       [--gpu vulkan|gl] [--fast-gpu] [--fast-shading] [--lean-float] [--no-effects] [--frame-skip n] [--ta-thread] [--scale n] [--state-save frame:file] [--save-every n] [--state-load file] [--runahead] [--io-from frame]
//       [--region auto|japan|usa|europe] [--tv auto|ntsc|pal] [--reset frame]
// Runs the Dreamcast headless from its boot ROM (dc_boot.bin, and dc_flash.bin if it is there, in the
// folder given), with a disc in the drive if one is given (arqulators/disc/gdimage.h's kinds), and says where
// the CPU got to: its registers, and the addresses it read or wrote that no part of the machine
// answers yet. With --trace, the first n instructions as they run (--trace-regs: with the registers
// before each); with --shot, the framebuffer at the end, as a PPM picture (--shots n: also every n
// frames, as video RAM holds it, to <shot>-<frame>.ppm); with --packets, each packet command the
// drive takes, as it takes it. --press
// holds a button of the controller on port 0 (a, b, x, y, start, up, down, left, right) for 6 fields
// from the field given. --clock sets the AICA's clock: to the host's local time, or to seconds since
// 1950 (otherwise it starts at 1 January 2000), and stamps the flash's settings with it as the core
// does (dcStampSettings). --device puts a device in a port (A to D: controller,
// arcade, twin, racing, pedals, fishing, gun, mouse, keyboard or none; A has a controller unless told),
// --socket puts a VMU, a vibration pack or nothing (vmu, pack, empty) in a socket (A1 is port A's
// first; all are empty unless told), and --vmu gives a socket's VMU a file: read at the start
// (formatted as a new VMU when it isn't there) and written back at the end if the console wrote to it.
// --aica-writes shows the first n writes to the AICA's registers other than the timers' and the
// interrupts', from either CPU, and how many each made to the slots, the common registers and the DSP.
// --wav writes the sound to a WAV file (44.1 kHz, 16-bit stereo); dcrun always says how loud it was.
// --flash keeps the flash in a file of its own: read from it when it is there (else dc_flash.bin from the
// BIOS's folder), and written to it at the end if the console changed the flash.
// --region and --tv set the console's region and TV standard as the core's options do (auto: the flash's
// region when the disc is made for it, else one the disc is made for; the region's standard), in the
// machine's flash alone: a --flash file keeps its own code.
// --reset turns the machine off and on again at the frame given: the RAM cleared, the flash or an arcade
// board's battery-backed RAM and its EEPROMs kept (a game's second power-on, after its first wrote its
// settings).
// --lcd shows port A's first VMU's screen at the end, as it is stored (a game's reads turned half round:
// the VMU sits upside down in a controller).
// --jit runs the SH-4 recompiler (src/jit) where it can; --hashes shows, every n frames, the clocks, the
// PC and a hash of main RAM and video RAM, to set a run with the recompiler beside one without.
// --no-blocks runs the interpreter an instruction at a time, as before it had blocks (sh4/blocks.inc).
// --gpu draws the renders on the GPU (src/gpu) with Vulkan or GL (a GLES 3.0 context of EGL's own, with
// no window), at --scale times the console's resolution; --shot then gives the GPU's picture, that many
// times as big.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dc.h"
#include "board/romset.h"
#include "gdimage.h"
#ifdef ARQ_DC_GPU
#include "gfx-egl.h"
#include "gfx-vulkan.h"
#include "gpu/gpu.h"

static void gfxSaid(void* user, const char* message) {
	(void) user;
	fprintf(stderr, "dcrun: gfx: %s\n", message);
}
#endif

// --shots: the framebuffer as it is in video RAM, every n frames, to <shot>-<frame>.ppm
static void saveShot(struct DC* dc, const char* shot, long frame) {
	static uint32_t pixels[DC_SHOT_MAX];
	unsigned w, h;
	char path[1024];
	snprintf(path, sizeof(path), "%s-%05ld.ppm", shot, frame);
	FILE* f = dcFramebuffer(dc, pixels, &w, &h) ? fopen(path, "wb") : NULL;
	if (!f) {
		return;
	}
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (unsigned i = 0; i < w * h; ++i) {
		uint8_t rgb[3] = { (uint8_t) (pixels[i] >> 16), (uint8_t) (pixels[i] >> 8), (uint8_t) pixels[i] };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
}

#ifdef ARQ_DC_GPU
// The GPU's picture, read back, to path
static void gpuShot(GfxDevice* device, struct Gpu* gpu, struct DC* dc, int scale, const char* shot) {
	unsigned w, h;
	GfxTexture* picture = NULL;
	GfxReadback* readback = NULL;
	const uint8_t* rgba = NULL;
	if (dcFramebuffer(dc, NULL, &w, &h)) {
		w *= (unsigned) scale;
		h *= (unsigned) scale;
		picture = gfxCreateTexture(device, &(struct GfxTextureInfo) { (int) w, (int) h, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET, 1 });
		readback = gfxCreateReadback(device, (size_t) w * h * 4);
	}
	if (picture && readback && gpuShow(gpu, dc, picture)) {
		gfxReadTexture(device, readback, picture, 0, 0, (int) w, (int) h);
		rgba = gfxReadbackWait(device, readback);
	}
	FILE* f = rgba ? fopen(shot, "wb") : NULL;
	if (f) {
		fprintf(f, "P6\n%u %u\n255\n", w, h);
		for (size_t i = 0; i < (size_t) w * h; ++i) {
			fwrite(rgba + 4 * i, 1, 3, f);
		}
		fclose(f);
		printf("picture: %ux%u in %s (GPU)\n", w, h, shot);
	} else {
		printf("no picture from the GPU (%s)\n", rgba ? "can't write the file" : "the video output is off");
	}
	if (picture) {
		gfxDestroyTexture(device, picture);
	}
	if (readback) {
		gfxDestroyReadback(device, readback);
	}
}
#endif

// FNV-1a, for --hashes
// The monotonic clock in seconds
static double seconds(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double) t.tv_sec + (double) t.tv_nsec / 1e9;
}

static uint64_t hash(const uint8_t* data, size_t size) {
	uint64_t h = 0xCBF29CE484222325ull;
	for (size_t i = 0; i < size; ++i) {
		h = (h ^ data[i]) * 0x100000001B3ull;
	}
	return h;
}

// A file in a folder (NULL: name is the path)
static uint8_t* readFile(const char* folder, const char* name, size_t* size) {
	char path[4096];
	snprintf(path, sizeof(path), "%s%s%s", folder ? folder : "", folder ? "/" : "", name);
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* data = n > 0 ? malloc((size_t) n) : NULL;
	if (!data || fread(data, 1, (size_t) n, f) != (size_t) n) {
		free(data);
		fclose(f);
		return NULL;
	}
	fclose(f);
	*size = (size_t) n;
	return data;
}

// The presses asked for: a button held for 6 fields from a field
enum { PRESSES_MAX = 64, PRESS_FIELDS = 6, PRESS_COIN = 1 << 16 };
static struct {
	uint32_t button;
	long field;
} presses[PRESSES_MAX];
static unsigned pressCount;

// A table of accesses (struct DC's unmapped[] or io[]): the busiest first, then by address
static void showTally(const struct DCUnmapped* table, uint32_t count, const char* what) {
	static struct DCUnmapped sorted[DC_UNMAPPED_KEPT];
	uint32_t kept = 0;
	for (uint32_t i = 0; i < DC_UNMAPPED_KEPT; ++i) {
		if (table[i].count) {
			sorted[kept++] = table[i];
		}
	}
	for (uint32_t i = 1; i < kept; ++i) {
		struct DCUnmapped u = sorted[i];
		uint32_t j = i;
		for (; j > 0 && (sorted[j - 1].count < u.count || (sorted[j - 1].count == u.count && sorted[j - 1].address > u.address)); --j) {
			sorted[j] = sorted[j - 1];
		}
		sorted[j] = u;
	}
	uint32_t shown = kept < 40 ? kept : 40;
	printf("%u %s, at %u%s places; the busiest %u:\n", (unsigned) count, what, (unsigned) kept, kept * 4 >= DC_UNMAPPED_KEPT * 3 ? " or more" : "",
		(unsigned) shown);
	for (uint32_t i = 0; i < shown; ++i) {
		const struct DCUnmapped* u = &sorted[i];
		printf("  %-5s %u bytes at %08X  x%u\n", u->write ? "write" : "read", (unsigned) u->size, (unsigned) u->address, (unsigned) u->count);
	}
}

static bool addPress(const char* arg) {
	static const struct {
		const char* name;
		uint32_t button;
	} names[] = { { "a", MAPLE_A }, { "b", MAPLE_B }, { "x", MAPLE_X }, { "y", MAPLE_Y }, { "start", MAPLE_START },
	              { "up", MAPLE_UP }, { "down", MAPLE_DOWN }, { "left", MAPLE_LEFT }, { "right", MAPLE_RIGHT },
	              { "coin", PRESS_COIN } };
	const char* at = strchr(arg, '@');
	if (!at || pressCount == PRESSES_MAX) {
		return false;
	}
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
		if (strlen(names[i].name) == (size_t) (at - arg) && !strncmp(arg, names[i].name, (size_t) (at - arg))) {
			presses[pressCount].button = names[i].button;
			presses[pressCount++].field = strtol(at + 1, NULL, 0);
			return true;
		}
	}
	return false;
}

static uint32_t buttonsAt(long field) {
	uint32_t buttons = 0;
	for (unsigned i = 0; i < pressCount; ++i) {
		if (field >= presses[i].field && field < presses[i].field + PRESS_FIELDS) {
			buttons |= presses[i].button;
		}
	}
	return buttons;
}

// A port's letter (A to D), or a socket's (A1 to D2): its numbers, false if it isn't one
static bool portName(const char* name, unsigned* port, unsigned* socket) {
	if (name[0] < 'A' || name[0] > 'D') {
		return false;
	}
	*port = (unsigned) (name[0] - 'A');
	if (!socket) {
		return name[1] == 0 || name[1] == '=';
	}
	if (name[1] < '1' || name[1] > '2' || (name[2] != 0 && name[2] != '=')) {
		return false;
	}
	*socket = (unsigned) (name[1] - '1');
	return true;
}

static bool setDevice(struct DC* dc, const char* arg) {
	static const char* const kinds[MAPLE_DEVICES] = { "none", "controller", "arcade", "twin", "racing", "pedals", "fishing", "gun", "mouse", "keyboard" };
	unsigned port;
	const char* is = strchr(arg, '=');
	if (!is || !portName(arg, &port, NULL)) {
		return false;
	}
	for (unsigned i = 0; i < MAPLE_DEVICES; ++i) {
		if (!strcmp(is + 1, kinds[i])) {
			dcSetDevice(dc, port, i);
			return true;
		}
	}
	return false;
}

static bool setSocket(struct DC* dc, const char* arg) {
	static const char* const kinds[MAPLE_SOCKET_DEVICES] = { "empty", "vmu", "pack", "mic" };
	unsigned port, socket;
	const char* is = strchr(arg, '=');
	if (!is || !portName(arg, &port, &socket)) {
		return false;
	}
	for (unsigned i = 0; i < MAPLE_SOCKET_DEVICES; ++i) {
		if (!strcmp(is + 1, kinds[i])) {
			dcSetSocket(dc, port, socket, i);
			return true;
		}
	}
	return false;
}

// The VMUs given files
static struct {
	unsigned port, socket;
	const char* path;
} vmuFiles[MAPLE_PORTS * MAPLE_SOCKETS];
static unsigned vmuFileCount;

static bool openVmu(struct DC* dc, const char* arg) {
	unsigned port, socket;
	const char* is = strchr(arg, '=');
	if (!is || !portName(arg, &port, &socket) || vmuFileCount == MAPLE_PORTS * MAPLE_SOCKETS) {
		return false;
	}
	struct MapleVmu* V = dcVmu(dc, port, socket);
	FILE* f = fopen(is + 1, "rb");
	size_t got = f ? fread(V->flash, 1, sizeof(V->flash), f) : 0;
	if (f) {
		fclose(f);
	}
	if (got != sizeof(V->flash)) {
		if (f) {
			fprintf(stderr, "dcrun: %s isn't a VMU's 128 KB; a new VMU in its place\n", is + 1);
		}
		dcFormatVmu(dc, port, socket);
	}
	V->changed = false;
	vmuFiles[vmuFileCount].port = port;
	vmuFiles[vmuFileCount].socket = socket;
	vmuFiles[vmuFileCount++].path = is + 1;
	return true;
}

static bool readSector(void* image, uint32_t fad, uint8_t* sector) {
	return gdImageRead(image, fad, sector);
}

static void showPacket(const struct DC* dc, const uint8_t* packet) {
	printf("frame %llu: packet", (unsigned long long) dc->frames);
	for (unsigned i = 0; i < 12; ++i) {
		printf(" %02X", packet[i]);
	}
	printf("%s (unit %u, head at FAD %u)\n", dc->gdrom.features & 1 ? " by DMA" : "", (unsigned) dc->gdrom.unit, (unsigned) dc->gdrom.head);
}

static void put16(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t) v;
	p[1] = (uint8_t) (v >> 8);
}

static void put32(uint8_t* p, uint32_t v) {
	put16(p, v);
	put16(p + 2, v >> 16);
}

// A WAV file's header for samples stereo 16-bit samples at 44.1 kHz (written again at the end, with the
// count)
static void writeWavHeader(FILE* f, uint32_t samples) {
	uint8_t h[44];
	uint32_t data = samples * 4;
	memcpy(h, "RIFF", 4);
	put32(h + 4, 36 + data);
	memcpy(h + 8, "WAVEfmt ", 8);
	put32(h + 16, 16);
	put16(h + 20, 1);
	put16(h + 22, 2);
	put32(h + 24, 44100);
	put32(h + 28, 44100 * 4);
	put16(h + 32, 4);
	put16(h + 34, 16);
	memcpy(h + 36, "data", 4);
	put32(h + 40, data);
	fseek(f, 0, SEEK_SET);
	fwrite(h, 1, sizeof(h), f);
	fseek(f, 0, SEEK_END);
}

// The AICA's register writes: shown until there have been aicaShowLeft (the DSP's buffers, the timers'
// acknowledgements, the interrupt registers and the main CPU's zeros, its clearing, aren't shown), and counted by where they go (the slots,
// the common registers, the DSP) and who made them (the main CPU, the ARM), the common ones each
static long aicaShowLeft;
static bool aicaTraced;
static unsigned long aicaWrites[3][2];
static unsigned long aicaCommonWrites[0x200];

static void showAicaWrite(void* user, uint32_t r, unsigned size, uint32_t v, bool arm) {
	struct DC* dc = user;
	r &= 0x7FFF;
	unsigned where = r < 0x2800 ? 0 : r < 0x3000 ? 1 : 2;
	++aicaWrites[where][arm];
	if (where == 1) {
		++aicaCommonWrites[(r - 0x2800) >> 2];
	}
	bool quiet = where == 2 || (!arm && !v) || (r >= 0x2890 && r < 0x28C0) || (r & ~3u) == 0x2D00 || (r & ~3u) == 0x2D04;
	if (aicaShowLeft > 0 && !quiet) {
		--aicaShowLeft;
		printf("frame %llu: %s writes %0*X to H'%04X", (unsigned long long) dc->frames, arm ? "the ARM" : "the CPU", (int) size * 2, (unsigned) v, (unsigned) r);
		if (r < 0x2000) {
			printf(" (slot %u, H'%02X)", (unsigned) (r >> 7), (unsigned) (r & 0x7F));
		}
		printf("\n");
	}
}

// Writes the machine's state to path, saying so with the frame.
static void saveState(struct DC* dc, const char* path, long frame) {
	size_t size = dcStateSize(dc);
	uint8_t* state = malloc(size);
	FILE* out = state ? fopen(path, "wb") : NULL;
	if (out) {
		dcStateSaveWhole(dc, state);
		bool ok = fwrite(state, 1, size, out) == size;
		ok = fclose(out) == 0 && ok;
		printf("state: %s %s at frame %ld (%zu bytes)\n", ok ? "saved in" : "couldn't write", path, frame, size);
	} else {
		fprintf(stderr, "dcrun: can't write %s\n", path);
	}
	free(state);
}

int main(int argc, char** argv) {
	const char* bios = NULL;
	const char* shot = NULL;
	long shots = 0;
	const char* discPath = NULL;
	bool packets = false;
	const char* clock = NULL;
	const char* flashPath = NULL;
	// --region, --tv
	const char* regionName = "auto";
	const char* tvName = "auto";
	const char* wavPath = NULL;
	long frames = 60, trace = 0;
	bool traceRegs = false;
	long traceUntil = -1;  // --trace-until: the trace stops at this PC, only its last lines printed
	bool lcd = false;
	bool jit = false, noBlocks = false;
	unsigned frameSkip = 0;
	bool noEffects = false, leanFloat = false, taThread = false, fastGpu = false, fastShading = false;
	long hashes = 0;
	const char* gpuName = NULL;
	int scale = 1;
	// --state-load file, --state-save frame:file
	const char* stateLoad = NULL;
	const char* stateSave = NULL;
	long stateSaveAt = 0;
	// --save-every n: a state saved and dropped every n frames, which should change nothing
	long saveEvery = 0;
	// --runahead: each frame is run, taken back with a state and run again, as a frontend's run-ahead does
	bool runAhead = false;
	// --io-from frame: the machine's registers' accesses counted from then on
	long ioFrom = -1;
	// --device, --socket and --vmu, done once the machine is made
	const char* later[64][2];
	unsigned laterCount = 0;
	// --set zip: an arcade board's game, found in the zip by its files' CRCs (its BIOS in --bios's folder)
	const char* setPath = NULL;
	struct BoardImage set = { 0 };
	long resetAt = -1;
	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--bios") && i + 1 < argc) {
			bios = argv[++i];
		} else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
			frames = strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--disc") && i + 1 < argc) {
			discPath = argv[++i];
		} else if (!strcmp(argv[i], "--set") && i + 1 < argc) {
			setPath = argv[++i];
		} else if (!strcmp(argv[i], "--reset") && i + 1 < argc) {
			resetAt = strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--press") && i + 1 < argc) {
			if (!addPress(argv[++i])) {
				bios = NULL;
				break;
			}
		} else if (!strcmp(argv[i], "--clock") && i + 1 < argc) {
			clock = argv[++i];
		} else if (!strcmp(argv[i], "--packets")) {
			packets = true;
		} else if (!strcmp(argv[i], "--lcd")) {
			lcd = true;
		} else if (!strcmp(argv[i], "--jit")) {
			jit = true;
		} else if (!strcmp(argv[i], "--no-blocks")) {
			noBlocks = true;
		} else if (!strcmp(argv[i], "--fast-gpu")) {
			fastGpu = true;
		} else if (!strcmp(argv[i], "--fast-shading")) {
			fastShading = true;
		} else if (!strcmp(argv[i], "--frame-skip") && i + 1 < argc) {
			frameSkip = (unsigned) strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--no-effects")) {
			noEffects = true;
		} else if (!strcmp(argv[i], "--lean-float")) {
			leanFloat = true;
		} else if (!strcmp(argv[i], "--ta-thread")) {
			taThread = true;
		} else if (!strcmp(argv[i], "--gpu") && i + 1 < argc) {
			gpuName = argv[++i];
		} else if (!strcmp(argv[i], "--scale") && i + 1 < argc) {
			scale = (int) strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--hashes") && i + 1 < argc) {
			hashes = strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--region") && i + 1 < argc) {
			regionName = argv[++i];
		} else if (!strcmp(argv[i], "--tv") && i + 1 < argc) {
			tvName = argv[++i];
		} else if (!strcmp(argv[i], "--flash") && i + 1 < argc) {
			flashPath = argv[++i];
		} else if (!strcmp(argv[i], "--wav") && i + 1 < argc) {
			wavPath = argv[++i];
		} else if (!strcmp(argv[i], "--aica-writes") && i + 1 < argc) {
			aicaShowLeft = strtol(argv[++i], NULL, 0);
			if (aicaShowLeft <= 0) {
				aicaShowLeft = -1;
			}
		} else if ((!strcmp(argv[i], "--device") || !strcmp(argv[i], "--socket") || !strcmp(argv[i], "--vmu")) && i + 1 < argc && laterCount < 64) {
			later[laterCount][0] = argv[i];
			later[laterCount++][1] = argv[++i];
		} else if (!strcmp(argv[i], "--io-from") && i + 1 < argc) {
			ioFrom = strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--runahead")) {
			runAhead = true;
		} else if (!strcmp(argv[i], "--state-load") && i + 1 < argc) {
			stateLoad = argv[++i];
		} else if (!strcmp(argv[i], "--state-save") && i + 1 < argc && strchr(argv[i + 1], ':')) {
			stateSaveAt = strtol(argv[++i], NULL, 0);
			stateSave = strchr(argv[i], ':') + 1;
		} else if (!strcmp(argv[i], "--save-every") && i + 1 < argc) {
			saveEvery = strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--shot") && i + 1 < argc) {
			shot = argv[++i];
		} else if (!strcmp(argv[i], "--shots") && i + 1 < argc) {
			shots = strtol(argv[++i], NULL, 0);
		} else if ((!strcmp(argv[i], "--trace") || !strcmp(argv[i], "--trace-regs")) && i + 1 < argc) {
			traceRegs = !strcmp(argv[i], "--trace-regs");
			trace = strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--trace-until") && i + 1 < argc) {
			traceUntil = strtol(argv[++i], NULL, 16);
		} else {
			bios = NULL;
			break;
		}
	}
	if (!bios) {
		fprintf(stderr, "usage: dcrun --bios folder [--disc image] [--frames n] [--trace n] [--trace-regs n] [--shot file.ppm] [--packets] [--press button@frame ...] [--clock now|seconds]\n"
			"             [--device A=controller|arcade|twin|racing|pedals|fishing|gun|mouse|keyboard|none ...] [--socket A1=vmu|pack|empty ...] [--vmu A1=file ...] [--lcd] [--flash file] [--wav file.wav] [--aica-writes n] [--jit] [--no-blocks] [--hashes n]\n"
			"             [--region auto|japan|usa|europe] [--tv auto|ntsc|pal] [--reset frame]\n"
			"             [--gpu vulkan|gl] [--fast-gpu] [--fast-shading] [--lean-float] [--no-effects] [--frame-skip n] [--scale n] [--state-save frame:file] [--save-every n] [--state-load file] [--runahead] [--io-from frame]\n");
		return 2;
	}
	struct DC* dc = dcCreate();
	if (!dc) {
		fprintf(stderr, "dcrun: no memory for the machine\n");
		return 1;
	}
	size_t size;
	if (setPath) {
		char error[512];
		if (!boardOpen(setPath, bios, &set, error, sizeof(error))) {
			fprintf(stderr, "dcrun: %s\n", error);
			return 1;
		}
		static const char* const systems[] = { "Dreamcast", "Atomiswave", "NAOMI", "NAOMI 2" };
		printf("set: %s, board %d, key %08X, %zu MB of ROM, %u files, BIOS %d (the header's regions %02X)\n", systems[set.system],
			set.board, (unsigned) set.key, set.romSize >> 20, set.files, set.biosNumber, set.headerRegions);
		dcSetSystem(dc, set.system);
		dcLoadBios(dc, set.bios, set.biosSize);
		dcInsertCart(dc, set.rom, (uint32_t) set.romSize, set.board, set.key, set.id, set.mie);
		dcSetEncoderBoard(dc, set.controls == BOARD_CONTROLS_ROTARY ? MIE_ENCODERS
		                      : set.controls == BOARD_CONTROLS_TURNTABLE ? MIE_TURNTABLES : 0);
		dcSetKartCards(dc, set.controls == BOARD_CONTROLS_KART ? KART_CR1231R
		                    : set.controls == BOARD_CONTROLS_DRIVE_CARDS ? KART_CRP1231BR : 0, NULL);
		dcSetFloorMat(dc, set.controls == BOARD_CONTROLS_FLOOR_MAT);
		if (set.controls == BOARD_CONTROLS_MICROPHONE) {
			dcSetDevice(dc, 1, MAPLE_CONTROLLER);
			dcSetSocket(dc, 1, 0, MAPLE_MICROPHONE);
		}
		// the analog controls at rest (a wheel or stick centred, a pedal released)
		for (unsigned c = 0; c < 8; ++c) {
			uint8_t a = (uint8_t) (set.analog >> (8 * c));
			dc->arcadeIn.analog[c] = a ? boardAnalog(a, 0) : 0x8000;
		}
		if (set.eeprom && set.eepromSize == 128) {
			// MAME's file is big-endian words
			uint8_t e[128];
			for (unsigned i = 0; i < 128; i += 2) {
				e[i] = set.eeprom[i + 1];
				e[i + 1] = set.eeprom[i];
			}
			dcLoadEeprom(dc, 0, e, sizeof(e));
		}
		if (set.bdEeprom) {
			dcLoadEeprom(dc, 2, set.bdEeprom, set.bdEepromSize);
		}
		if (set.system != DC_SYSTEM_ATOMISWAVE && !set.mie) {
			fprintf(stderr, "dcrun: no MIE boot ROM (its CRC is 9B197E35) in the BIOS's zip: no controls\n");
		}
	}
	uint8_t* data = setPath ? NULL : readFile(bios, "dc_boot.bin", &size);
	if (setPath) {
		// (an arcade board's battery-backed RAM starts cleared)
	} else if (!data) {
		fprintf(stderr, "dcrun: no dc_boot.bin in %s: arqDC's own is used\n", bios);
		dcOwnBios(dc);
		dcSetClock(dc, dcLocalTime(time(NULL)));  // (the date the new flash says was set)
		dcNewFlash(dc);
	} else if (!dcLoadBios(dc, data, size)) {
		fprintf(stderr, "dcrun: %s/dc_boot.bin isn't 2 MB\n", bios);
		return 1;
	}
	free(data);
	data = flashPath ? readFile(NULL, flashPath, &size) : NULL;
	if (setPath && !data) {
		data = malloc(DC_FLASH_SIZE);
		size = DC_FLASH_SIZE;
		if (data) {
			memset(data, 0, DC_FLASH_SIZE);
		}
	}
	if (data && !dcLoadFlash(dc, data, size)) {
		fprintf(stderr, "dcrun: %s isn't 128 KB; left out\n", flashPath);
		free(data);
		data = NULL;
	}
	if (!data && !setPath) {
		data = readFile(bios, "dc_flash.bin", &size);
		if (data && !dcLoadFlash(dc, data, size)) {
			fprintf(stderr, "dcrun: %s/dc_flash.bin isn't 128 KB; left out\n", bios);
		}
	}
	free(data);
	struct GdImage* disc = NULL;
	if (discPath) {
		char error[512];
		disc = gdImageOpen(discPath, error, sizeof(error));
		if (!disc) {
			fprintf(stderr, "dcrun: %s\n", error);
			return 1;
		}
		dcInsertDisc(dc, gdImageToc(disc), readSector, disc);
	}
	for (unsigned i = 0; i < laterCount; ++i) {
		const char* what = later[i][0];
		bool done = !strcmp(what, "--device") ? setDevice(dc, later[i][1]) : !strcmp(what, "--socket") ? setSocket(dc, later[i][1]) : openVmu(dc, later[i][1]);
		if (!done) {
			fprintf(stderr, "dcrun: %s %s: not one dcrun knows\n", what, later[i][1]);
			return 2;
		}
	}
	// the region and TV standard, in the machine's flash (a --flash file keeps its own code)
	uint8_t flashCode[2][DC_FLASH_REGION_CODE];
	memcpy(flashCode[0], dc->flash + DC_FLASH_SYSTEM, DC_FLASH_REGION_CODE);
	memcpy(flashCode[1], dc->flash + DC_FLASH_SYSTEM_COPY, DC_FLASH_REGION_CODE);
	static const char* const regionNames[] = { "japan", "usa", "europe", "auto" };
	int region = DC_REGION_UNKNOWN;
	for (int r = 0; r < 4; ++r) {
		region = !strcmp(regionName, regionNames[r]) ? r : region;
	}
	if (region == DC_REGION_UNKNOWN && strcmp(regionName, "auto")) {
		fprintf(stderr, "dcrun: --region takes auto, japan, usa or europe\n");
		return 2;
	}
	region = region == DC_REGION_UNKNOWN ? dcAutoRegion(dc) : region;
	int tv = !strcmp(tvName, "ntsc") ? DC_TV_NTSC : !strcmp(tvName, "pal") ? DC_TV_PAL : region == DC_REGION_EUROPE ? DC_TV_PAL : DC_TV_NTSC;
	if (!setPath) {
		dcSetRegion(dc, region, tv);
	}
	printf("region: %s, %s (the disc is made for%s%s%s)\n", regionNames[region], tv == DC_TV_PAL ? "PAL" : "NTSC",
		dcDiscRegions(dc) & 1 ? " Japan" : "", dcDiscRegions(dc) & 2 ? " the USA" : "", dcDiscRegions(dc) & 4 ? " Europe" : "");
	dcReset(dc);
	dcSetLeanFloat(dc, leanFloat);
	dcSetSoundEffects(dc, !noEffects);
	dcSetFrameSkip(dc, frameSkip);
	dcSetTaThread(dc, taThread);
	dcSetRendererLate(dc, taThread);  // (its polygons are made ahead then, as the libretro core's are)
	if (jit && !dcSetRecompiler(dc, true)) {
		fprintf(stderr, "dcrun: the recompiler can't run on this host; the interpreter runs everything\n");
	}
	if (!dc->jit && !noBlocks) {
		dcSetBlocks(dc, true);
	}
	if (getenv("DCRENDER")) {
		dcSetRenderThreads(dc, (unsigned) atoi(getenv("DCRENDER")));
	}
	if (clock) {
		dcSetClock(dc, strcmp(clock, "now") ? (uint32_t) strtoul(clock, NULL, 0) : dcLocalTime(time(NULL)));
		dcStampSettings(dc);
	}
#ifdef ARQ_DC_GPU
	GfxDevice* device = NULL;
	struct GfxEgl* egl = NULL;
	struct Gpu* gpu = NULL;
	if (gpuName) {
		char error[512] = "";
		if (!strcmp(gpuName, "vulkan")) {
			device = gfxVkCreate(&(struct GfxVkOptions) { .application = "dcrun", .log = gfxSaid }, error, sizeof(error));
		} else if (!strcmp(gpuName, "gl")) {
			egl = gfxEglCreate(false, error, sizeof(error));
			device = egl ? gfxEglDevice(egl, &(struct GfxGlOptions) { .log = gfxSaid, .zeroToOne = true }, error, sizeof(error)) : NULL;
		} else {
			snprintf(error, sizeof(error), "--gpu takes vulkan or gl");
		}
		gpu = device ? gpuCreate(device, scale, error, sizeof(error)) : NULL;
		if (!gpu) {
			fprintf(stderr, "dcrun: no GPU renderer: %s\n", error);
			return 1;
		}
		printf("GPU: %s\n", gfxCaps(device)->renderer);
		gpuSetFastFiltering(gpu, fastGpu);
		gpuSetFastShading(gpu, fastShading);
		dcSetRenderer(dc, gpuRender, gpu);
		dcSetRendererFetch(dc, gpuFetch);
	}
#else
	if (gpuName) {
		fprintf(stderr, "dcrun: built without the GPU renderer (ARQ_DC_GPU)\n");
		return 1;
	}
	(void) scale;
#endif
	dc->packetTrace = packets ? showPacket : NULL;
	if (aicaShowLeft) {
		aicaTraced = true;
		dc->aica.regTrace = showAicaWrite;
		dc->aica.regTraceUser = dc;
	}

	// a state loaded goes on from its frame, the presses and hashes counting from there as from power-on
	long first = 0;
	if (stateLoad) {
		size_t size = dcStateSize(dc), got = 0;
		uint8_t* state = malloc(size);
		FILE* f = state ? fopen(stateLoad, "rb") : NULL;
		if (f) {
			got = fread(state, 1, size, f);
			fclose(f);
		}
		if (got != size || !dcStateLoad(dc, state, size)) {
			fprintf(stderr, "dcrun: %s isn't a state of this build's\n", stateLoad);
			free(state);
			return 1;
		}
		free(state);
		first = (long) dc->frames;
		printf("state: loaded %s at frame %ld\n", stateLoad, first);
		// (a state saved at the frame it was loaded at is saved before any is run: it should be the same)
		if (stateSave && stateSaveAt == first) {
			saveState(dc, stateSave, first);
		}
	}
	// (with --trace-until, the lines kept in a ring and only the last 2^20 printed, at that PC)
	enum { RING = 1 << 20, LINE = 176 };
	char* ring = traceUntil >= 0 && trace ? malloc((size_t) RING * LINE) : NULL;
	long ringAt = 0;
	for (long i = 0; i < trace; ++i) {
		uint32_t pc = dc->cpu.regs.pc;
		uint16_t op = dcPeek(dc, pc);
		char line[LINE];
		int n = snprintf(line, sizeof(line), "%08X  %04X  %-8s", (unsigned) pc, op, dcOpName(op));
		// with --trace-regs, the registers before it runs, and T
		for (int r = 0; traceRegs && r < 16; ++r) {
			n += snprintf(line + n, sizeof(line) - n, " %08X", (unsigned) dc->cpu.regs.r[r]);
		}
		if (traceRegs) {
			snprintf(line + n, sizeof(line) - n, " T%u", (unsigned) (dc->cpu.regs.sr & 1));
		}
		if (ring) {
			memcpy(ring + (size_t) (ringAt++ % RING) * LINE, line, LINE);
			if (pc == (uint32_t) traceUntil) {
				break;
			}
		} else {
			printf("%s\n", line);
		}
		dcStep(dc);
	}
	if (ring) {
		for (long k = ringAt > RING ? ringAt - RING : 0; k < ringAt; ++k) {
			printf("%s\n", ring + (size_t) (k % RING) * LINE);
		}
		free(ring);
	}
	FILE* wav = wavPath ? fopen(wavPath, "wb") : NULL;
	if (wavPath && !wav) {
		fprintf(stderr, "dcrun: can't write %s\n", wavPath);
		return 1;
	}
	if (wav) {
		writeWavHeader(wav, 0);
	}
	static int16_t sound[2 * AICA_OUT_MAX];
	uint64_t soundSamples = 0, soundSquares = 0;
	unsigned peak = 0;
	long firstSound = -1;
	uint8_t* ahead = runAhead ? malloc(dcStateSize(dc)) : NULL;
	double aheadSave = 0, aheadLoad = 0, aheadRun = 0;
	if (runAhead && !ahead) {
		fprintf(stderr, "dcrun: no memory for the run-ahead's state\n");
		return 1;
	}
	for (long f = first; f < frames; ++f) {
		if (f == resetAt) {
			dcReset(dc);
		}
		if (f == ioFrom || (f == first && ioFrom >= 0 && ioFrom < first)) {
			dc->ioWatch = true;
		}
		if (pressCount) {
			dcSetButtons(dc, 0, (uint16_t) buttonsAt(f));
			dc->coins = buttonsAt(f) & PRESS_COIN ? 1 : 0;
		}
		if (ahead) {
			double t0 = seconds();
			dcStateSave(dc, ahead);
			double t1 = seconds();
			dcRunFrame(dc);
			dcTakeAudio(dc, sound, AICA_OUT_MAX);
			double t2 = seconds();
			if (!dcStateLoad(dc, ahead, dcStateSize(dc))) {
				fprintf(stderr, "dcrun: the run-ahead's state didn't load\n");
				return 1;
			}
			aheadSave += t1 - t0;
			aheadRun += t2 - t1;
			aheadLoad += seconds() - t2;
		}
		dcRunFrame(dc);
#ifdef ARQ_DC_GPU
		if (gpu) {
			gfxFlush(device);
		}
#endif
		size_t n = dcTakeAudio(dc, sound, AICA_OUT_MAX);
		for (size_t i = 0; i < 2 * n; ++i) {
			unsigned a = (unsigned) abs(sound[i]);
			peak = a > peak ? a : peak;
			soundSquares += (uint64_t) a * a;
			if (a && firstSound < 0) {
				firstSound = f;
			}
		}
		soundSamples += n;
		if (wav) {
			fwrite(sound, 4, n, wav);
		}
		if (hashes > 0 && (f + 1) % hashes == 0) {
			// (a state waits for the tile accelerator's thread, which may still be writing the lists)
			static void* waited;
			waited = waited ? waited : malloc(dcStateSize(dc));
			if (waited) {
				dcStateSave(dc, waited);
			}
			printf("frame %ld: %llu clocks, PC %08X, RAM %016llX, video RAM %016llX\n", f + 1, (unsigned long long) dc->cpu.cycles,
				(unsigned) dc->cpu.regs.pc, (unsigned long long) hash(dc->ram, (size_t) dc->ramMask + 1),
				(unsigned long long) hash(dc->holly.vram, (size_t) dc->holly.vramMask + 1));
		}
		if (shot && shots > 0 && (f + 1) % shots == 0) {
#ifdef ARQ_DC_GPU
			if (gpu) {
				char path[1024];
				snprintf(path, sizeof(path), "%s-%05ld.ppm", shot, f + 1);
				gpuShot(device, gpu, dc, scale, path);
			} else
#endif
			saveShot(dc, shot, f + 1);
		}
		if (saveEvery > 0 && (f + 1) % saveEvery == 0) {
			static void* dropped;
			dropped = dropped ? dropped : malloc(dcStateSize(dc));
			if (dropped) {
				dcStateSaveWhole(dc, dropped);
			}
		}
		if (stateSave && f + 1 == stateSaveAt) {
			saveState(dc, stateSave, f + 1);
		}
	}
	if (ahead) {
		printf("run-ahead: saves %.2f s, frames run ahead %.2f s, loads %.2f s\n", aheadSave, aheadRun, aheadLoad);
		free(ahead);
	}
	if (wav) {
		writeWavHeader(wav, (uint32_t) soundSamples);
		fclose(wav);
	}
	if (firstSound < 0) {
		printf("sound: %llu samples, all silent\n", (unsigned long long) soundSamples);
	} else {
		printf("sound: %llu samples, from frame %ld, peak %u, RMS %.0f\n", (unsigned long long) soundSamples, firstSound, peak,
			sqrt((double) soundSquares / (2.0 * (double) soundSamples)));
	}
	if (flashPath && dc->flashChip.changed) {
		FILE* f = fopen(flashPath, "wb");
		memcpy(dc->flash + DC_FLASH_SYSTEM, flashCode[0], DC_FLASH_REGION_CODE);
		memcpy(dc->flash + DC_FLASH_SYSTEM_COPY, flashCode[1], DC_FLASH_REGION_CODE);
		if (!f || fwrite(dc->flash, 1, DC_FLASH_SIZE, f) != DC_FLASH_SIZE) {
			fprintf(stderr, "dcrun: can't write %s\n", flashPath);
		}
		if (f) {
			fclose(f);
		}
		printf("the flash: changed, saved in %s\n", flashPath);
	}
	for (unsigned i = 0; i < vmuFileCount; ++i) {
		struct MapleVmu* V = dcVmu(dc, vmuFiles[i].port, vmuFiles[i].socket);
		if (V->changed) {
			FILE* f = fopen(vmuFiles[i].path, "wb");
			if (!f || fwrite(V->flash, 1, sizeof(V->flash), f) != sizeof(V->flash)) {
				fprintf(stderr, "dcrun: can't write %s\n", vmuFiles[i].path);
			}
			if (f) {
				fclose(f);
			}
			printf("VMU %c%u: written, saved in %s\n", 'A' + vmuFiles[i].port, vmuFiles[i].socket + 1, vmuFiles[i].path);
		}
	}
	if (lcd) {
		const struct MapleVmu* V = NULL;
		for (unsigned socket = 0; !V && socket < MAPLE_SOCKETS; ++socket) {
			if (dc->maple.port[0].socket[socket].device == MAPLE_VMU) {
				V = dcVmu(dc, 0, socket);
			}
		}
		if (!V) {
			printf("no VMU in port A\n");
		} else {
			printf("port A's VMU's screen (# black):\n");
			for (unsigned y = 0; y < 32; ++y) {
				char row[49];
				for (unsigned x = 0; x < 48; ++x) {
					row[x] = V->lcd[y * 6 + x / 8] >> (7 - x % 8) & 1 ? '#' : '.';
				}
				row[48] = 0;
				printf("  %s\n", row);
			}
		}
	}

	const struct SH4Regs* r = &dc->cpu.regs;
	printf("%llu frames, %llu clocks: PC %08X SR %08X PR %08X%s\n", (unsigned long long) dc->frames,
		(unsigned long long) dc->cpu.cycles, (unsigned) r->pc, (unsigned) r->sr, (unsigned) r->pr, dc->cpu.sleeping ? " (asleep)" : "");
	for (int i = 0; i < 16; i += 4) {
		printf("  R%-2d %08X  R%-2d %08X  R%-2d %08X  R%-2d %08X\n", i, (unsigned) r->r[i], i + 1, (unsigned) r->r[i + 1], i + 2,
			(unsigned) r->r[i + 2], i + 3, (unsigned) r->r[i + 3]);
	}
	printf("  last exception EXPEVT %03X, interrupt INTEVT %03X\n", (unsigned) dc->cpu.expevt, (unsigned) dc->cpu.intevt);
	const struct AICA* A = &dc->aica;
	if (getenv("ARQDC_DUMP_SOUND")) {
		// the sound RAM, for a look at the ARM's program
		FILE* f = fopen(getenv("ARQDC_DUMP_SOUND"), "wb");
		if (f) {
			fwrite(A->ram, 1, (size_t) A->ramMask + 1, f);
			fclose(f);
		}
	}
	if (getenv("ARQDC_DUMP_EEPROM") && dc->system != DC_SYSTEM_DREAMCAST) {
		// the NAOMI's main EEPROM, as its words' bytes stand (little-endian)
		FILE* f = fopen(getenv("ARQDC_DUMP_EEPROM"), "wb");
		if (f) {
			fwrite(dcEeprom(dc, getenv("ARQDC_DUMP_MIE") ? 1 : 0, NULL), 1, 128, f);
			fclose(f);
		}
	}
	if (A->regs[0x2C00] & 1) {
		printf("the AICA's ARM: held in reset\n");
	} else {
		printf("the AICA's ARM: PC %08X CPSR %08X LR %08X SP %08X, interrupt level %u; %u accesses to nothing (the last %08X)\n",
			(unsigned) (A->arm.r[15] - 4), (unsigned) A->arm.cpsr, (unsigned) A->arm.r[14], (unsigned) A->arm.r[13], (unsigned) A->level,
			(unsigned) A->armStrays, (unsigned) A->armStrayAddress);
	}
	unsigned sounding = 0;
	for (unsigned i = 0; i < AICA_SLOTS; ++i) {
		sounding += A->slot[i].sounding;
	}
	printf("the AICA's sound: %u keys on, %u slots sounding, MVOL %u, the DSP's program %u steps\n", (unsigned) A->keyOns, sounding,
		(unsigned) (A->regs[0x2800] & 15), (unsigned) A->dsp.steps);
	if (aicaTraced) {
		printf("  register writes (the CPU's, the ARM's): slots %lu, %lu; common %lu, %lu; DSP %lu, %lu\n", aicaWrites[0][0], aicaWrites[0][1],
			aicaWrites[1][0], aicaWrites[1][1], aicaWrites[2][0], aicaWrites[2][1]);
		printf("  the common registers written most:");
		for (unsigned n = 0; n < 8; ++n) {
			unsigned most = 0;
			for (unsigned i = 1; i < 0x200; ++i) {
				most = aicaCommonWrites[i] > aicaCommonWrites[most] ? i : most;
			}
			if (!aicaCommonWrites[most]) {
				break;
			}
			printf(" H'%04X x%lu", 0x2800 + most * 4, aicaCommonWrites[most]);
			aicaCommonWrites[most] = 0;
		}
		printf("\n");
	}
	if (A->dsp.steps) {
		// the manual: the memory fields (MRD, MWT, NOFL, TABLE, NXADR, ADREB, MASA) only in odd steps;
		// a check of where arqDC takes them to sit (docs/OPEN.md 23)
		unsigned odd = 0, even = 0, reads = 0, writes = 0;
		for (unsigned i = 0; i < A->dsp.steps; ++i) {
			const struct AicaDspStep* p = &A->dsp.step[i];
			bool memory = p->mrd || p->mwt || p->nofl || p->table || p->nxadr || p->adreb || p->masa;
			odd += memory && (i & 1);
			even += memory && !(i & 1);
			reads += p->mrd;
			writes += p->mwt;
		}
		printf("  its memory steps: %u odd, %u even; %u reads, %u writes%s\n", odd, even, reads, writes,
			A->dsp.changed ? " (its program written since it last ran)" : "");
	}
	if (discPath) {
		const struct GDROM* G = &dc->gdrom;
		// Holly's GD-DMA registers, by their offsets from H'005F6800
		#define SB(offset) ((unsigned) dc->holly.sb[(offset) >> 2])
		printf("the drive: status %02X, phase %u, unit %u, head at FAD %u; %u sectors left to read, %u bytes waiting; sense %X/%02X\n",
			(unsigned) G->status, (unsigned) G->phase, (unsigned) G->unit, (unsigned) G->head, (unsigned) G->readLeft,
			(unsigned) (G->bufferEnd - G->bufferStart), (unsigned) G->senseKey, (unsigned) G->senseCode);
		printf("the GD-DMA: GDST %X GDEN %X GDDIR %X, to %08X for %u (moved %u, now at %08X), GDAPRO %04X\n",
			SB(0xC18), SB(0xC14), SB(0xC0C),
			SB(0xC04), SB(0xC08), SB(0xCF8),
			SB(0xCF4), SB(0xCB8));
	}
	if (dc->serialLength) {
		printf("serial port (the last %u bytes):\n%.*s\n", (unsigned) dc->serialLength, (int) dc->serialLength, dc->serial);
	}
	showTally(dc->unmapped, dc->unmappedCount, "accesses nothing answers yet");
	if (ioFrom >= 0) {
		printf("from frame %ld: ", ioFrom);
		showTally(dc->io, dc->ioCount, "accesses to the machine's registers");
	}
#ifdef ARQ_DC_GPU
	if (dcFrameLeftOut(dc)) {
		printf("picture: left out\n");
	}
	if (shot && gpu) {
		gpuShot(device, gpu, dc, scale, shot);
		shot = NULL;
	}
	if (gpu) {
		dcSetRenderer(dc, NULL, NULL);
		gpuDestroy(gpu);
		gfxDestroy(device);
		gfxEglDestroy(egl);
	}
#endif
	if (shot) {
		static uint32_t pixels[DC_SHOT_MAX];
		unsigned w, h;
		if (!dcFramebuffer(dc, pixels, &w, &h)) {
			printf("no picture: the video output is off (or %ux%u is too big)\n", w, h);
		} else {
			FILE* f = fopen(shot, "wb");
			if (!f) {
				fprintf(stderr, "dcrun: can't write %s\n", shot);
				return 1;
			}
			fprintf(f, "P6\n%u %u\n255\n", w, h);
			for (unsigned i = 0; i < w * h; ++i) {
				uint8_t rgb[3] = { (uint8_t) (pixels[i] >> 16), (uint8_t) (pixels[i] >> 8), (uint8_t) pixels[i] };
				fwrite(rgb, 1, 3, f);
			}
			fclose(f);
			printf("picture: %ux%u in %s\n", w, h, shot);
		}
	}
	if (getenv("ARQDC_STATS") || getenv("ARQDC_SCENECHECK")) {
		// the GPU's scenes: lists taken from the tile accelerator's runs and walked, and the check's count
		const struct HollyTaRuns* T = &dc->taRuns;
		fprintf(stderr, "scene: taken %llu %llu %llu %llu %llu, walked %llu %llu %llu %llu %llu, checked %llu, differed %llu",
		        (unsigned long long) T->taken[0], (unsigned long long) T->taken[1], (unsigned long long) T->taken[2], (unsigned long long) T->taken[3], (unsigned long long) T->taken[4],
		        (unsigned long long) T->walked[0], (unsigned long long) T->walked[1], (unsigned long long) T->walked[2], (unsigned long long) T->walked[3], (unsigned long long) T->walked[4],
		        (unsigned long long) T->checked, (unsigned long long) T->differed);
		fprintf(stderr, ", why");
		for (unsigned i = 0; i < 16; ++i) {
			fprintf(stderr, " %llu", (unsigned long long) T->why[i]);
		}
		if (T->placed) {
			fprintf(stderr, ", placed %llu, misplaced %llu", (unsigned long long) T->placed, (unsigned long long) T->misplaced);
		}
		if (T->differed) {
			fprintf(stderr, " (first: list %u, walked %u, taken %u, differing at %u)", T->diff[0], T->diff[1], T->diff[2], T->diff[3]);
		}
		fprintf(stderr, "\n");
	}
	dcDestroy(dc);
	gdImageClose(disc);
	boardClose(&set);
	return 0;
}
