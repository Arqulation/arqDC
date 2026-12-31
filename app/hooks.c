/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// What arqDC adds to the shared app (app-hooks.h has what each hook is for).

#include "app-hooks.h"
#include "rc_consoles.h"
#include "rc_hash.h"


static uint32_t cheevosConsole(const uint8_t* data, size_t size) {
	(void) data;
	(void) size;
	return RC_CONSOLE_DREAMCAST;
}

// The disc read for its achievements' hash as the core reads it, a disc in an archive from the one the core has
// open: a .7z isn't unpacked twice.
const char* arqDcImage(const char* path);  // (libretro.c)

static void* openTrack(const char* path, uint32_t track) {
	return appGdReader.open_track(arqDcImage(path), track);
}

static size_t readSector(void* track, uint32_t sector, void* buffer, size_t bytes) {
	return appGdReader.read_sector(track, sector, buffer, bytes);
}

static void closeTrack(void* track) {
	appGdReader.close_track(track);
}

static uint32_t firstSector(void* track) {
	return appGdReader.first_track_sector(track);
}

static struct rc_hash_cdreader cdreader = { openTrack, readSector, closeTrack, firstSector, NULL };

// What Load New Disc lists: the images the core opens
static const char* const discFiles[] = { ".chd", ".gdi", ".cdi", ".cue", ".iso", ".ccd", ".mds", ".ecm", ".m3u", ".zip", ".7z", NULL };

const struct AppHooks appHooks = {
	.cheevosConsole = cheevosConsole,
	.cheevosCdreader = &cdreader,
	.discFiles = discFiles,
};
