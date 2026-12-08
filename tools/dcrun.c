/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// dcrun --bios folder [--disc image] [--frames n] [--trace n] [--shot file.ppm] [--packets]
//       [--press button@frame ...] [--clock now|seconds] [--device port=kind ...] [--socket A1=kind ...]
//       [--vmu A1=file ...] [--lcd]
// Runs the Dreamcast headless from its boot ROM (dc_boot.bin, and dc_flash.bin if it is there, in the
// folder given), with a disc in the drive if one is given (src/disc/gdimage.h's kinds), and says where
// the CPU got to: its registers, and the addresses it read or wrote that no part of the machine
// answers yet. With --trace, the first n instructions as they run; with --shot, the framebuffer at the
// end, as a PPM picture; with --packets, each packet command the drive takes, as it takes it. --press
// holds a button of the controller on port 0 (a, b, x, y, start, up, down, left, right) for 6 fields
// from the field given. --clock sets the AICA's clock: to the host's local time, or to seconds since
// 1950 (otherwise it starts at 1 January 2000). --device puts a device in a port (A to D: controller,
// arcade, twin, racing, pedals, fishing, gun, mouse, keyboard or none; A has a controller unless told),
// --socket puts a VMU, a vibration pack or nothing (vmu, pack, empty) in a socket (A1 is port A's
// first; all are empty unless told), and --vmu gives a socket's VMU a file: read at the start
// (formatted as a new VMU when it isn't there) and written back at the end if the console wrote to it.
// --lcd shows port A's first VMU's screen at the end, as it is stored (a game's reads turned half round:
// the VMU sits upside down in a controller).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dc.h"
#include "disc/gdimage.h"

static uint8_t* readFile(const char* folder, const char* name, size_t* size) {
	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", folder, name);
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
enum { PRESSES_MAX = 64, PRESS_FIELDS = 6 };
static struct {
	uint16_t button;
	long field;
} presses[PRESSES_MAX];
static unsigned pressCount;

static bool addPress(const char* arg) {
	static const struct {
		const char* name;
		uint16_t button;
	} names[] = { { "a", MAPLE_A }, { "b", MAPLE_B }, { "x", MAPLE_X }, { "y", MAPLE_Y }, { "start", MAPLE_START },
	              { "up", MAPLE_UP }, { "down", MAPLE_DOWN }, { "left", MAPLE_LEFT }, { "right", MAPLE_RIGHT } };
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

static uint16_t buttonsAt(long field) {
	uint16_t buttons = 0;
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
	static const char* const kinds[MAPLE_SOCKET_DEVICES] = { "empty", "vmu", "pack" };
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

int main(int argc, char** argv) {
	const char* bios = NULL;
	const char* shot = NULL;
	const char* discPath = NULL;
	bool packets = false;
	const char* clock = NULL;
	long frames = 60, trace = 0;
	bool lcd = false;
	// --device, --socket and --vmu, done once the machine is made
	const char* later[64][2];
	unsigned laterCount = 0;
	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--bios") && i + 1 < argc) {
			bios = argv[++i];
		} else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
			frames = strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--disc") && i + 1 < argc) {
			discPath = argv[++i];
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
		} else if ((!strcmp(argv[i], "--device") || !strcmp(argv[i], "--socket") || !strcmp(argv[i], "--vmu")) && i + 1 < argc && laterCount < 64) {
			later[laterCount][0] = argv[i];
			later[laterCount++][1] = argv[++i];
		} else if (!strcmp(argv[i], "--shot") && i + 1 < argc) {
			shot = argv[++i];
		} else if (!strcmp(argv[i], "--trace") && i + 1 < argc) {
			trace = strtol(argv[++i], NULL, 0);
		} else {
			bios = NULL;
			break;
		}
	}
	if (!bios) {
		fprintf(stderr, "usage: dcrun --bios folder [--disc image] [--frames n] [--trace n] [--shot file.ppm] [--packets] [--press button@frame ...] [--clock now|seconds]\n"
			"             [--device A=controller|arcade|twin|racing|pedals|fishing|gun|mouse|keyboard|none ...] [--socket A1=vmu|pack|empty ...] [--vmu A1=file ...] [--lcd]\n");
		return 2;
	}
	struct DC* dc = dcCreate();
	if (!dc) {
		fprintf(stderr, "dcrun: no memory for the machine\n");
		return 1;
	}
	size_t size;
	uint8_t* data = readFile(bios, "dc_boot.bin", &size);
	if (!data || !dcLoadBios(dc, data, size)) {
		fprintf(stderr, "dcrun: %s/dc_boot.bin isn't there or isn't 2 MB\n", bios);
		return 1;
	}
	free(data);
	data = readFile(bios, "dc_flash.bin", &size);
	if (data && !dcLoadFlash(dc, data, size)) {
		fprintf(stderr, "dcrun: %s/dc_flash.bin isn't 128 KB; left out\n", bios);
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
	dcReset(dc);
	if (clock) {
		dcSetClock(dc, strcmp(clock, "now") ? (uint32_t) strtoul(clock, NULL, 0) : dcLocalTime(time(NULL)));
	}
	dc->packetTrace = packets ? showPacket : NULL;

	for (long i = 0; i < trace; ++i) {
		uint32_t pc = dc->cpu.regs.pc;
		uint16_t op = dcPeek(dc, pc);
		printf("%08X  %04X  %s\n", (unsigned) pc, op, dcOpName(op));
		dcStep(dc);
	}
	for (long f = 0; f < frames; ++f) {
		if (pressCount) {
			dcSetButtons(dc, 0, buttonsAt(f));
		}
		dcRunFrame(dc);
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
	if (A->regs[0x2C00] & 1) {
		printf("the AICA's ARM: held in reset\n");
	} else {
		printf("the AICA's ARM: PC %08X CPSR %08X LR %08X SP %08X, interrupt level %u; %u accesses to nothing (the last %08X)\n",
			(unsigned) (A->arm.r[15] - 4), (unsigned) A->arm.cpsr, (unsigned) A->arm.r[14], (unsigned) A->arm.r[13], (unsigned) A->level,
			(unsigned) A->armStrays, (unsigned) A->armStrayAddress);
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
	// the busiest first, then by address
	static struct DCUnmapped sorted[DC_UNMAPPED_KEPT];
	uint32_t kept = 0;
	for (uint32_t i = 0; i < DC_UNMAPPED_KEPT; ++i) {
		if (dc->unmapped[i].count) {
			sorted[kept++] = dc->unmapped[i];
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
	printf("%u accesses nothing answers yet, at %u%s places; the busiest %u:\n", (unsigned) dc->unmappedCount, (unsigned) kept,
		kept * 4 >= DC_UNMAPPED_KEPT * 3 ? " or more" : "", (unsigned) shown);
	for (uint32_t i = 0; i < shown; ++i) {
		const struct DCUnmapped* u = &sorted[i];
		printf("  %-5s %u bytes at %08X  x%u\n", u->write ? "write" : "read", (unsigned) u->size, (unsigned) u->address, (unsigned) u->count);
	}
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
	dcDestroy(dc);
	gdImageClose(disc);
	return 0;
}
