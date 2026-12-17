/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The arcade sets: found by CRC, laid out as MAME's ROM lists say (src/board/sets.inc).

#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE

#include "board/romset.h"
#include "board/m4.h"
#include "board/gdrom.h"

#include "board/board.h"
#include "miniz.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// How a file is laid into its region: as it is; its 16-bit words' bytes swapped; 2 bytes of every 4 (a
// 32-bit bus's half), as they are or swapped; 1 byte of every 2; or a copy of part of a region
enum { BOARD_LOAD_PLAIN, BOARD_LOAD_SWAP, BOARD_LOAD_WORD32, BOARD_LOAD_WORD32_SWAP, BOARD_LOAD_BYTE16, BOARD_LOAD_COPY };
enum { BOARD_REGION_BIOS, BOARD_REGION_ROM, BOARD_REGION_PIC, BOARD_REGION_EEPROM, BOARD_REGION_BD_EEPROM, BOARD_REGIONS };

struct BoardRom {
	uint8_t system;  // for the BIOS files: their system
	uint32_t crc, offset, length, source;
	uint8_t region, load;
	int16_t bios;  // for the BIOS files: which of the system's BIOSes (64 times its BIOS set's number, and MAME's ROM_SYSTEM_BIOS)
};

// A set: its system, board, controls, what its ROM's gaps hold, its system's BIOS set (MAME's BIOS root:
// 0 the system's own), its ROM's size, the board's key and ID, and its files in boardRoms[]
struct BoardSet {
	uint8_t system, board, controls, fill, biosSet;
	uint32_t size, key, id;
	uint16_t first, count;
	uint64_t analog;
	const char* disk;  // a GD-ROM set's disc image's name, NULL for others
	const char* name;  // MAME's name for the set
};

struct BoardBiosRegion {
	uint8_t system;
	int16_t bios;
	uint8_t regions;
};

#include "board/sets.inc"

enum { BOARD_SETS = sizeof(boardSets) / sizeof(boardSets[0]) };

// ---- Zips (miniz built without its stdio: read through our own callback)

static size_t zipReadAt(void* opaque, mz_uint64 at, void* buffer, size_t n) {
	FILE* f = opaque;
	return fseeko(f, (off_t) at, SEEK_SET) ? 0 : fread(buffer, 1, n, f);
}

static bool zipOpen(mz_zip_archive* zip, const char* path) {
	memset(zip, 0, sizeof(*zip));
	FILE* f = fopen(path, "rb");
	if (!f) {
		return false;
	}
	if (fseeko(f, 0, SEEK_END)) {
		fclose(f);
		return false;
	}
	off_t size = ftello(f);
	zip->m_pRead = zipReadAt;
	zip->m_pIO_opaque = f;
	if (size <= 0 || !mz_zip_reader_init(zip, (mz_uint64) size, 0)) {
		fclose(f);
		return false;
	}
	return true;
}

static void zipClose(mz_zip_archive* zip) {
	FILE* f = zip->m_pIO_opaque;
	mz_zip_reader_end(zip);
	fclose(f);
}

// A zip's files: CRC and size
struct ZipList {
	unsigned count;
	uint32_t* crc;
	uint64_t* size;
};

static bool zipList(const char* path, struct ZipList* list) {
	mz_zip_archive zip;
	memset(list, 0, sizeof(*list));
	if (!zipOpen(&zip, path)) {
		return false;
	}
	unsigned n = mz_zip_reader_get_num_files(&zip);
	list->crc = calloc(n ? n : 1, sizeof(*list->crc));
	list->size = calloc(n ? n : 1, sizeof(*list->size));
	for (unsigned i = 0; list->crc && list->size && i < n; ++i) {
		mz_zip_archive_file_stat st;
		if (mz_zip_reader_file_stat(&zip, i, &st) && !st.m_is_directory) {
			list->crc[list->count] = st.m_crc32;
			list->size[list->count++] = st.m_uncomp_size;
		}
	}
	zipClose(&zip);
	return list->crc && list->size;
}

static void zipListFree(struct ZipList* list) {
	free(list->crc);
	free(list->size);
	memset(list, 0, sizeof(*list));
}

static bool zipHas(const struct ZipList* list, uint32_t crc) {
	for (unsigned i = 0; i < list->count; ++i) {
		if (list->crc[i] == crc) {
			return true;
		}
	}
	return false;
}

// The file with the CRC in the zip at path, read whole (size in *size); NULL if it isn't there
static uint8_t* zipRead(const char* path, uint32_t crc, size_t* size) {
	mz_zip_archive zip;
	if (!zipOpen(&zip, path)) {
		return NULL;
	}
	uint8_t* data = NULL;
	unsigned n = mz_zip_reader_get_num_files(&zip);
	for (unsigned i = 0; i < n && !data; ++i) {
		mz_zip_archive_file_stat st;
		if (mz_zip_reader_file_stat(&zip, i, &st) && !st.m_is_directory && st.m_crc32 == crc) {
			data = mz_zip_reader_extract_to_heap(&zip, i, size, 0);
		}
	}
	zipClose(&zip);
	return data;
}

// ---- Finding the set

// How many of a set's files a zip holds (each CRC once), and how many it has
static void boardScore(const struct BoardSet* s, const struct ZipList* list, unsigned* have, unsigned* total) {
	*have = *total = 0;
	for (unsigned i = 0; i < s->count; ++i) {
		const struct BoardRom* r = &boardRoms[s->first + i];
		if (r->load == BOARD_LOAD_COPY) {
			continue;
		}
		bool seen = false;
		for (unsigned j = 0; j < i && !seen; ++j) {
			seen = boardRoms[s->first + j].crc == r->crc;
		}
		if (!seen) {
			++*total;
			*have += zipHas(list, r->crc);
		}
	}
}

// Whether a zip's file name (its folders and .zip aside) is the set's name
static bool boardNamed(const struct BoardSet* s, const char* path) {
	const char* base = path;
	for (const char* c = path; *c; ++c) {
		if (*c == '/' || *c == '\\') {
			base = c + 1;
		}
	}
	size_t n = strlen(s->name);
	return strncasecmp(base, s->name, n) == 0 && strcasecmp(base + n, ".zip") == 0;
}

// The set the zip's files are most of: the one with the most of them, then the one missing the fewest
// (a clone over its parent, a zip of which holds the parent's files and the clone's few), then the one
// the zip is named after (sets made of the same files, such as GD-ROM games and the update discs that
// use their PICs)
static int boardFind(const struct ZipList* list, const char* path) {
	int best = -1;
	unsigned bestHave = 0, bestTotal = 0;
	for (int s = 0; s < BOARD_SETS; ++s) {
		unsigned have, total;
		boardScore(&boardSets[s], list, &have, &total);
		bool tie = have == bestHave && have && total - have == bestTotal - bestHave;
		if (have > bestHave || (have == bestHave && have && total - have < bestTotal - bestHave) ||
		    (tie && boardNamed(&boardSets[s], path) && !boardNamed(&boardSets[best], path))) {
			best = s, bestHave = have, bestTotal = total;
		}
	}
	return best;
}

bool boardIsSet(const char* path) {
	struct ZipList list;
	if (!zipList(path, &list)) {
		return false;
	}
	int s = boardFind(&list, path);
	zipListFree(&list);
	return s >= 0;
}

// ---- Reading the files

// The zips a set's files are looked for in: its own, then those beside it, then the system folder's
struct Places {
	unsigned count;
	char** path;
	struct ZipList* list;
};

static void placesAdd(struct Places* p, const char* path) {
	for (unsigned i = 0; i < p->count; ++i) {
		if (!strcmp(p->path[i], path)) {
			return;
		}
	}
	struct ZipList list;
	if (!zipList(path, &list)) {
		return;
	}
	char** paths = realloc(p->path, (p->count + 1) * sizeof(*paths));
	struct ZipList* lists = paths ? realloc(p->list, (p->count + 1) * sizeof(*lists)) : NULL;
	if (paths) {
		p->path = paths;
	}
	if (!lists) {
		zipListFree(&list);
		return;
	}
	p->list = lists;
	p->path[p->count] = strdup(path);
	p->list[p->count++] = list;
}

static void placesAddFolder(struct Places* p, const char* folder) {
	DIR* d = opendir(folder);
	if (!d) {
		return;
	}
	struct dirent* e;
	while ((e = readdir(d))) {
		size_t n = strlen(e->d_name);
		if (n > 4 && !strcasecmp(e->d_name + n - 4, ".zip")) {
			char path[4096];
			snprintf(path, sizeof(path), "%s/%s", folder, e->d_name);
			placesAdd(p, path);
		}
	}
	closedir(d);
}

static void placesFree(struct Places* p) {
	for (unsigned i = 0; i < p->count; ++i) {
		free(p->path[i]);
		zipListFree(&p->list[i]);
	}
	free(p->path);
	free(p->list);
	memset(p, 0, sizeof(*p));
}

// The file with the CRC from the first place that has it
static uint8_t* placesRead(const struct Places* p, uint32_t crc, size_t* size) {
	for (unsigned i = 0; i < p->count; ++i) {
		if (zipHas(&p->list[i], crc)) {
			uint8_t* data = zipRead(p->path[i], crc, size);
			if (data) {
				return data;
			}
		}
	}
	return NULL;
}

static bool placesHave(const struct Places* p, uint32_t crc) {
	for (unsigned i = 0; i < p->count; ++i) {
		if (zipHas(&p->list[i], crc)) {
			return true;
		}
	}
	return false;
}

// A file laid into its region as the entry says (the part of it from source, length bytes of it)
static void boardLay(uint8_t* region, size_t regionSize, const struct BoardRom* r, const uint8_t* file, size_t fileSize) {
	size_t n = r->length;
	if (r->source >= fileSize) {
		return;
	}
	if (n > fileSize - r->source) {
		n = fileSize - r->source;
	}
	const uint8_t* from = file + r->source;
	for (size_t i = 0; i < n; ++i) {
		size_t at;
		switch (r->load) {
		case BOARD_LOAD_SWAP: at = r->offset + (i ^ 1); break;
		case BOARD_LOAD_WORD32: at = r->offset + (i >> 1) * 4 + (i & 1); break;
		case BOARD_LOAD_WORD32_SWAP: at = r->offset + (i >> 1) * 4 + ((i & 1) ^ 1); break;
		case BOARD_LOAD_BYTE16: at = r->offset + i * 2; break;
		default: at = r->offset + i; break;
		}
		if (at < regionSize) {
			region[at] = from[i];
		}
	}
}

// How large a region must be for its entries
static size_t boardRegionSize(const struct BoardRom* roms, unsigned count, int region) {
	size_t size = 0;
	for (unsigned i = 0; i < count; ++i) {
		const struct BoardRom* r = &roms[i];
		if (r->region != region) {
			continue;
		}
		size_t end = r->offset + (size_t) r->length * (r->load == BOARD_LOAD_WORD32 || r->load == BOARD_LOAD_WORD32_SWAP || r->load == BOARD_LOAD_BYTE16 ? 2 : 1);
		size = end > size ? end : size;
	}
	return size;
}

// Whether all of a BIOS's parts are there (each from one of the files MAME lists for it: some list two
// dumps for the same part)
static bool boardBiosThere(const struct Places* p, int system, int bios) {
	unsigned n = sizeof(boardBiosRoms) / sizeof(boardBiosRoms[0]);
	bool any = false;
	for (unsigned i = 0; i < n; ++i) {
		const struct BoardRom* r = &boardBiosRoms[i];
		if (r->system != system || r->region != BOARD_REGION_BIOS || r->bios != bios) {
			continue;
		}
		any = true;
		bool part = false;
		for (unsigned j = 0; j < n && !part; ++j) {
			const struct BoardRom* q = &boardBiosRoms[j];
			part = q->system == r->system && q->region == r->region && q->bios == bios && q->offset == r->offset &&
			       q->source == r->source && placesHave(p, q->crc);
		}
		if (!part) {
			return false;
		}
	}
	return any;
}

static unsigned biosRegionsOf(int system, int bios) {
	for (unsigned i = 0; i < sizeof(boardBiosRegions) / sizeof(boardBiosRegions[0]); ++i) {
		if (boardBiosRegions[i].system == system && boardBiosRegions[i].bios == bios) {
			return boardBiosRegions[i].regions;
		}
	}
	return 0;
}

// The BIOS, from the set's BIOS set: the first (MAME lists the newest first) whose files are all there
// and that's for one of the regions the cartridge's header names (the USA, export, Japan, Korea and
// Australia in turn), or failing that the first there
static bool boardBios(const struct Places* p, struct BoardImage* image, unsigned biosSet, unsigned regions) {
	static const unsigned order[] = { 2, 4, 1, 8, 16, 0 };
	int bios = -1;
	for (unsigned o = 0; o < sizeof(order) / sizeof(order[0]) && bios < 0; ++o) {
		if (order[o] && !(regions & order[o])) {
			continue;
		}
		for (int b = (int) biosSet * 64; b < (int) biosSet * 64 + 64 && bios < 0; ++b) {
			if ((!order[o] || (biosRegionsOf(image->system, b) & order[o])) && boardBiosThere(p, image->system, b)) {
				bios = b;
			}
		}
	}
	if (bios < 0) {
		return false;
	}
	unsigned n = sizeof(boardBiosRoms) / sizeof(boardBiosRoms[0]);
	image->biosNumber = bios;
	image->headerRegions = regions;
	image->biosSize = 2 << 20;
	image->bios = calloc(1, image->biosSize);
	for (unsigned i = 0; image->bios && i < n; ++i) {
		const struct BoardRom* r = &boardBiosRoms[i];
		if (r->system == image->system && r->region == BOARD_REGION_BIOS && r->bios == bios && placesHave(p, r->crc)) {
			size_t size;
			uint8_t* file = placesRead(p, r->crc, &size);
			if (file) {
				boardLay(image->bios, image->biosSize, r, file, size);
				free(file);
			}
		}
	}
	return image->bios != NULL;
}

// The regions a NAOMI cartridge's header names (its byte at H'428), 0 when there's no header to read
static unsigned boardHeaderRegions(const struct BoardImage* image) {
	uint8_t h[0x430];
	if (image->system == DC_SYSTEM_ATOMISWAVE || !image->rom || image->romSize < sizeof(h)) {
		return 0;
	}
	if (image->board == BOARD_M4) {
		m4Header(image->rom, image->key, h, sizeof(h));
	} else {
		memcpy(h, image->rom, sizeof(h));
	}
	return memcmp(h, "NAOMI", 5) && memcmp(h, "Naomi2", 6) ? 0 : h[0x428];
}

// Whether two sets are made of the same files (a GD-ROM set's revisions share their PIC, and differ in
// their discs)
static bool boardSameFiles(const struct BoardSet* a, const struct BoardSet* b) {
	if (a->count != b->count) {
		return false;
	}
	for (unsigned i = 0; i < a->count; ++i) {
		if (boardRoms[a->first + i].crc != boardRoms[b->first + i].crc) {
			return false;
		}
	}
	return true;
}

// A GD-ROM set's program: its disc image (<disc>.chd in a folder named as the zip, as MAME keeps it, or
// beside the zip), of this set or of another made of the same files whose disc is there, decrypted with
// its PIC's key into the cartridge's place. The board then reads it as a ROM board does.
static bool boardGdrom(const char* path, int found, struct BoardImage* image, char* error, size_t errorSize) {
	char base[4096];
	snprintf(base, sizeof(base), "%s", path);
	char* dot = strrchr(base, '.');
	char* slash = strrchr(base, '/');
	if (dot && (!slash || dot > slash)) {
		*dot = 0;
	}
	char beside[4096];
	snprintf(beside, sizeof(beside), "%s", path);
	slash = strrchr(beside, '/');
	if (slash) {
		slash[1] = 0;
	} else {
		beside[0] = 0;
	}
	const char* disk = NULL;
	char disc[4096 + 64] = "";
	for (int pass = 0; pass < 2 && !disk; ++pass) {
		for (unsigned k = 0; k < BOARD_SETS && !disk; ++k) {
			const struct BoardSet* t = &boardSets[pass ? k : (unsigned) found];
			if (!t->disk || (pass && !boardSameFiles(t, &boardSets[found]))) {
				continue;
			}
			for (int where = 0; where < 2 && !disk; ++where) {
				snprintf(disc, sizeof(disc), where ? "%s%s.chd" : "%s/%s.chd", where ? beside : base, t->disk);
				FILE* f = fopen(disc, "rb");
				if (f) {
					fclose(f);
					disk = t->disk;
				}
			}
			if (!pass) {
				break;
			}
		}
	}
	// or in another set's folder beside it (a clone's disc in its parent's, as MAME finds it)
	const char* own = boardSets[found].disk;
	DIR* d = own && !disk ? opendir(beside[0] ? beside : ".") : NULL;
	for (struct dirent* e; d && !disk && (e = readdir(d));) {
		if (e->d_name[0] == '.') {
			continue;
		}
		snprintf(disc, sizeof(disc), "%s%s/%s.chd", beside, e->d_name, own);
		FILE* f = fopen(disc, "rb");
		if (f) {
			fclose(f);
			disk = own;
		}
	}
	if (d) {
		closedir(d);
	}
	if (!disk) {
		snprintf(error, errorSize, "No GD-ROM image: %s.chd goes in a folder named as the zip.", boardSets[found].disk ? boardSets[found].disk : "?");
		return false;
	}
	if (!image->pic) {
		snprintf(error, errorSize, "The set has no PIC dump, which holds its GD-ROM's key.");
		return false;
	}
	uint8_t* rom;
	size_t size;
	if (!gdromLoad(disc, image->pic, image->picSize, &rom, &size, error, errorSize)) {
		return false;
	}
	free(image->rom);
	image->rom = rom;
	image->romSize = size;
	image->board = BOARD_ROM;
	return true;
}

bool boardOpen(const char* path, const char* systemDir, struct BoardImage* image, char* error, size_t errorSize) {
	memset(image, 0, sizeof(*image));
	struct Places places = { 0 };
	placesAdd(&places, path);
	if (!places.count) {
		snprintf(error, errorSize, "Can't read %s as a zip.", path);
		return false;
	}
	int s = boardFind(&places.list[0], path);
	if (s < 0) {
		snprintf(error, errorSize, "The zip isn't a set of an Atomiswave, NAOMI or NAOMI 2 game this core knows.");
		placesFree(&places);
		return false;
	}
	const struct BoardSet* set = &boardSets[s];
	image->system = set->system;
	image->board = set->board;
	image->controls = set->controls;
	image->analog = set->analog;
	image->key = set->key;
	image->id = set->id;
	// the folder beside it, then the system folder (and its own folders for each system's BIOS)
	char folder[4096];
	snprintf(folder, sizeof(folder), "%s", path);
	char* slash = strrchr(folder, '/');
	if (slash) {
		*slash = 0;
		placesAddFolder(&places, folder);
	} else {
		placesAddFolder(&places, ".");
	}
	if (systemDir) {
		placesAddFolder(&places, systemDir);
		snprintf(folder, sizeof(folder), "%s/dc", systemDir);
		placesAddFolder(&places, folder);
	}
	const struct BoardRom* roms = &boardRoms[set->first];
	for (unsigned i = 0; i < set->count; ++i) {
		if (roms[i].load != BOARD_LOAD_COPY) {
			if (placesHave(&places, roms[i].crc)) {
				++image->files;
			} else if (!image->missing++) {
				image->firstMissing = roms[i].crc;
			}
		}
	}
	if (image->missing) {
		snprintf(error, errorSize, "The set lacks %u of its files (the first's CRC is %08X): it needs its parent's zip beside it.",
			image->missing, (unsigned) image->firstMissing);
		placesFree(&places);
		return false;
	}
	// the regions, made as large as their entries need (the ROM as large as the set says), filled
	uint8_t** region[BOARD_REGIONS] = { NULL, &image->rom, &image->pic, &image->eeprom, &image->bdEeprom };
	size_t* sizes[BOARD_REGIONS] = { NULL, &image->romSize, &image->picSize, &image->eepromSize, &image->bdEepromSize };
	for (int r = BOARD_REGION_ROM; r < BOARD_REGIONS; ++r) {
		size_t size = boardRegionSize(roms, set->count, r);
		if (r == BOARD_REGION_ROM && set->size > size) {
			size = set->size;
		}
		if (size) {
			*region[r] = malloc(size);
			if (!*region[r]) {
				snprintf(error, errorSize, "No memory for the cartridge's %zu MB.", size >> 20);
				placesFree(&places);
				boardClose(image);
				return false;
			}
			memset(*region[r], r == BOARD_REGION_ROM ? set->fill : 0, size);
			*sizes[r] = size;
		}
	}
	for (unsigned i = 0; i < set->count; ++i) {
		const struct BoardRom* r = &roms[i];
		if (r->region >= BOARD_REGIONS || !*region[r->region]) {
			continue;
		}
		if (r->load == BOARD_LOAD_COPY) {
			uint8_t* to = *region[r->region];
			size_t size = *sizes[r->region];
			if (r->source < size && r->offset < size) {
				size_t n = r->length;
				n = n > size - r->source ? size - r->source : n;
				n = n > size - r->offset ? size - r->offset : n;
				memmove(to + r->offset, to + r->source, n);
			}
			continue;
		}
		size_t size;
		uint8_t* file = placesRead(&places, r->crc, &size);
		if (file) {
			boardLay(*region[r->region], *sizes[r->region], r, file, size);
			free(file);
		}
	}
	// the GD-ROM board's program, from its disc
	if (image->board == BOARD_GD && !boardGdrom(path, s, image, error, errorSize)) {
		placesFree(&places);
		boardClose(image);
		return false;
	}
	// the M4 board's subkeys, from its PIC's readout
	if (image->board == BOARD_M4 && image->pic && image->picSize >= 0x5E8) {
		const uint8_t* p = image->pic;
		image->key = (uint32_t) (p[0x5E2] << 8 | p[0x5E0]) << 16 | (uint32_t) (p[0x5E6] << 8 | p[0x5E4]);
	}
	if (!boardBios(&places, image, set->biosSet, boardHeaderRegions(image))) {
		snprintf(error, errorSize, "No %s BIOS: its zip goes in the system folder or beside the game.",
			set->system == DC_SYSTEM_ATOMISWAVE ? "Atomiswave" : set->system == DC_SYSTEM_NAOMI2 ? "NAOMI 2" : "NAOMI");
		placesFree(&places);
		boardClose(image);
		return false;
	}
	// the MIE's boot ROM, which MAME's NAOMI BIOS sets hold
	if (set->system == DC_SYSTEM_NAOMI || set->system == DC_SYSTEM_NAOMI2) {
		size_t size;
		uint8_t* mie = placesRead(&places, 0x9B197E35, &size);
		if (mie && size == 0x800) {
			image->mie = mie;
		} else {
			free(mie);
		}
	}
	placesFree(&places);
	return true;
}

void boardClose(struct BoardImage* image) {
	free(image->rom);
	free(image->bios);
	free(image->pic);
	free(image->eeprom);
	free(image->bdEeprom);
	free(image->mie);
	memset(image, 0, sizeof(*image));
}

uint16_t boardAnalog(uint8_t channel, int position) {
	unsigned kind = channel & BOARD_ANALOG_KIND;
	uint16_t v;
	if (kind == BOARD_ANALOG_ACCEL || kind == BOARD_ANALOG_BRAKE) {
		v = (uint16_t) (position <= 0 ? 0 : position * 2 + 1);
	} else {
		v = (uint16_t) (position + 0x8000);
	}
	return channel & BOARD_ANALOG_REVERSE ? (uint16_t) ~v : v;
}
