/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// What arqDC adds to the shared app (app-hooks.h has what each hook is for).

#include "app-hooks.h"
#include "rc_consoles.h"
#include "rc_hash.h"
#include "disc/gdimage.h"

#include <stdlib.h>
#include <string.h>

static uint32_t cheevosConsole(const uint8_t* data, size_t size) {
	(void) data;
	(void) size;
	return RC_CONSOLE_DREAMCAST;
}

// The disc read for its achievements' hash as the core reads it (src/disc/gdimage.h: GD-ROM images as
// well as CDs): a track by number (a GD-ROM's track 3 is its high-density area's first), or the first
// data one, the last or the largest, and its sectors' data. Sectors are counted as the disc's own
// filesystem counts them, from frame address 150.
struct Track {
	struct GdImage* image;
	uint32_t start;
};

// Where a track ends: the next track of its session, or the session's lead-out
static uint32_t trackEnd(const struct GDROMToc* toc, int t) {
	uint8_t session = toc->track[t].session;
	for (int next = t + 1; next <= toc->last; ++next) {
		if (toc->track[next].fad && toc->track[next].session == session) {
			return toc->track[next].fad;
		}
	}
	return session >= 1 && session <= GDROM_SESSIONS ? toc->leadOut[session - 1] : toc->track[t].fad;
}

static void* openTrack(const char* path, uint32_t track) {
	char error[256];
	struct GdImage* image = gdImageOpen(path, error, sizeof(error));
	if (!image) {
		return NULL;
	}
	const struct GDROMToc* toc = gdImageToc(image);
	int chosen = 0;
	uint32_t largest = 0;
	for (int t = toc->first; t <= toc->last; ++t) {
		if (!toc->track[t].fad) {
			continue;
		}
		uint32_t end = trackEnd(toc, t), length = end > toc->track[t].fad ? end - toc->track[t].fad : 0;
		bool data = toc->track[t].control & 4;
		if ((track == RC_HASH_CDTRACK_FIRST_DATA && data && !chosen) || track == (uint32_t) t || track == RC_HASH_CDTRACK_LAST ||
		    (track == RC_HASH_CDTRACK_LARGEST && length > largest)) {
			chosen = t;
			largest = length;
		}
	}
	struct Track* handle = chosen ? malloc(sizeof(*handle)) : NULL;
	if (!handle) {
		gdImageClose(image);
		return NULL;
	}
	handle->image = image;
	handle->start = toc->track[chosen].fad - GDROM_FAD_START;
	return handle;
}

static size_t readSector(void* handle, uint32_t sector, void* buffer, size_t bytes) {
	struct Track* t = handle;
	uint8_t raw[2352];
	size_t done = 0;
	while (done < bytes) {
		if (!gdImageRead(t->image, sector++ + GDROM_FAD_START, raw)) {
			break;
		}
		// the user data: after the header, and a mode 2 sector's subheader
		size_t at = raw[15] == 2 ? 24 : 16, n = bytes - done < 2048 ? bytes - done : 2048;
		memcpy((uint8_t*) buffer + done, raw + at, n);
		done += n;
	}
	return done;
}

static void closeTrack(void* handle) {
	struct Track* t = handle;
	gdImageClose(t->image);
	free(t);
}

static uint32_t firstSector(void* handle) {
	return ((struct Track*) handle)->start;
}

static struct rc_hash_cdreader cdreader = { openTrack, readSector, closeTrack, firstSector, NULL };

// What Load New Disc lists: the images the core opens
static const char* const discFiles[] = { ".chd", ".gdi", ".cdi", ".cue", ".iso", ".ccd", ".mds", ".ecm", ".m3u", ".zip", NULL };

const struct AppHooks appHooks = {
	.cheevosConsole = cheevosConsole,
	.cheevosCdreader = &cdreader,
	.discFiles = discFiles,
};
