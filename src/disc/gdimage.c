/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#define _GNU_SOURCE
#include "disc/gdimage.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <libchdr/chd.h>

#include "archive.h"
#include "disc.h"
#include "inplace.h"

// How a track's frames are kept: whole, or the user data alone (from byte 16 of the sector, or from 24
// past a Mode 2 sector's subheader), whose sync, header and subheader are made when it's read
enum { LAYOUT_RAW, LAYOUT_MODE1, LAYOUT_MODE2, LAYOUT_FORM1, LAYOUT_FORM2 };
static const uint16_t layoutSize[] = { 2352, 2048, 2336, 2048, 2324 };

// A track as the image keeps it: from a frame address on, so many frames, in a file (a .gdi's, or a
// .cdi) or in a .chd.
struct ImageTrack {
	uint32_t fad, frames;
	uint8_t layout;
	uint16_t size;          // a frame's bytes in the file (a .chd's are CHD_FRAME apart)
	bool swapped;           // audio samples most significant byte first (a .chd's)
	struct InPlaceFile* file;
	int64_t offset;         // bytes into the file, or frames into the .chd, of the track's first frame
};

enum { CHD_FRAME = 2448 };  // a .chd's frame: the sector's 2352 bytes and 96 of subchannel

struct GdImage {
	struct GDROMToc toc;
	struct ImageTrack tracks[99];
	int count;
	// a .gdi's or a .cdi's files, or the .zip they're members of
	struct InPlaceFile* files[99];
	int fileCount;
	struct InPlace* zip;
	// a .chd, and the hunk read last
	chd_file* chd;
	uint8_t* hunk;
	uint32_t hunkFrames;
	int64_t hunkNumber;
	// a CD read by Arqulators' disc library
	struct Disc* cd;
	uint32_t cdFrames;
};

static bool hasExtension(const char* path, const char* extension) {
	size_t n = strlen(path), e = strlen(extension);
	return n >= e && !strcasecmp(path + n - e, extension);
}

static void fail(char* error, size_t size, const char* what, const char* path) {
	const char* name = strrchr(path, '/');
	snprintf(error, size, "%s: %s", what, name ? name + 1 : path);
}

// The table of contents from the tracks: each session's first track, and its lead-out where its last
// track's sectors end (lengths[i] is track i's, from its INDEX 01). A disc whose tracks are all audio is
// a CD-DA, one with a Mode 2 track CD-ROM XA.
static void finishToc(struct GDROMToc* toc, const uint32_t* lengths, bool xa) {
	toc->first = 0;
	toc->last = 0;
	toc->sessions = 0;
	bool data = false;
	for (unsigned i = 1; i < 100; ++i) {
		const struct GDROMTrack* t = &toc->track[i];
		if (!t->fad) {
			continue;
		}
		if (!toc->first) {
			toc->first = (uint8_t) i;
		}
		toc->last = (uint8_t) i;
		unsigned s = t->session - 1;
		if (t->session > toc->sessions) {
			toc->sessions = t->session;
			toc->sessionFirst[s] = (uint8_t) i;
		}
		toc->leadOut[s] = t->fad + lengths[i];
		data |= (t->control & 4) != 0;
	}
	if (toc->format != GDROM_FORMAT_GDROM) {
		toc->format = !data ? GDROM_FORMAT_CDDA : xa ? GDROM_FORMAT_XA : GDROM_FORMAT_CDROM;
	}
}

static uint8_t bcd(unsigned n) {
	return (uint8_t) ((n / 10) << 4 | n % 10);
}

// A data sector's sync and header: its address as minutes, seconds and frames in BCD (a GD-ROM's
// minutes past 99 go on in the tens digit), then the mode
static void makeHeader(uint8_t* sector, uint32_t fad, uint8_t mode) {
	sector[0] = 0;
	memset(sector + 1, 0xFF, 10);
	sector[11] = 0;
	sector[12] = bcd(fad / (75 * 60));
	sector[13] = bcd(fad / 75 % 60);
	sector[14] = bcd(fad % 75);
	sector[15] = mode;
}

// ---- .chd

static bool readChd(struct GdImage* g, int64_t frame, uint8_t* data, size_t size) {
	int64_t hunk = frame / g->hunkFrames;
	if (hunk != g->hunkNumber) {
		g->hunkNumber = chd_read(g->chd, (uint32_t) hunk, g->hunk) == CHDERR_NONE ? hunk : -1;
		if (g->hunkNumber < 0) {
			return false;
		}
	}
	memcpy(data, g->hunk + (frame % g->hunkFrames) * CHD_FRAME, size);
	return true;
}

// A .chd's tracks, each "TRACK:n TYPE:t SUBTYPE:s FRAMES:f" and on (a GD-ROM's "PAD:p" next), laid end
// to end on the disc from LBA 0; in the file each takes its frames rounded up to 4. A GD-ROM's frames
// run on to the next track's start (PAD of them past its data), so that its high-density area starts
// at LBA 45000; it is put there if they don't. A pregap whose type starts with V is in the file, in
// the track's first frames; any other is silence between the tracks that the file hasn't.
static struct GdImage* openChd(const char* path, char* error, size_t errorSize) {
	chd_file* chd;
	if (chd_open(path, CHD_OPEN_READ, NULL, &chd) != CHDERR_NONE) {
		fail(error, errorSize, "Not a CHD that can be read", path);
		return NULL;
	}
	const chd_header* header = chd_get_header(chd);
	if (header->hunkbytes % CHD_FRAME) {
		chd_close(chd);
		fail(error, errorSize, "Not a CHD of a disc", path);
		return NULL;
	}
	struct GdImage* g = calloc(1, sizeof(*g));
	g->chd = chd;
	g->hunk = malloc(header->hunkbytes);
	g->hunkFrames = header->hunkbytes / CHD_FRAME;
	g->hunkNumber = -1;
	bool gd = false, xa = false;
	uint32_t lengths[100] = { 0 };
	int64_t lba = 0, offset = 0;
	for (int i = 0; i < 99; ++i) {
		char meta[256], type[64] = "", subtype[64] = "", pgtype[64] = "", pgsub[64] = "";
		uint32_t length;
		int track = 0, frames = 0, pad = 0, pregap = 0, postgap = 0;
		if (chd_get_metadata(chd, GDROM_TRACK_METADATA_TAG, i, meta, sizeof(meta) - 1, &length, NULL, NULL) == CHDERR_NONE) {
			meta[length < sizeof(meta) ? length : sizeof(meta) - 1] = 0;
			sscanf(meta, "TRACK:%d TYPE:%63s SUBTYPE:%63s FRAMES:%d PAD:%d PREGAP:%d PGTYPE:%63s PGSUB:%63s POSTGAP:%d", &track, type, subtype, &frames, &pad, &pregap, pgtype, pgsub, &postgap);
			gd = true;
		} else if (chd_get_metadata(chd, CDROM_TRACK_METADATA2_TAG, i, meta, sizeof(meta) - 1, &length, NULL, NULL) == CHDERR_NONE) {
			meta[length < sizeof(meta) ? length : sizeof(meta) - 1] = 0;
			sscanf(meta, "TRACK:%d TYPE:%63s SUBTYPE:%63s FRAMES:%d PREGAP:%d PGTYPE:%63s PGSUB:%63s POSTGAP:%d", &track, type, subtype, &frames, &pregap, pgtype, pgsub, &postgap);
		} else if (chd_get_metadata(chd, CDROM_TRACK_METADATA_TAG, i, meta, sizeof(meta) - 1, &length, NULL, NULL) == CHDERR_NONE) {
			meta[length < sizeof(meta) ? length : sizeof(meta) - 1] = 0;
			sscanf(meta, "TRACK:%d TYPE:%63s SUBTYPE:%63s FRAMES:%d", &track, type, subtype, &frames);
		} else {
			break;
		}
		if (track != i + 1 || frames <= 0 || pad < 0 || pad > frames || pregap < 0 || postgap < 0) {
			break;
		}
		struct ImageTrack* t = &g->tracks[g->count++];
		bool audio = !strcmp(type, "AUDIO");
		t->layout = audio || strstr(type, "_RAW") ? LAYOUT_RAW : !strcmp(type, "MODE1") ? LAYOUT_MODE1 : !strcmp(type, "MODE2_FORM1") ? LAYOUT_FORM1 :
		            !strcmp(type, "MODE2_FORM2") ? LAYOUT_FORM2 : LAYOUT_MODE2;
		t->size = layoutSize[t->layout];
		t->swapped = audio;
		xa |= !strncmp(type, "MODE2", 5);
		int inFile = pgtype[0] == 'V' ? pregap : 0;
		if (!inFile) {
			lba += pregap;
		}
		if (gd && track == 3 && lba != 45000) {
			lba = 45000;
		}
		t->fad = (uint32_t) (lba + GDROM_FAD_START);
		t->frames = (uint32_t) frames;
		t->offset = offset;
		struct GDROMTrack* q = &g->toc.track[track];
		q->fad = t->fad + (uint32_t) inFile;
		q->control = audio ? 0 : 4;
		q->session = gd && track >= 3 ? 2 : 1;
		lengths[track] = (uint32_t) (frames - pad - inFile);
		lba += frames + postgap;
		offset += (frames + 3) & ~3;
	}
	if (!g->count || offset > (int64_t) header->totalhunks * g->hunkFrames) {
		gdImageClose(g);
		fail(error, errorSize, "No tracks found in the CHD", path);
		return NULL;
	}
	g->toc.format = gd ? GDROM_FORMAT_GDROM : GDROM_FORMAT_CDROM;
	finishToc(&g->toc, lengths, xa);
	return g;
}

// ---- .gdi

// A .gdi: the number of tracks, then a line for each: its number, its first sector's LBA, its type
// (4 data, 0 audio), its sectors' size, its file (in quotes if it has spaces) and an offset that
// writers leave at 0. text is changed in place. Its files are found beside it, or in the .zip it came
// in (zip set).
static struct GdImage* openGdiText(char* text, const char* folder, struct InPlace* zip, char* error, size_t errorSize) {
	struct GdImage* g = calloc(1, sizeof(*g));
	g->zip = zip;
	uint32_t lengths[100] = { 0 };
	char* line = strtok(text, "\r\n");
	int count = line ? atoi(line) : 0;
	bool gd = false;
	for (int i = 0; i < count && (line = strtok(NULL, "\r\n")); ++i) {
		int track = 0, type = 0, size = 0, used = 0;
		long lba = 0;
		if (sscanf(line, " %d %ld %d %d %n", &track, &lba, &type, &size, &used) < 4 || track < 1 || track > 99 || lba < 0 ||
		    (size != 2352 && size != 2048 && size != 2336)) {
			snprintf(error, errorSize, "The GDI's track lines can't be read");
			gdImageClose(g);
			return NULL;
		}
		char name[1024];
		const char* p = line + used;
		if (*p == '"') {
			const char* end = strchr(p + 1, '"');
			snprintf(name, sizeof(name), "%.*s", end ? (int) (end - p - 1) : (int) strlen(p + 1), p + 1);
		} else {
			snprintf(name, sizeof(name), "%.*s", (int) strcspn(p, " \t"), p);
		}
		struct InPlaceFile* file = NULL;
		if (zip) {
			int member = inPlaceFind(zip, name);
			file = member >= 0 ? inPlaceMember(zip, member) : NULL;
		} else {
			char path[2048];
			snprintf(path, sizeof(path), "%s%s", folder, name);
			file = inPlaceFileOpen(path);
			if (file) {
				g->files[g->fileCount++] = file;
			}
		}
		if (!file) {
			snprintf(error, errorSize, "The GDI's track %d file is missing: %s", track, name);
			gdImageClose(g);
			return NULL;
		}
		struct ImageTrack* t = &g->tracks[g->count++];
		t->fad = (uint32_t) lba + GDROM_FAD_START;
		t->layout = size == 2352 ? LAYOUT_RAW : size == 2048 ? LAYOUT_MODE1 : LAYOUT_MODE2;
		t->size = (uint16_t) size;
		t->frames = (uint32_t) (inPlaceFileSize(file) / size);
		t->file = file;
		struct GDROMTrack* q = &g->toc.track[track];
		q->fad = t->fad;
		q->control = type & 4 ? 4 : 0;
		q->session = lba >= 45000 ? 2 : 1;
		gd |= lba >= 45000;
		lengths[track] = t->frames;
	}
	if (!g->count) {
		snprintf(error, errorSize, "The GDI lists no tracks");
		gdImageClose(g);
		return NULL;
	}
	g->toc.format = gd ? GDROM_FORMAT_GDROM : GDROM_FORMAT_CDROM;
	finishToc(&g->toc, lengths, false);
	if (zip) {
		inPlaceIndex(zip);
	}
	return g;
}

static char* readText(const char* path) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	char* text = size >= 0 && size < (1 << 20) ? malloc((size_t) size + 1) : NULL;
	if (text) {
		fseek(f, 0, SEEK_SET);
		size_t n = fread(text, 1, (size_t) size, f);
		text[n] = 0;
	}
	fclose(f);
	return text;
}

static struct GdImage* openGdi(const char* path, char* error, size_t errorSize) {
	char* text = readText(path);
	if (!text) {
		fail(error, errorSize, "The GDI can't be read", path);
		return NULL;
	}
	char folder[1024];
	const char* slash = strrchr(path, '/');
	snprintf(folder, sizeof(folder), "%.*s", slash ? (int) (slash - path + 1) : 0, path);
	struct GdImage* g = openGdiText(text, folder, NULL, error, errorSize);
	free(text);
	return g;
}

// A .zip with a .gdi in it, read where it is; NULL with error empty when it has none.
static struct GdImage* openZippedGdi(const char* path, char* error, size_t errorSize) {
	error[0] = 0;
	struct InPlace* zip = inPlaceOpen(path);
	if (!zip) {
		return NULL;
	}
	for (int i = 0; i < inPlaceCount(zip); ++i) {
		if (hasExtension(inPlaceName(zip, i), ".gdi")) {
			char* text = inPlaceText(zip, i);
			struct GdImage* g = text ? openGdiText(text, "", zip, error, errorSize) : NULL;
			free(text);
			if (!g && !error[0]) {
				fail(error, errorSize, "The GDI in the zip can't be read", path);
			}
			if (!g) {
				inPlaceClose(zip);
			}
			return g;
		}
	}
	inPlaceClose(zip);
	return NULL;
}

// ---- CDs through Arqulators' disc library

static struct GdImage* openCd(const char* path, char* error, size_t errorSize) {
	struct Disc* cd = discOpen(path);
	if (!cd) {
		fail(error, errorSize, "No disc image that can be read", path);
		return NULL;
	}
	struct GdImage* g = calloc(1, sizeof(*g));
	g->cd = cd;
	struct Toc toc;
	discToc(cd, &toc);
	uint32_t lengths[100] = { 0 };
	bool xa = toc.disc_type == DISC_TYPE_CD_XA;
	for (int i = toc.first_track; i <= toc.last_track; ++i) {
		if (!toc.tracks[i].valid) {
			continue;
		}
		struct GDROMTrack* q = &g->toc.track[i];
		q->fad = toc.tracks[i].lba + GDROM_FAD_START;
		q->control = toc.tracks[i].control;
		q->session = 1;
		int next = i + 1;
		while (next <= toc.last_track && !toc.tracks[next].valid) {
			++next;
		}
		lengths[i] = (next <= toc.last_track ? toc.tracks[next].lba : toc.tracks[100].lba) - toc.tracks[i].lba;
	}
	g->cdFrames = toc.tracks[100].lba + GDROM_FAD_START;
	finishToc(&g->toc, lengths, xa);
	return g;
}

// ---- .m3u

// Its entry number index (lines that aren't empty or # comments, from 0), beside it; how many it has
static int m3uEntry(const char* path, int index, char* out, size_t size) {
	char* text = readText(path);
	if (!text) {
		return 0;
	}
	int count = 0;
	for (char* line = strtok(text, "\r\n"); line; line = strtok(NULL, "\r\n")) {
		while (isspace((unsigned char) *line)) {
			++line;
		}
		if (!*line || *line == '#') {
			continue;
		}
		if (count++ == index && out) {
			const char* slash = strrchr(path, '/');
			if (*line == '/' || !slash) {
				snprintf(out, size, "%s", line);
			} else {
				snprintf(out, size, "%.*s%s", (int) (slash - path + 1), path, line);
			}
		}
	}
	free(text);
	return count;
}

// A folder named Game.m3u stands for the Game.m3u in it
static const char* m3uInFolder(const char* path, char* inner, size_t size) {
	struct stat st;
	if (!stat(path, &st) && S_ISDIR(st.st_mode)) {
		const char* name = strrchr(path, '/');
		snprintf(inner, size, "%s/%s", path, name ? name + 1 : path);
		return inner;
	}
	return path;
}

int gdImageCount(const char* path) {
	char inner[2048];
	path = m3uInFolder(path, inner, sizeof(inner));
	return hasExtension(path, ".m3u") ? m3uEntry(path, -1, NULL, 0) : 1;
}

struct GdImage* gdImageOpenIndex(const char* path, int index, char* error, size_t errorSize) {
	char inner[2048];
	path = m3uInFolder(path, inner, sizeof(inner));
	if (!hasExtension(path, ".m3u")) {
		return gdImageOpen(path, error, errorSize);
	}
	char entry[2048] = "";
	if (m3uEntry(path, index, entry, sizeof(entry)) <= index || !entry[0]) {
		fail(error, errorSize, "The M3U hasn't that disc", path);
		return NULL;
	}
	return gdImageOpen(entry, error, errorSize);
}

// ---- Opening

struct GdImage* gdImageOpen(const char* path, char* error, size_t errorSize) {
	char inner[2048];
	path = m3uInFolder(path, inner, sizeof(inner));
	if (hasExtension(path, ".m3u")) {
		char entry[2048] = "";
		if (!m3uEntry(path, 0, entry, sizeof(entry)) || !entry[0] || hasExtension(entry, ".m3u")) {
			fail(error, errorSize, "The M3U names no disc", path);
			return NULL;
		}
		return gdImageOpen(entry, error, errorSize);
	}
	if (hasExtension(path, ".chd")) {
		return openChd(path, error, errorSize);
	}
	if (hasExtension(path, ".gdi")) {
		return openGdi(path, error, errorSize);
	}
	if (hasExtension(path, ".cdi")) {
		fail(error, errorSize, "CDI images aren't read yet", path);
		return NULL;
	}
	if (hasExtension(path, ".zip")) {
		struct GdImage* g = openZippedGdi(path, error, errorSize);
		if (g || error[0]) {
			return g;
		}
	}
	return openCd(path, error, errorSize);
}

void gdImageClose(struct GdImage* g) {
	if (!g) {
		return;
	}
	for (int i = 0; i < g->fileCount; ++i) {
		inPlaceFileClose(g->files[i]);
	}
	if (g->zip) {
		inPlaceClose(g->zip);
	}
	if (g->chd) {
		chd_close(g->chd);
	}
	free(g->hunk);
	if (g->cd) {
		discClose(g->cd);
	}
	free(g);
}

const struct GDROMToc* gdImageToc(const struct GdImage* g) {
	return &g->toc;
}

bool gdImageRead(struct GdImage* g, uint32_t fad, uint8_t* sector) {
	if (g->cd) {
		if (fad < GDROM_FAD_START || fad >= g->cdFrames) {
			memset(sector, 0, 2352);
			return false;
		}
		uint8_t raw[2352 + 96];
		discReadRaw(g->cd, (int32_t) fad - GDROM_FAD_START, raw);
		memcpy(sector, raw, 2352);
		return true;
	}
	const struct ImageTrack* t = NULL;
	for (int i = 0; i < g->count; ++i) {
		if (fad >= g->tracks[i].fad && fad - g->tracks[i].fad < g->tracks[i].frames) {
			t = &g->tracks[i];
			break;
		}
	}
	memset(sector, 0, 2352);
	if (!t) {
		return false;
	}
	uint32_t frame = fad - t->fad;
	static const uint8_t start[] = { 0, 16, 16, 24, 24 };
	uint8_t* data = sector + start[t->layout];
	bool ok = t->file ? inPlaceFileRead(t->file, t->offset + (int64_t) frame * t->size, data, t->size) : readChd(g, t->offset + frame, data, t->size);
	if (!ok) {
		memset(sector, 0, 2352);
		return false;
	}
	if (t->layout != LAYOUT_RAW) {
		makeHeader(sector, fad, t->layout == LAYOUT_MODE1 ? 1 : 2);
		if (t->layout >= LAYOUT_FORM1) {
			// the subheader, twice: its submode says data, in Form 1 or 2
			sector[18] = sector[22] = t->layout == LAYOUT_FORM2 ? 0x20 : 0x08;
		}
	} else if (t->swapped) {
		for (unsigned i = 0; i < 2352; i += 2) {
			uint8_t b = sector[i];
			sector[i] = sector[i + 1];
			sector[i + 1] = b;
		}
	}
	return true;
}
