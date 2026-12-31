/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// gdimagetest folder: the disc image reader (arqulators/disc/gdimage.h) with a GD-ROM it writes as a .gdi in
// the folder given: a data track of whole 2352-byte sectors, an audio track (its file's name in quotes,
// with a space), and a high-density track of 2048-byte sectors; then an .m3u naming it and a disc that
// isn't there; and a CD in two sessions as a .cdi. Their tables of contents, their sectors with the
// headers made for those that keep only the user data, and where they have none.

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gdimage.h"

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

static void put16(uint8_t* p, unsigned v) {
	p[0] = (uint8_t) v;
	p[1] = (uint8_t) (v >> 8);
}

static void put32(uint8_t* p, uint32_t v) {
	put16(p, v & 0xFFFF);
	put16(p + 2, v >> 16);
}

// A track's description in a version 2 .cdi, laid out as docs/OPEN.md 20 gives it: its length
static size_t cdiTrack(uint8_t* h, unsigned mode, unsigned session, uint32_t start, uint32_t frames, uint32_t pregap, unsigned readMode) {
	static const uint8_t mark[12] = { 0xFF, 0xFF, 0, 0, 1, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF };
	static const char name[] = "disc.cdi";
	memcpy(h, mark, sizeof(mark));
	h[16] = sizeof(name) - 1;
	memcpy(h + 17, name, sizeof(name) - 1);
	size_t p = 17 + sizeof(name) - 1 + 11;
	h[p] = 2;
	put32(h + p + 8, 333000);
	p += 12;
	put16(h + p, 2);
	put32(h + p + 2, pregap);
	put32(h + p + 6, frames - pregap);
	p += 14;
	h[p + 2] = (uint8_t) mode;
	put32(h + p + 0x0A, session);
	put32(h + p + 0x12, start);
	put32(h + p + 0x16, frames);
	put32(h + p + 0x2A, readMode);
	put32(h + p + 0x2E, mode ? 4 : 0);
	put32(h + p + 0x33, frames);
	h[p + 0x4B] = (uint8_t) mode;
	return p + 0x57;
}

// A CD in two sessions as a version 2 .cdi: an audio track kept with 16 bytes of subchannel a sector
// (from FAD 0, INDEX 01 at 150, 2 sectors), then from FAD 11400 a Mode 2 track of 2336-byte sectors
// (2 of pregap, 4 after INDEX 01 at 11402) and one of Form 1's 2048 bytes (11406, 3 sectors).
static bool writeCdi(void) {
	static uint8_t file[152 * 2368 + 6 * 2336 + 3 * 2048 + 512];
	size_t n = 0;
	for (uint32_t fad = 0; fad < 152; ++fad, n += 2368) {
		for (unsigned i = 0; i < 2352; ++i) {
			file[n + i] = dataByte(fad, i);
		}
		memset(file + n + 2352, 0xEE, 16);
	}
	for (uint32_t fad = 11400; fad < 11406; ++fad, n += 2336) {
		file[n + 2] = file[n + 6] = fad < 11402 ? 0x20 : 0x08;
		for (unsigned i = 0; i < 2048; ++i) {
			file[n + 8 + i] = dataByte(fad, i);
		}
	}
	for (uint32_t fad = 11406; fad < 11409; ++fad, n += 2048) {
		for (unsigned i = 0; i < 2048; ++i) {
			file[n + i] = dataByte(fad, i);
		}
	}
	size_t at = n;
	uint8_t* h = file + at;
	put16(h, 3);
	size_t p = 2;
	put16(h + p, 1);
	h[p + 8] = 1;
	put16(h + p + 12, 0xFFFF);
	p += 14;
	p += cdiTrack(h + p, 0, 0, 0, 152, 150, 3);
	put16(h + p, 2);
	h[p + 8] = 1;
	put16(h + p + 12, 0xFFFF);
	p += 14;
	p += cdiTrack(h + p, 2, 1, 11400, 6, 2, 1);
	p += cdiTrack(h + p, 2, 1, 11406, 3, 0, 0);
	p += 2 + 12;  // no more sessions
	put32(h + p, 0x80000004);
	put32(h + p + 4, (uint32_t) at);
	n += p + 8;
	static const uint8_t wrong[16] = { 0 };
	return writeFile("disc.cdi", file, n) && writeFile("wrong.cdi", wrong, sizeof(wrong));
}

static void testCdi(void) {
	char path[2048], error[512];
	snprintf(path, sizeof(path), "%s/disc.cdi", folder);
	struct GdImage* g = gdImageOpen(path, error, sizeof(error));
	if (!g) {
		CHECK(error, 0, 1);
		return;
	}
	const struct GDROMToc* toc = gdImageToc(g);
	CHECK("CDI: a CD-ROM XA", toc->format, GDROM_FORMAT_XA);
	CHECK("tracks 1 to 3", toc->first << 8 | toc->last, 0x0103);
	CHECK("two sessions", toc->sessions, 2);
	CHECK("the second from track 2", toc->sessionFirst[1], 2);
	CHECK("track 1 at FAD 150", toc->track[1].fad, 150);
	CHECK("audio", toc->track[1].control, 0);
	CHECK("track 2 at 11402, past its pregap", toc->track[2].fad, 11402);
	CHECK("data", toc->track[2].control, 4);
	CHECK("in session 2", toc->track[2].session, 2);
	CHECK("track 3 at 11406", toc->track[3].fad, 11406);
	CHECK("the first session's lead-out", toc->leadOut[0], 152);
	CHECK("the second's", toc->leadOut[1], 11409);

	static uint8_t sector[2352];
	CHECK("an audio sector", gdImageRead(g, 151, sector), 1);
	CHECK("its samples, not the subchannel after", sector[2351], dataByte(151, 2351));
	CHECK("its first", sector[0], dataByte(151, 0));
	CHECK("a pregap's sector", gdImageRead(g, 11401, sector), 1);
	CHECK("its subheader: Form 2", sector[18], 0x20);
	CHECK("a 2336-byte sector", gdImageRead(g, 11404, sector), 1);
	CHECK("its header made: 02:32:04, Mode 2", (unsigned) (sector[12] << 24 | sector[13] << 16 | sector[14] << 8 | sector[15]), 0x02320402);
	CHECK("its subheader as kept", sector[22], 0x08);
	CHECK("its data after it", sector[24 + 2047], dataByte(11404, 2047));
	CHECK("a 2048-byte Form 1 sector", gdImageRead(g, 11408, sector), 1);
	CHECK("its header made: Mode 2", sector[15], 2);
	CHECK("its subheader made: Form 1", sector[18] << 8 | sector[22], 0x0808);
	CHECK("its data", sector[24], dataByte(11408, 0));
	CHECK("between the sessions: none", gdImageRead(g, 152, sector), 0);
	CHECK("past the end: none", gdImageRead(g, 11409, sector), 0);
	gdImageClose(g);
	snprintf(path, sizeof(path), "%s/wrong.cdi", folder);
	CHECK("a .cdi that isn't one", gdImageOpen(path, error, sizeof(error)) == NULL, 1);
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
	if (!writeDisc() || !writeCdi()) {
		fprintf(stderr, "gdimagetest: can't write the disc in %s\n", folder);
		return 1;
	}
	testDisc("disc.gdi");
	testDisc("disc.m3u");
	testCdi();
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
	// a .gdi that says it has more tracks than a disc can: refused, its lines not read into the tables
	static char many[200 * 40];
	size_t n = (size_t) snprintf(many, sizeof(many), "150\r\n");
	for (unsigned i = 0; i < 150; ++i) {
		n += (size_t) snprintf(many + n, sizeof(many) - n, "%u %u 4 2048 track03.iso 0\r\n", i % 99 + 1, 45000 + i);
	}
	CHECK("150 tracks: written", writeFile("many.gdi", many, n), 1);
	snprintf(path, sizeof(path), "%s/many.gdi", folder);
	g = gdImageOpen(path, error, sizeof(error));
	CHECK("150 tracks: refused", g == NULL, 1);
	gdImageClose(g);
	// a track's start no disc has
	static const char far[] = "1\r\n1 4000000000 4 2048 track03.iso 0\r\n";
	CHECK("a start past any disc: written", writeFile("far.gdi", far, sizeof(far) - 1), 1);
	snprintf(path, sizeof(path), "%s/far.gdi", folder);
	g = gdImageOpen(path, error, sizeof(error));
	CHECK("a start past any disc: refused", g == NULL, 1);
	gdImageClose(g);
	printf("gdimagetest: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
