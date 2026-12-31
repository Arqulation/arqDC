/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// gdinfo: what the GD-ROM drive reads from a disc image (arqulators/disc/gdimage.h): its table of contents,
// a sector's first bytes, and a hash of a run of sectors, to compare one image of a disc with another.
//   gdinfo image                      the table of contents
//   gdinfo image --sector FAD         and that sector's first 256 bytes and its header
//   gdinfo image --hash FAD COUNT     and an FNV-1a hash of COUNT sectors from FAD (2352 bytes each)

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gdimage.h"

static const char* formatName(unsigned format) {
	switch (format) {
	case GDROM_FORMAT_CDDA: return "CD-DA";
	case GDROM_FORMAT_CDROM: return "CD-ROM";
	case GDROM_FORMAT_XA: return "CD-ROM XA";
	case GDROM_FORMAT_CDI: return "CD-I";
	case GDROM_FORMAT_GDROM: return "GD-ROM";
	}
	return "?";
}

int main(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: gdinfo image [--sector FAD | --hash FAD COUNT]\n");
		return 2;
	}
	char error[512];
	struct GdImage* image = gdImageOpen(argv[1], error, sizeof(error));
	if (!image) {
		fprintf(stderr, "gdinfo: %s\n", error);
		return 1;
	}
	const struct GDROMToc* toc = gdImageToc(image);
	printf("%s, tracks %u-%u, %u session%s\n", formatName(toc->format), toc->first, toc->last, toc->sessions, toc->sessions == 1 ? "" : "s");
	for (unsigned s = 0; s < toc->sessions; ++s) {
		printf("  session %u: from track %u, lead-out at FAD %" PRIu32 "\n", s + 1, toc->sessionFirst[s], toc->leadOut[s]);
	}
	for (unsigned i = toc->first; i && i <= toc->last; ++i) {
		const struct GDROMTrack* t = &toc->track[i];
		if (t->fad) {
			printf("  track %2u: FAD %6" PRIu32 " (LBA %6" PRIu32 "), %s, session %u\n", i, t->fad, t->fad - GDROM_FAD_START, t->control & 4 ? "data " : "audio", t->session);
		}
	}
	static uint8_t sector[2352];
	if (argc >= 4 && !strcmp(argv[2], "--sector")) {
		uint32_t fad = (uint32_t) strtoul(argv[3], NULL, 0);
		bool ok = gdImageRead(image, fad, sector);
		printf("FAD %" PRIu32 "%s:\n", fad, ok ? "" : " (not in the image)");
		for (unsigned i = 0; i < 256; ++i) {
			printf("%02X%c", sector[i], i % 16 == 15 ? '\n' : ' ');
		}
		printf("header %02X:%02X:%02X mode %u\n", sector[12], sector[13], sector[14], sector[15]);
	} else if (argc >= 5 && !strcmp(argv[2], "--hash")) {
		uint32_t fad = (uint32_t) strtoul(argv[3], NULL, 0), count = (uint32_t) strtoul(argv[4], NULL, 0), missing = 0;
		uint64_t hash = 0xCBF29CE484222325ull;
		for (uint32_t i = 0; i < count; ++i) {
			missing += !gdImageRead(image, fad + i, sector);
			for (unsigned k = 0; k < 2352; ++k) {
				hash = (hash ^ sector[k]) * 0x100000001B3ull;
			}
		}
		printf("FAD %" PRIu32 " +%" PRIu32 ": %016" PRIX64 ", %" PRIu32 " not in the image\n", fad, count, hash, missing);
	}
	gdImageClose(image);
	return 0;
}
