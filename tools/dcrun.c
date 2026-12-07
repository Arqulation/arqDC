/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// dcrun --bios folder [--frames n] [--trace n] [--shot file.ppm]
// Runs the Dreamcast headless from its boot ROM (dc_boot.bin, and dc_flash.bin if it is there, in the
// folder given) and says where the CPU got to: its registers, and the addresses it read or wrote that
// no part of the machine answers yet. With --trace, the first n instructions as they run; with --shot,
// the framebuffer at the end, as a PPM picture.
//
// Discs aren't read yet, so it takes no game: the BIOS runs alone.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dc.h"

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

int main(int argc, char** argv) {
	const char* bios = NULL;
	const char* shot = NULL;
	long frames = 60, trace = 0;
	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--bios") && i + 1 < argc) {
			bios = argv[++i];
		} else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
			frames = strtol(argv[++i], NULL, 0);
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
		fprintf(stderr, "usage: dcrun --bios folder [--frames n] [--trace n] [--shot file.ppm]\n");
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
	dcReset(dc);

	for (long i = 0; i < trace; ++i) {
		uint32_t pc = dc->cpu.regs.pc;
		uint16_t op = dcPeek(dc, pc);
		printf("%08X  %04X  %s\n", (unsigned) pc, op, dcOpName(op));
		dcStep(dc);
	}
	for (long f = 0; f < frames; ++f) {
		dcRunFrame(dc);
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
	return 0;
}
