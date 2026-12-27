/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// A disc image for the GD-ROM drive: a GD-ROM's two areas, or a CD's tracks, read a sector at a time.
// The kinds it opens:
//   .gdi    a GD-ROM's tracks, a file each (2352-byte sectors, or 2048 for a data track); in a .zip too
//   .chd    MAME's compressed discs: a GD-ROM (its tracks under the CHGD tag) or a CD (CHT2, CHTR)
//   .cdi    DiscJuggler's images of CDs, in one or more sessions; in a .zip too
//   .cue, .iso, .ccd, .mds, .ecm, and these in a .zip or .7z: a CD, through Arqulators' disc library
//   .m3u    a list of discs, or a folder named .m3u holding one of that name: its first disc, or the
//           one asked for
// docs/OPEN.md 20 says how each kind's layout is read.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gdrom/gdrom.h"

struct GdImage;

// NULL, with why in error, when the image can't be opened.
struct GdImage* gdImageOpen(const char* path, char* error, size_t errorSize);
// How many discs a path names (an .m3u's entries; 1 for anything else), and one of them from 0
int gdImageCount(const char* path);
struct GdImage* gdImageOpenIndex(const char* path, int index, char* error, size_t errorSize);
void gdImageClose(struct GdImage* image);
// Its table of contents, as the drive reads it
const struct GDROMToc* gdImageToc(const struct GdImage* image);
// The sector at a frame address: its 2352 bytes as on the disc, a data sector's with its sync and
// header (made for an image that keeps only the user data), an audio sector's samples little-endian.
// False, and zeros, where the image has no sector. Without a sector to fill (NULL): reads from there
// are coming, and a .chd's thread can start on them.
bool gdImageRead(struct GdImage* image, uint32_t fad, uint8_t* sector);
