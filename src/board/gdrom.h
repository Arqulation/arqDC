/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

// The NAOMI's GD-ROM board (the DIMM board) as it works in its cartridge-like way: its program is a file
// on the GD-ROM, DES-encrypted, which the board reads into its memory and decrypts with the key its PIC
// holds; from then on the NAOMI reads it as it would a ROM cartridge, and the board's command registers
// say no DIMM board (H'FFFF). MAME's notes on the board (naomigd.cpp) say where the PIC keeps the file's
// name and the key, and how the disc names the file.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The program on the disc image at path (arqulators/disc/gdimage.h's kinds), with the PIC's dump (the 16 KB
// binary, or the short form some sets have): the decrypted file in *rom (malloc'd, padded with zeros to
// a power of two) and its size. False, with why in error, when it can't be had.
bool gdromLoad(const char* path, const uint8_t* pic, size_t picSize, uint8_t** rom, size_t* size, char* error, size_t errorSize);

// DES (FIPS 46-3) on a 64-bit block, its first byte the most significant: 16 rounds' keys from a key, and
// a block encrypted or decrypted with them
struct GdromDes {
	uint64_t keys[16];
};
void gdromDesKey(struct GdromDes* des, uint64_t key);
uint64_t gdromDes(const struct GdromDes* des, uint64_t block, bool decrypt);
