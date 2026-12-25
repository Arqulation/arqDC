/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// FSCA (src/sh4/sh4fipr.h) against a table of sines read from a console: fscatest <file>, the file being
// the 32768 singles (little-endian) the SH7091's FSCA gives for the angles 0 to H'7FFF, rounding to
// nearest (tests/README.md says where it comes from). Every value has to match, bit for bit. The last
// line is a hash of every result, sine and cosine, both rounding modes, all 65536 angles, which has to be
// the same on every host.

#include <stdint.h>
#include <stdio.h>

#include "sh4/sh4fipr.h"

int main(int argc, char** argv) {
	if (argc != 2) {
		fprintf(stderr, "usage: fscatest <fsca-table.bin>\n");
		return 2;
	}
	FILE* f = fopen(argv[1], "rb");
	if (!f) {
		perror(argv[1]);
		return 2;
	}
	static uint8_t raw[32768 * 4];
	size_t got = fread(raw, 1, sizeof(raw), f);
	int extra = fgetc(f);
	fclose(f);
	if (got != sizeof(raw) || extra != EOF) {
		fprintf(stderr, "%s: not 32768 singles\n", argv[1]);
		return 2;
	}
	int bad = 0;
	for (uint32_t a = 0; a < 32768; ++a) {
		uint32_t want = raw[4 * a] | raw[4 * a + 1] << 8 | raw[4 * a + 2] << 16 | (uint32_t) raw[4 * a + 3] << 24;
		uint32_t have = sh4FscaSin(a, false);
		if (have != want && ++bad <= 10) {
			printf("angle %04X: console %08X, arqDC %08X\n", a, want, have);
		}
	}
	// FNV-1a over every result
	uint64_t hash = 0xCBF29CE484222325ull;
	int table = 0;  // (the interpreter's table against the sums it is made of)
	for (int rz = 0; rz < 2; ++rz) {
		for (uint32_t a = 0; a < 65536; ++a) {
			uint32_t v[2] = { sh4FscaSin(a, rz), sh4FscaSin(a + 0x4000, rz) };
			table += sh4FscaLook(a, rz) != v[0];
			for (int i = 0; i < 2; ++i) {
				for (int b = 0; b < 32; b += 8) {
					hash = (hash ^ ((v[i] >> b) & 0xFF)) * 0x100000001B3ull;
				}
			}
		}
	}
	printf("%d of 32768 differ, %d of the table's; hash %016llX\n", bad, table, (unsigned long long) hash);
	return bad != 0 || table != 0;
}
