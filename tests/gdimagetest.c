/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// gdimagetest folder: the disc image reader (src/disc/gdimage.h) with a GD-ROM it writes as a .gdi in
// the folder given: a data track of whole 2352-byte sectors, an audio track (its file's name in quotes,
// with a space), and a high-density track of 2048-byte sectors; then an .m3u naming it and a disc that
// isn't there. Its table of
// contents, its sectors with the headers made for the 2048-byte ones, and where it has none.

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "disc/gdimage.h"

static int checks, failures;

static void check(int line, const char* what, uint64_t got, uint64_t want) {
	++checks;
	if (got != want) {
		++failures;
		printf("line %d: %s: %llX, should be %llX\n", line, what, (unsigned long long) got, (unsigned long long) want);
	}
}
#define CHECK(what, got, want) check(__LINE__, what, got, want)

static char folder[1024];

static bool writeFile(const char* name, const void* data, size_t size) {
	char path[2048];
	snprintf(path, sizeof(path), "%s/%s", folder, name);
	FILE* f = fopen(path, "wb");
	if (!f) {
		return false;
	}
	bool ok = fwrite(data, 1, size, f) == size;
	return fclose(f) == 0 && ok;
}

static uint8_t bcd(unsigned n) {
	return (uint8_t) ((n / 10) << 4 | n % 10);
}

// a byte of a track's sector: its user data, or an audio sample's
static uint8_t dataByte(uint32_t fad, unsigned i) {
	return (uint8_t) (fad * 5 + i);
}

static bool writeDisc(void) {
	static uint8_t track1[4 * 2352], track2[3 * 2352], track3[2 * 2048];
	for (unsigned s = 0; s < 4; ++s) {
		uint8_t* sector = track1 + s * 2352;
		uint32_t fad = 150 + s;
		memset(sector + 1, 0xFF, 10);
		sector[12] = bcd(fad / 4500);
		sector[13] = bcd(fad / 75 % 60);
		sector[14] = bcd(fad % 75);
		sector[15] = 1;
		for (unsigned i = 0; i < 2048; ++i) {
			sector[16 + i] = dataByte(fad, i);
		}
	}
	for (unsigned s = 0; s < 3; ++s) {
		for (unsigned i = 0; i < 2352; ++i) {
			track2[s * 2352 + i] = dataByte(750 + s, i);
		}
	}
	for (unsigned s = 0; s < 2; ++s) {
		for (unsigned i = 0; i < 2048; ++i) {
			track3[s * 2048 + i] = dataByte(45150 + s, i);
		}
	}
	static const char gdi[] = "3\r\n1 0 4 2352 track01.bin 0\r\n2 600 0 2352 \"track 02.raw\" 0\r\n3 45000 4 2048 track03.iso 0\r\n";
	static const char m3u[] = "# the discs\n\ndisc.gdi\n  \nmissing.gdi\n";
	return writeFile("track01.bin", track1, sizeof(track1)) && writeFile("track 02.raw", track2, sizeof(track2)) &&
	       writeFile("track03.iso", track3, sizeof(track3)) && writeFile("disc.gdi", gdi, sizeof(gdi) - 1) && writeFile("disc.m3u", m3u, sizeof(m3u) - 1);
}

static void testDisc(const char* name) {
	char path[2048], error[512];
	snprintf(path, sizeof(path), "%s/%s", folder, name);
	struct GdImage* g = gdImageOpen(path, error, sizeof(error));
	if (!g) {
		CHECK(error, 0, 1);
		return;
	}
	const struct GDROMToc* toc = gdImageToc(g);
	CHECK("a GD-ROM", toc->format, GDROM_FORMAT_GDROM);
	CHECK("tracks 1 to 3", toc->first << 8 | toc->last, 0x0103);
	CHECK("two sessions", toc->sessions, 2);
	CHECK("the second from track 3", toc->sessionFirst[1], 3);
	CHECK("track 1 at FAD 150", toc->track[1].fad, 150);
	CHECK("track 2 at 750", toc->track[2].fad, 750);
	CHECK("track 2 audio", toc->track[2].control, 0);
	CHECK("track 3 at 45150", toc->track[3].fad, 45150);
	CHECK("track 3 data", toc->track[3].control, 4);
	CHECK("the single-density area's lead-out", toc->leadOut[0], 753);
	CHECK("the high-density area's", toc->leadOut[1], 45152);

	static uint8_t sector[2352];
	CHECK("a whole sector", gdImageRead(g, 151, sector), 1);
	CHECK("its header", (unsigned) (sector[12] << 24 | sector[13] << 16 | sector[14] << 8 | sector[15]), 0x00020101);
	CHECK("its data", sector[16 + 100], dataByte(151, 100));
	CHECK("an audio sector", gdImageRead(g, 752, sector), 1);
	CHECK("its samples as they are", sector[2351], dataByte(752, 2351));
	CHECK("a 2048-byte sector", gdImageRead(g, 45151, sector), 1);
	CHECK("its sync made", (unsigned) (sector[0] << 8 | sector[1]), 0x00FF);
	CHECK("its header made: 10:02:01, Mode 1", (unsigned) (sector[12] << 24 | sector[13] << 16 | sector[14] << 8 | sector[15]), 0x10020101);
	CHECK("its data after it", sector[16 + 2047], dataByte(45151, 2047));
	CHECK("between the tracks: none", gdImageRead(g, 200, sector), 0);
	CHECK("and zeros", sector[16], 0);
	CHECK("past the end: none", gdImageRead(g, 45152, sector), 0);
	gdImageClose(g);
}

int main(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: gdimagetest folder\n");
		return 2;
	}
	snprintf(folder, sizeof(folder), "%s", argv[1]);
	if (mkdir(folder, 0777) && errno != EEXIST) {
		fprintf(stderr, "gdimagetest: can't make %s\n", folder);
		return 1;
	}
	if (!writeDisc()) {
		fprintf(stderr, "gdimagetest: can't write the disc in %s\n", folder);
		return 1;
	}
	testDisc("disc.gdi");
	testDisc("disc.m3u");
	char path[2048], error[512];
	snprintf(path, sizeof(path), "%s/missing.gdi", folder);
	CHECK("a .gdi that isn't there", gdImageOpen(path, error, sizeof(error)) == NULL, 1);
	snprintf(path, sizeof(path), "%s/disc.m3u", folder);
	CHECK("the .m3u's discs", gdImageCount(path), 2);
	struct GdImage* g = gdImageOpenIndex(path, 0, error, sizeof(error));
	CHECK("its first", g && gdImageToc(g)->last == 3, 1);
	gdImageClose(g);
	CHECK("its second isn't there", gdImageOpenIndex(path, 1, error, sizeof(error)) == NULL, 1);
	CHECK("it hasn't a third", gdImageOpenIndex(path, 2, error, sizeof(error)) == NULL, 1);
	snprintf(path, sizeof(path), "%s/disc.gdi", folder);
	CHECK("a .gdi is one disc", gdImageCount(path), 1);
	printf("gdimagetest: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
