/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#define _GNU_SOURCE
#include "disc/gdimage.h"

#include <ctype.h>
#include <pthread.h>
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
	uint16_t size;          // a frame's bytes as the layout keeps them
	uint16_t stride;        // and how far apart they are in a file (a .chd's are CHD_FRAME apart)
	bool swapped;           // audio samples most significant byte first (a .chd's)
	struct InPlaceFile* file;
	int64_t offset;         // bytes into the file, or frames into the .chd, of the track's first frame
};

enum { CHD_FRAME = 2448 };  // a .chd's frame: the sector's 2352 bytes and 96 of subchannel

// A .chd's hunks read ahead of the machine, on a thread: decompressing one takes a handheld about as long
// as a tenth of a frame, on the machine's thread while a game loads as it plays. The slots hold the hunks
// after the last one taken (asked), up to ahead of them. chd_read() takes one caller at a time: the
// thread's is reading (-1: none), and the machine's says so with held.
enum { AHEAD_SLOTS = 6, AHEAD_MOST = 4 };
struct Ahead {
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t wanted, read;
	uint8_t* data[AHEAD_SLOTS];
	int64_t number[AHEAD_SLOTS];  // -1: empty
	int64_t asked, reading, failed;
	int ahead;
	bool on, held, quit;
};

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
	uint32_t hunkFrames, hunks;
	int64_t hunkNumber;
	struct Ahead ahead;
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

// A half-made image's files, when it can't be opened; a .zip it reads from is its caller's to close
static struct GdImage* dropImage(struct GdImage* g) {
	g->zip = NULL;
	gdImageClose(g);
	return NULL;
}

// ---- .chd

static int aheadSlot(const struct Ahead* A, int64_t hunk) {
	for (int i = 0; i < AHEAD_SLOTS; ++i) {
		if (A->number[i] == hunk) {
			return i;
		}
	}
	return -1;
}

// The next hunk to read, and a slot for it: one of those the machine isn't about to want
static int64_t aheadNext(const struct GdImage* g, int* slot) {
	const struct Ahead* A = &g->ahead;
	int64_t last = A->asked + A->ahead;
	for (int64_t h = A->asked + 1; A->asked >= 0 && h <= last && h < g->hunks; ++h) {
		if (h == A->failed || aheadSlot(A, h) >= 0) {
			continue;
		}
		for (int i = 0; i < AHEAD_SLOTS; ++i) {
			if (A->number[i] <= A->asked || A->number[i] > last) {
				*slot = i;
				return h;
			}
		}
	}
	return -1;
}

static void* readingAhead(void* user) {
	struct GdImage* g = user;
	struct Ahead* A = &g->ahead;
	pthread_mutex_lock(&A->lock);
	while (!A->quit) {
		int slot = 0;
		int64_t hunk = A->held ? -1 : aheadNext(g, &slot);
		if (hunk < 0) {
			pthread_cond_wait(&A->wanted, &A->lock);
			continue;
		}
		A->reading = hunk;
		A->number[slot] = -1;
		pthread_mutex_unlock(&A->lock);
		bool ok = chd_read(g->chd, (uint32_t) hunk, A->data[slot]) == CHDERR_NONE;
		pthread_mutex_lock(&A->lock);
		A->reading = -1;
		if (ok) {
			A->number[slot] = hunk;
		} else {
			A->failed = hunk;  // (the machine tries it itself, if it comes to it)
		}
		pthread_cond_signal(&A->read);
	}
	pthread_mutex_unlock(&A->lock);
	return NULL;
}

// Without the memory or the thread, the hunks are read as they are asked for
static void aheadStart(struct GdImage* g, uint32_t hunkBytes) {
	struct Ahead* A = &g->ahead;
	A->asked = A->reading = A->failed = -1;
	bool made = true;
	for (int i = 0; i < AHEAD_SLOTS; ++i) {
		A->number[i] = -1;
		A->data[i] = malloc(hunkBytes);
		made &= A->data[i] != NULL;
	}
	pthread_mutex_init(&A->lock, NULL);
	pthread_cond_init(&A->wanted, NULL);
	pthread_cond_init(&A->read, NULL);
	A->on = made && pthread_create(&A->thread, NULL, readingAhead, g) == 0;
}

static void aheadStop(struct GdImage* g) {
	struct Ahead* A = &g->ahead;
	if (A->on) {
		pthread_mutex_lock(&A->lock);
		A->quit = true;
		pthread_cond_signal(&A->wanted);
		pthread_mutex_unlock(&A->lock);
		pthread_join(A->thread, NULL);
	}
	pthread_mutex_destroy(&A->lock);
	pthread_cond_destroy(&A->wanted);
	pthread_cond_destroy(&A->read);
	for (int i = 0; i < AHEAD_SLOTS; ++i) {
		free(A->data[i]);
	}
}

// A hunk into g->hunk: one read ahead, or read now
static bool takeHunk(struct GdImage* g, int64_t hunk) {
	struct Ahead* A = &g->ahead;
	if (!A->on) {
		return chd_read(g->chd, (uint32_t) hunk, g->hunk) == CHDERR_NONE;
	}
	pthread_mutex_lock(&A->lock);
	// (the thread at this hunk is waited for; at another one too, unless this one is there)
	int slot;
	A->held = true;
	while ((slot = aheadSlot(A, hunk)) < 0 && A->reading >= 0) {
		pthread_cond_wait(&A->read, &A->lock);
	}
	bool ok = slot >= 0;
	if (ok) {
		uint8_t* data = A->data[slot];
		A->data[slot] = g->hunk;
		A->number[slot] = -1;
		g->hunk = data;
	} else {
		pthread_mutex_unlock(&A->lock);
		ok = chd_read(g->chd, (uint32_t) hunk, g->hunk) == CHDERR_NONE;
		pthread_mutex_lock(&A->lock);
	}
	// one ahead at first, more while they are taken one after another
	A->ahead = hunk != A->asked + 1 ? 1 : A->ahead < AHEAD_MOST ? A->ahead + 1 : AHEAD_MOST;
	A->asked = hunk;
	A->held = false;
	pthread_cond_signal(&A->wanted);
	pthread_mutex_unlock(&A->lock);
	return ok;
}

// The machine will read from a hunk soon: the thread goes there, unless it is on its way already
static void expectHunk(struct GdImage* g, int64_t hunk) {
	struct Ahead* A = &g->ahead;
	if (!A->on || hunk == g->hunkNumber) {
		return;
	}
	pthread_mutex_lock(&A->lock);
	if (hunk != A->asked + 1) {
		A->asked = hunk - 1;
		A->ahead = 1;
		pthread_cond_signal(&A->wanted);
	}
	pthread_mutex_unlock(&A->lock);
}

static bool readChd(struct GdImage* g, int64_t frame, uint8_t* data, size_t size) {
	int64_t hunk = frame / g->hunkFrames;
	if (hunk != g->hunkNumber) {
		g->hunkNumber = takeHunk(g, hunk) ? hunk : -1;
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
	g->hunks = header->totalhunks;
	aheadStart(g, header->hunkbytes);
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

// A track's start or length, in sectors, past which no disc goes (a GD-ROM's 549150 sectors, and room)
enum { GDI_FRAMES_MAX = 1 << 20 };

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
	// (a disc has 99 tracks at most: the tables hold that many)
	if (count < 1 || count > (int) (sizeof(g->tracks) / sizeof(g->tracks[0]))) {
		snprintf(error, errorSize, "The GDI's track count can't be right: %d", count);
		return dropImage(g);
	}
	for (int i = 0; i < count && (line = strtok(NULL, "\r\n")); ++i) {
		int track = 0, type = 0, size = 0, used = 0;
		long lba = 0;
		if (sscanf(line, " %d %ld %d %d %n", &track, &lba, &type, &size, &used) < 4 || track < 1 || track > 99 || lba < 0 || lba > GDI_FRAMES_MAX ||
		    (size != 2352 && size != 2048 && size != 2336)) {
			snprintf(error, errorSize, "The GDI's track lines can't be read");
			return dropImage(g);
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
			return dropImage(g);
		}
		int64_t frames = inPlaceFileSize(file) / size;
		if (frames > GDI_FRAMES_MAX) {
			snprintf(error, errorSize, "The GDI's track %d file is too big for a disc: %s", track, name);
			return dropImage(g);
		}
		struct ImageTrack* t = &g->tracks[g->count++];
		t->fad = (uint32_t) lba + GDROM_FAD_START;
		t->layout = size == 2352 ? LAYOUT_RAW : size == 2048 ? LAYOUT_MODE1 : LAYOUT_MODE2;
		t->size = t->stride = (uint16_t) size;
		t->frames = (uint32_t) frames;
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
		return dropImage(g);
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

// ---- A GD-ROM's .cue, as Redump writes one: its single-density area's tracks from LBA 0 and its
// high-density area's (after REM HIGH-DENSITY AREA) from 45000, a FILE for each track or several, a
// track's INDEX 01 (and INDEX 00, its pregap in the file) as minutes, seconds and frames into its file,
// and a PREGAP not in the file moving the rest on. A .cue without the high-density area is a CD, read by
// Arqulators' disc library.

struct CueTrack {
	int number;
	struct InPlaceFile* file;
	uint32_t fileStart;  // the file's first frame's LBA
	int64_t first, start;  // frames into the file: its first index's, INDEX 01's (-1 not given yet)
	uint8_t layout, control;
	uint16_t size;
	bool high;
};

static int64_t cueFrames(const char* msf) {
	int m = 0, sec = 0, f = 0;
	return sscanf(msf, "%d:%d:%d", &m, &sec, &f) == 3 ? ((int64_t) m * 60 + sec) * 75 + f : -1;
}

static struct GdImage* openCueText(char* text, const char* folder, char* error, size_t errorSize) {
	struct GdImage* g = calloc(1, sizeof(*g));
	struct CueTrack tracks[99];
	int count = 0;
	struct InPlaceFile* file = NULL;
	uint32_t cursor = 0, fileStart = 0, pregap = 0;
	bool high = false, fileUsed = false;
	for (char* line = strtok(text, "\r\n"); line; line = strtok(NULL, "\r\n")) {
		while (*line == ' ' || *line == '\t') {
			++line;
		}
		if (!strncasecmp(line, "REM HIGH-DENSITY AREA", 21)) {
			high = true;
			if (file) {
				cursor = fileStart + (uint32_t) (inPlaceFileSize(file) / (count ? tracks[count - 1].size : 2352));
			}
			file = NULL;
			cursor = cursor > 45000 ? cursor : 45000;
		} else if (!strncasecmp(line, "FILE ", 5)) {
			if (file && count) {
				cursor = fileStart + (uint32_t) (inPlaceFileSize(file) / tracks[count - 1].size);
			}
			char name[1024];
			const char* q = line + 5;
			if (*q == '"') {
				const char* end = strchr(q + 1, '"');
				snprintf(name, sizeof(name), "%.*s", end ? (int) (end - q - 1) : (int) strlen(q + 1), q + 1);
			} else {
				snprintf(name, sizeof(name), "%.*s", (int) strcspn(q, " \t"), q);
			}
			char path[2048];
			snprintf(path, sizeof(path), "%s%s", folder, name);
			file = g->fileCount < 99 ? inPlaceFileOpen(path) : NULL;
			if (!file) {
				snprintf(error, errorSize, "The CUE's file is missing: %s", name);
				return dropImage(g);
			}
			g->files[g->fileCount++] = file;
			fileStart = cursor;
			fileUsed = false;
		} else if (!strncasecmp(line, "TRACK ", 6)) {
			int number = atoi(line + 6);
			const char* mode = strchr(line + 6, ' ');
			mode = mode ? mode + 1 : "";
			if (!file || count == 99 || number < 1 || number > 99) {
				snprintf(error, errorSize, "The CUE's tracks can't be read");
				return dropImage(g);
			}
			struct CueTrack* t = &tracks[count++];
			memset(t, 0, sizeof(*t));
			t->number = number;
			t->file = file;
			t->first = t->start = -1;
			t->high = high;
			bool audio = !strncasecmp(mode, "AUDIO", 5);
			t->control = audio ? 0 : 4;
			t->size = audio || strstr(mode, "/2352") ? 2352 : strstr(mode, "/2336") ? 2336 : 2048;
			t->layout = t->size == 2352 ? LAYOUT_RAW : t->size == 2048 ? LAYOUT_MODE1 : LAYOUT_MODE2;
			pregap = 0;
		} else if (!strncasecmp(line, "PREGAP ", 7) && count) {
			int64_t n = cueFrames(line + 7);
			pregap = n > 0 ? (uint32_t) n : 0;
		} else if (!strncasecmp(line, "INDEX ", 6) && count) {
			struct CueTrack* t = &tracks[count - 1];
			int index = atoi(line + 6);
			const char* at = strchr(line + 6, ' ');
			int64_t n = at ? cueFrames(at + 1) : -1;
			if (n < 0) {
				snprintf(error, errorSize, "The CUE's track %d index can't be read", t->number);
				return dropImage(g);
			}
			if (!fileUsed) {
				// (a pregap that isn't in the file comes before it)
				fileStart += pregap;
				fileUsed = true;
			}
			t->fileStart = fileStart;
			if (t->first < 0) {
				t->first = n;
			}
			if (index == 1) {
				t->start = n;
			}
		}
	}
	if (!count) {
		snprintf(error, errorSize, "The CUE lists no tracks");
		return dropImage(g);
	}
	uint32_t lengths[100] = { 0 };
	for (int i = 0; i < count; ++i) {
		struct CueTrack* t = &tracks[i];
		if (t->start < 0) {
			t->start = t->first < 0 ? 0 : t->first;
			t->first = t->first < 0 ? t->start : t->first;
		}
		// to the next track's first index in the same file, or the file's end
		int64_t end = inPlaceFileSize(t->file) / t->size;
		if (i + 1 < count && tracks[i + 1].file == t->file && tracks[i + 1].first >= 0) {
			end = tracks[i + 1].first;
		}
		if (end <= t->first || t->fileStart + end > GDI_FRAMES_MAX) {
			snprintf(error, errorSize, "The CUE's track %d doesn't fit its file", t->number);
			return dropImage(g);
		}
		struct ImageTrack* m = &g->tracks[g->count++];
		m->fad = t->fileStart + (uint32_t) t->first + GDROM_FAD_START;
		m->frames = (uint32_t) (end - t->first);
		m->layout = t->layout;
		m->size = m->stride = t->size;
		m->file = t->file;
		m->offset = t->first * t->size;
		struct GDROMTrack* q = &g->toc.track[t->number];
		q->fad = t->fileStart + (uint32_t) t->start + GDROM_FAD_START;
		q->control = t->control;
		q->session = t->high ? 2 : 1;
		lengths[t->number] = (uint32_t) (end - t->start);
	}
	g->toc.format = GDROM_FORMAT_GDROM;
	finishToc(&g->toc, lengths, false);
	return g;
}

static struct GdImage* openCue(const char* path, char* error, size_t errorSize) {
	char* text = readText(path);
	if (!text || !strcasestr(text, "HIGH-DENSITY AREA")) {
		free(text);
		return NULL;  // (a CD's: the disc library reads it)
	}
	char folder[1024];
	const char* slash = strrchr(path, '/');
	snprintf(folder, sizeof(folder), "%.*s", slash ? (int) (slash - path + 1) : 0, path);
	struct GdImage* g = openCueText(text, folder, error, errorSize);
	free(text);
	return g;
}

// ---- .cdi

// DiscJuggler's .cdi, which has no manual (docs/OPEN.md 20 says what it's read from): the disc's
// sectors from its first (FAD 0, the first track's pregap), each track's as it keeps them, pregaps and
// all, end to end from the file's start; then a description of its sessions and tracks. The file's last
// 8 bytes are the version and where the description starts: from the file's start (versions 2 and 3),
// or back from its end (3.5).
enum { CDI_V2 = 0x80000004, CDI_V3 = 0x80000005, CDI_V35 = 0x80000006 };

static uint16_t le16(const uint8_t* p) {
	return (uint16_t) (p[0] | p[1] << 8);
}

static uint32_t le32(const uint8_t* p) {
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24;
}

// Each track's description starts with these 12 bytes
static bool cdiMark(const uint8_t* h, size_t n, size_t at) {
	static const uint8_t mark[12] = { 0xFF, 0xFF, 0, 0, 1, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF };
	return at + sizeof(mark) <= n && !memcmp(h + at, mark, sizeof(mark));
}

// The description's tracks (h, n bytes) into g, their sectors in file up to dataEnd; NULL, or what is
// wrong. The number of sessions, then each session's: its number of tracks (none after the last), 12
// bytes, and its tracks' descriptions.
static const char* cdiTracks(struct GdImage* g, struct InPlaceFile* file, const uint8_t* h, size_t n, bool v35, int64_t dataEnd,
                             uint32_t* lengths, bool* xa) {
	static const uint16_t strides[] = { 2048, 2336, 2352, 2368, 2448 };  // by the read mode
	const char* unreadable = "A CDI track's description can't be read";
	int64_t offset = 0;
	size_t pos = 2;
	for (unsigned session = 1; session <= GDROM_SESSIONS; ++session) {
		// version 3.5's may have a byte before (docs/OPEN.md 20)
		unsigned tracks = 0;
		if (cdiMark(h, n, pos + 14)) {
			tracks = le16(h + pos);
		} else if (cdiMark(h, n, pos + 15)) {
			tracks = le16(h + ++pos);
		}
		if (!tracks) {
			break;
		}
		pos += 14;
		for (unsigned i = 0; i < tracks; ++i) {
			if (!cdiMark(h, n, pos)) {
				return unreadable;
			}
			if (g->count == 99) {
				return "The CDI has more than 99 tracks";
			}
			// The mark, 4 bytes, the length of the name of the file the image was made as and the name,
			// 19 bytes and the disc's capacity (8 more in version 3.5); the number of indices and each one's
			// length, the first INDEX 00's (the pregap); the number of CD-Text blocks.
			size_t p = pos + 0x28 + h[pos + 0x10] + (v35 ? 8 : 0);
			unsigned indices = p + 2 <= n ? le16(h + p) : 0;
			p += 2;
			if (!indices || p + 4u * indices + 4 > n) {
				return unreadable;
			}
			uint32_t pregap = indices > 1 ? le32(h + p) : 0;
			p += 4u * indices;
			if (le32(h + p)) {
				return "A CDI with CD-Text can't be read yet";
			}
			p += 4;
			// Then: 2 bytes, the track's mode (0 audio, 1 Mode 1, 2 Mode 2), 7 bytes, its session and
			// number on the disc (from 0), the frame address of its first sector in the file and their
			// count, 16 bytes, the read mode (how a sector is kept), the control (Q's, 4 for data), a
			// byte, the count again, 4 bytes, the ISRC and whether it has one; then the rest, which
			// arqDC doesn't use.
			if (p + 0x4B > n) {
				return unreadable;
			}
			unsigned mode = h[p + 2];
			uint32_t start = le32(h + p + 0x12), frames = le32(h + p + 0x16), readMode = le32(h + p + 0x2A), control = le32(h + p + 0x2E);
			if (mode > 2 || readMode > 4 || le32(h + p + 0x33) != frames || !frames || pregap >= frames ||
			    start + pregap < GDROM_FAD_START || start > 1000000 || frames > 1000000) {
				return unreadable;
			}
			uint8_t layout = readMode >= 2 ? LAYOUT_RAW
			                 : readMode == 1 ? (mode == 2 ? LAYOUT_MODE2 : 0xFF)
			                 : mode == 1 ? LAYOUT_MODE1
			                 : mode == 2 ? LAYOUT_FORM1
			                             : 0xFF;
			if (layout == 0xFF) {
				return "A CDI track's sectors are kept in a way arqDC can't read";
			}
			struct ImageTrack* t = &g->tracks[g->count++];
			t->fad = start;
			t->frames = frames;
			t->layout = layout;
			t->size = layoutSize[layout];
			t->stride = strides[readMode];
			t->file = file;
			t->offset = offset;
			offset += (int64_t) frames * t->stride;
			if (offset > dataEnd) {
				return "The CDI's tracks run past its sectors";
			}
			struct GDROMTrack* q = &g->toc.track[g->count];
			q->fad = start + pregap;
			q->control = (uint8_t) (control & 0x0F);
			q->session = (uint8_t) session;
			lengths[g->count] = frames - pregap;
			*xa |= mode == 2;
			pos = p + (v35 ? 0xAE : 0x57);
		}
	}
	return g->count ? NULL : "The CDI has no tracks";
}

// A .cdi in file (its own, or a member of zip, which stays the caller's to close if it can't be read)
static struct GdImage* openCdiFile(struct InPlaceFile* file, struct InPlace* zip, const char* path, char* error, size_t errorSize) {
	struct GdImage* g = calloc(1, sizeof(*g));
	g->zip = zip;
	if (!zip) {
		g->files[g->fileCount++] = file;
	}
	int64_t size = inPlaceFileSize(file);
	uint8_t tail[8];
	uint32_t version = 0, where = 0;
	if (size > 8 && inPlaceFileRead(file, size - 8, tail, 8)) {
		version = le32(tail);
		where = le32(tail + 4);
	}
	int64_t at = version == CDI_V35 ? size - where : where;
	if ((version != CDI_V2 && version != CDI_V3 && version != CDI_V35) || at <= 0 || at >= size - 8 || size - at > (1 << 20)) {
		fail(error, errorSize, "Not a CDI that can be read", path);
		return dropImage(g);
	}
	size_t n = (size_t) (size - at);
	uint8_t* h = malloc(n);
	uint32_t lengths[100] = { 0 };
	bool xa = false;
	const char* why = inPlaceFileRead(file, at, h, n) ? cdiTracks(g, file, h, n, version == CDI_V35, at, lengths, &xa) : "The CDI can't be read";
	free(h);
	if (why) {
		fail(error, errorSize, why, path);
		return dropImage(g);
	}
	g->toc.format = GDROM_FORMAT_CDROM;
	finishToc(&g->toc, lengths, xa);
	return g;
}

static struct GdImage* openCdi(const char* path, char* error, size_t errorSize) {
	struct InPlaceFile* file = inPlaceFileOpen(path);
	if (!file) {
		fail(error, errorSize, "The CDI can't be read", path);
		return NULL;
	}
	return openCdiFile(file, NULL, path, error, errorSize);
}

// A .zip with a .gdi or a .cdi in it, read where it is; NULL with error empty when it has neither.
static struct GdImage* openZipped(const char* path, char* error, size_t errorSize) {
	error[0] = 0;
	struct InPlace* zip = inPlaceOpen(path);
	if (!zip) {
		return NULL;
	}
	for (int i = 0; i < inPlaceCount(zip); ++i) {
		struct GdImage* g = NULL;
		if (hasExtension(inPlaceName(zip, i), ".gdi")) {
			char* text = inPlaceText(zip, i);
			g = text ? openGdiText(text, "", zip, error, errorSize) : NULL;
			free(text);
		} else if (hasExtension(inPlaceName(zip, i), ".cdi")) {
			struct InPlaceFile* file = inPlaceMember(zip, i);
			g = file ? openCdiFile(file, zip, path, error, errorSize) : NULL;
			if (g) {
				inPlaceIndex(zip);
			}
		} else {
			continue;
		}
		if (!g && !error[0]) {
			fail(error, errorSize, "The disc image in the zip can't be read", path);
		}
		if (!g) {
			inPlaceClose(zip);
		}
		return g;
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
		return openCdi(path, error, errorSize);
	}
	if (hasExtension(path, ".cue")) {
		error[0] = 0;
		struct GdImage* g = openCue(path, error, errorSize);
		if (g || error[0]) {
			return g;
		}
	}
	if (hasExtension(path, ".zip")) {
		struct GdImage* g = openZipped(path, error, errorSize);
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
		aheadStop(g);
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
	if (!sector && !g->chd) {
		return true;
	}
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
	if (!sector) {
		if (t) {
			expectHunk(g, (t->offset + (fad - t->fad)) / g->hunkFrames);
		}
		return t != NULL;
	}
	memset(sector, 0, 2352);
	if (!t) {
		return false;
	}
	uint32_t frame = fad - t->fad;
	static const uint8_t start[] = { 0, 16, 16, 24, 24 };
	uint8_t* data = sector + start[t->layout];
	bool ok = t->file ? inPlaceFileRead(t->file, t->offset + (int64_t) frame * t->stride, data, t->size) : readChd(g, t->offset + frame, data, t->size);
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
