/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The arcade boards' cartridges on the G1 bus (board.h). Included by dc.c, after the parts it uses.

// ---- The Atomiswave's ROM board
//
// The registers (16 bits each, one to a 32-bit word, written only, but for PIO's data):
//   H'00 and H'04  the EPR offset's low and high halves: the program's area, in 16-bit words
//   H'0C           the MPR file system's record to read (64 bytes each, from the MPR area's start)
//   H'10           the record of the first file, whose offset the files' offsets count from
//   H'14 and H'18  the file's offset's low and high halves, in 16-bit words
//   H'80           PIO: the ROM's word at the EPR offset, as it is (not unscrambled); a write at offset
//                  H'7FFFFF picks the mask ROM bank (0-3) of a board that has four
// A write to the EPR offset, the record or the file sets where the G1 DMA reads next. The DMA reads the
// ROM unscrambled: each 16-bit word through a bit permutation, the XOR of a permutation of its word
// address, four S-boxes and a last XOR, chosen by the game's 8-bit key. The MPR area starts where the
// header's words at H'58 and H'5A (unscrambled) say. Cah4e3 found the registers, and Andreas Naive the
// scrambling; their tables below are from MAME's awboard.cpp (BSD-3-Clause, Olivier Galibert and
// Andreas Naive).

static const uint8_t awPermutation[4][16] = {
	{ 14, 1, 11, 15, 7, 3, 8, 13, 0, 4, 2, 12, 6, 10, 5, 9 },
	{ 8, 10, 1, 3, 7, 4, 11, 2, 5, 15, 6, 0, 12, 13, 9, 14 },
	{ 4, 5, 9, 6, 1, 13, 7, 11, 10, 0, 14, 12, 8, 15, 2, 3 },
	{ 12, 7, 11, 2, 0, 5, 15, 6, 1, 8, 14, 4, 9, 13, 3, 10 },
};

struct AwSboxes {
	uint8_t s0[32], s1[16], s2[16], s3[8];
};

static const struct AwSboxes awSboxes[4] = {
	{ { 11, 8, 6, 25, 2, 7, 23, 28, 5, 10, 21, 20, 1, 26, 17, 19, 14, 27, 22, 30, 15, 4, 9, 24, 31, 3, 16, 12, 0, 18, 29, 13 },
	  { 13, 5, 9, 6, 4, 2, 11, 10, 12, 0, 8, 1, 3, 14, 15, 7 },
	  { 1, 13, 11, 3, 8, 7, 9, 10, 12, 15, 4, 14, 0, 5, 6, 2 },
	  { 3, 0, 5, 6, 2, 4, 1, 7 } },
	{ { 9, 15, 28, 7, 13, 24, 2, 23, 21, 1, 22, 16, 18, 8, 17, 31, 27, 6, 30, 12, 4, 20, 5, 19, 0, 25, 3, 29, 10, 14, 11, 26 },
	  { 5, 2, 13, 11, 8, 6, 12, 1, 4, 3, 0, 10, 14, 15, 7, 9 },
	  { 11, 6, 10, 0, 12, 1, 8, 14, 2, 9, 13, 3, 7, 4, 15, 5 },
	  { 1, 5, 6, 2, 4, 7, 3, 0 } },
	{ { 17, 25, 29, 27, 5, 11, 10, 21, 2, 8, 13, 0, 30, 3, 14, 16, 22, 1, 7, 15, 31, 18, 4, 20, 9, 19, 26, 24, 23, 28, 12, 6 },
	  { 15, 3, 2, 11, 7, 14, 6, 12, 1, 13, 0, 8, 9, 4, 10, 5 },
	  { 6, 12, 5, 7, 4, 8, 2, 3, 1, 14, 13, 11, 9, 10, 0, 15 },
	  { 5, 1, 0, 3, 4, 6, 2, 7 } },
	{ { 7, 21, 9, 20, 10, 28, 31, 11, 16, 15, 14, 30, 27, 23, 5, 25, 0, 22, 24, 2, 6, 17, 3, 18, 4, 12, 13, 19, 26, 1, 29, 8 },
	  { 10, 6, 5, 1, 13, 0, 9, 2, 15, 14, 7, 11, 8, 3, 12, 4 },
	  { 8, 6, 15, 13, 2, 7, 1, 3, 11, 0, 14, 10, 4, 5, 12, 9 },
	  { 6, 5, 4, 1, 0, 2, 3, 7 } },
};

// The last XOR by the key's low 4 bits (0 for those no game uses)
static const uint16_t awXor[16] = { 0x0000, 0, 0x97CF, 0x4BE3, 0x2255, 0x8DD6, 0, 0xC6A2, 0xA1E8, 0xB3BF, 0x3B1A, 0x547A, 0, 0x935F, 0, 0 };

// The word address's bits as they go into the XOR: bit 15 of it is the address's bit 13, and so on down
static const uint8_t awAddressBits[16] = { 13, 5, 2, 14, 10, 9, 4, 15, 11, 6, 1, 12, 8, 7, 3, 0 };

static uint16_t awUnscramble(uint16_t data, uint32_t address, uint8_t key) {
	const uint8_t* p = awPermutation[key >> 6];
	const struct AwSboxes* s = &awSboxes[(key >> 4) & 3];
	uint16_t x = 0, a = 0;
	for (unsigned b = 0; b < 16; ++b) {
		x |= (uint16_t) (((data >> p[b]) & 1) << b);
		a |= (uint16_t) (((address >> awAddressBits[b]) & 1) << (15 - b));
	}
	x ^= a;
	unsigned b0 = s->s0[x & 0x1F], b1 = s->s1[(x >> 5) & 0xF], b2 = s->s2[(x >> 9) & 0xF], b3 = s->s3[x >> 13];
	return (uint16_t) ((b3 << 13 | b2 << 9 | b1 << 5 | b0) ^ awXor[key & 0xF]);
}

// The ROM's 16-bit word at a word address (little-endian), 0 past its end
static uint16_t boardRomWord(const struct BoardCart* C, uint32_t word) {
	uint64_t at = (uint64_t) word * 2;
	return at + 1 < C->size ? (uint16_t) (C->rom[at] | C->rom[at + 1] << 8) : 0;
}

static uint16_t awWord(const struct BoardCart* C, uint32_t word) {
	return awUnscramble(boardRomWord(C, word), word, (uint8_t) C->key);
}

// Where the DMA reads from, after a write to the EPR offset (0), the record (1) or the file (2)
static void awPoint(struct DC* dc, int what) {
	struct Board* B = &dc->board;
	const struct BoardCart* C = &dc->cart;
	uint32_t mpr = C->mprOffset;
	switch (what) {
	case 0:
		B->dmaOffset = B->eprOffset * 2;
		B->dmaLimit = mpr;
		break;
	case 1:
		B->dmaOffset = mpr + B->mprRecord * 0x40;
		B->dmaLimit = C->size < 0x8000000 ? C->size : 0x8000000;
		break;
	default: {
		uint32_t record = (B->mprBank * 0x8000000 + mpr + B->mprFirstFile * 0x40 + 8) / 2;
		uint32_t start = awWord(C, record) | (uint32_t) awWord(C, record + 1) << 16;
		B->dmaOffset = (mpr + start + B->mprFileOffset * 2) & 0x7FFFFFF;
		B->dmaLimit = C->size < 0x8000000 ? C->size : 0x8000000;
		break;
	}
	}
	if (B->dmaOffset >= mpr) {
		B->dmaOffset += B->mprBank * 0x8000000;
		uint64_t limit = (uint64_t) B->dmaLimit + B->mprBank * 0x8000000;
		B->dmaLimit = (uint32_t) (limit < C->size ? limit : C->size);
	}
}

static uint32_t awRead(struct DC* dc, uint32_t offset) {
	struct Board* B = &dc->board;
	if (offset == 0x80) {
		uint32_t word = B->eprOffset & 0x3FFFFFF;
		if (word >= dc->cart.mprOffset / 2) {
			word += B->mprBank * 0x4000000;
		}
		return boardRomWord(&dc->cart, word);
	}
	return 0;
}

static void awWrite(struct DC* dc, uint32_t offset, uint32_t v) {
	struct Board* B = &dc->board;
	v &= 0xFFFF;
	switch (offset) {
	case 0x00: B->eprOffset = (B->eprOffset & 0xFFFF0000) | v; awPoint(dc, 0); break;
	case 0x04: B->eprOffset = (B->eprOffset & 0xFFFF) | v << 16; awPoint(dc, 0); break;
	case 0x0C: B->mprRecord = v; awPoint(dc, 1); break;
	case 0x10: B->mprFirstFile = v; awPoint(dc, 2); break;
	case 0x14: B->mprFileOffset = (B->mprFileOffset & 0xFFFF0000) | v; awPoint(dc, 2); break;
	case 0x18: B->mprFileOffset = (B->mprFileOffset & 0xFFFF) | v << 16; awPoint(dc, 2); break;
	case 0x80:
		// (writes to the flash ROMs, by their commands, aren't kept)
		if (B->eprOffset == 0x7FFFFF) {
			B->mprBank = v & 3;
		}
		break;
	}
}

// The G1 DMA's next bytes from the cartridge, unscrambled, as many as fit in max (a multiple of 2)
static uint32_t awDmaTake(struct DC* dc, uint8_t* out, uint32_t max) {
	struct Board* B = &dc->board;
	for (uint32_t i = 0; i + 1 < max; i += 2) {
		uint16_t w = awWord(&dc->cart, B->dmaOffset / 2 + i / 2);
		out[i] = (uint8_t) w;
		out[i + 1] = (uint8_t) (w >> 8);
	}
	B->dmaOffset += max & ~1u;
	return max & ~1u;
}

// ---- The NAOMI's cartridge board
//
// Its registers (16 bits each, one to a 32-bit word): H'00 and H'04 the PIO's offset's high and low
// halves, H'08 the PIO's data, H'0C and H'10 the DMA's offset's, H'14 the DMA's count (32-byte units),
// H'78 and H'7C the cartridge's own EEPROM (an X76F100). An offset's bit 31 makes it count on as it's
// read; the low 29 bits are the place in the ROM. ElSemi's and Deunan Knute's notes, in MAME's
// naomibd.cpp, are the source.

// ---- The M2 board's 315-5881
//
// A stream cipher: each 16-bit word of the ROM goes through a block cipher (two four-round Feistel
// networks) keyed by the game's key, the program's subkey and the word's address; 14 bits of each
// output and 2 of the next make a word. The stream starts with a header: the block's lines and line
// length, and whether it's compressed (each line then Huffman-coded, bytes repeated or copied from
// the line before). Andreas Naive's work, as MAME's 315-5881_crypt.cpp has it, is the source: the
// tables are its, the code here this file's own.

struct M2Sbox {
	uint8_t table[64];
	int8_t inputs[6];  // the input's bits (-1 none: the key's bits alone)
	int8_t outputs[2];
};

#include "board/m2tables.inc"
#include "board/m4.h"

static int m2Feistel(int input, const struct M2Sbox* boxes, uint32_t keys) {
	int out = 0;
	for (int m = 0; m < 4; ++m, keys >>= 6) {
		int in = 0;
		for (int k = 0; k < 6; ++k) {
			if (boxes[m].inputs[k] >= 0) {
				in |= ((input >> boxes[m].inputs[k]) & 1) << k;
			}
		}
		int v = boxes[m].table[(in ^ keys) & 0x3F];
		out |= (v & 1) << boxes[m].outputs[0] | ((v >> 1) & 1) << boxes[m].outputs[1];
	}
	return out;
}

static uint16_t m2Swap(uint16_t v, const uint8_t bits[16]) {
	uint16_t out = 0;
	for (int i = 0; i < 16; ++i) {
		out |= (uint16_t) (((v >> bits[i]) & 1) << (15 - i));
	}
	return out;
}

// (the game key's share of the subkeys, worked out once for each key)
static void m2GameKeys(uint32_t key, uint32_t fn1[4], uint32_t fn2[4]) {
	static uint32_t cachedKey = 0, cached1[4], cached2[4];
	static bool cachedSet = false;
	if (!cachedSet || cachedKey != key) {
		memset(cached1, 0, sizeof(cached1));
		memset(cached2, 0, sizeof(cached2));
		for (int j = 0; j < 38; ++j) {
			if ((key >> m2Fn1GameKey[j][0]) & 1) {
				cached1[m2Fn1GameKey[j][1] / 24] ^= 1u << (m2Fn1GameKey[j][1] % 24);
			}
		}
		for (int j = 0; j < 32; ++j) {
			if ((key >> m2Fn2GameKey[j][0]) & 1) {
				cached2[m2Fn2GameKey[j][1] / 24] ^= 1u << (m2Fn2GameKey[j][1] % 24);
			}
		}
		cachedKey = key;
		cachedSet = true;
	}
	memcpy(fn1, cached1, sizeof(cached1));
	memcpy(fn2, cached2, sizeof(cached2));
}

static uint16_t m2Block(uint32_t key, uint16_t subkey, uint16_t counter, uint16_t data) {
	static const uint8_t counterBits[16] = {5, 12, 14, 13, 9, 3, 6, 4, 8, 1, 15, 11, 0, 7, 10, 2};
	static const uint8_t dataBits[16] = {14, 3, 8, 12, 13, 7, 15, 4, 6, 2, 9, 5, 11, 0, 1, 10};
	static const uint8_t outBits[16] = {15, 7, 6, 14, 13, 12, 5, 4, 3, 2, 11, 10, 9, 1, 0, 8};
	uint32_t fn1[4], fn2[4];
	m2GameKeys(key, fn1, fn2);
	for (int j = 0; j < 20; ++j) {
		if ((subkey >> m2Fn1SequenceKey[j][0]) & 1) {
			fn1[m2Fn1SequenceKey[j][1] / 24] ^= 1u << (m2Fn1SequenceKey[j][1] % 24);
		}
	}
	for (int j = 0; j < 16; ++j) {
		if ((subkey >> j) & 1) {
			fn2[m2Fn2SequenceKey[j] / 24] ^= 1u << (m2Fn2SequenceKey[j] % 24);
		}
	}
	int x = m2Swap(counter, counterBits);
	int b = x >> 8, a = (x & 0xFF) ^ m2Feistel(b, m2Fn1Sboxes[0], fn1[0]);
	b ^= m2Feistel(a, m2Fn1Sboxes[1], fn1[1]);
	a ^= m2Feistel(b, m2Fn1Sboxes[2], fn1[2]);
	b ^= m2Feistel(a, m2Fn1Sboxes[3], fn1[3]);
	int middle = b << 8 | a;
	for (int j = 0; j < 16; ++j) {
		if ((middle >> j) & 1) {
			fn2[m2Fn2Middle[j] / 24] ^= 1u << (m2Fn2Middle[j] % 24);
		}
	}
	x = m2Swap(data, dataBits);
	b = x >> 8;
	a = (x & 0xFF) ^ m2Feistel(b, m2Fn2Sboxes[0], fn2[0]);
	b ^= m2Feistel(a, m2Fn2Sboxes[1], fn2[1]);
	a ^= m2Feistel(b, m2Fn2Sboxes[2], fn2[2]);
	b ^= m2Feistel(a, m2Fn2Sboxes[3], fn2[3]);
	return m2Swap((uint16_t) (b << 8 | a), outBits);
}

// The words it reads (big-endian): the ROM's, or at H'01000000 the board's RAM
static uint16_t m2Source(struct DC* dc, uint32_t address) {
	if ((address & 0xFFFF0000) == 0x01000000) {
		const uint8_t* p = &dc->board.m2Ram[2 * (address & 0x7FFF)];
		return (uint16_t) (p[0] << 8 | p[1]);
	}
	uint64_t at = 2 * (uint64_t) address;
	const struct BoardCart* C = &dc->cart;
	return at + 1 < C->size ? (uint16_t) (C->rom[at] << 8 | C->rom[at + 1]) : 0xFFFF;
}

static uint16_t m2Next(struct DC* dc) {
	struct M2Crypt* X = &dc->board.m2;
	uint16_t plain = m2Block(dc->cart.key, X->subkey, (uint16_t) X->address, m2Source(dc, X->address));
	uint16_t v = (uint16_t) ((plain & 3) | (X->last & 0xFFFC));
	X->last = plain;
	++X->address;
	return v;
}

static int m2Bit(struct DC* dc) {
	struct M2Crypt* X = &dc->board.m2;
	if (X->bit2 == 15) {
		X->bit2 = 0;
		X->bitsWord = m2Next(dc);
		X->bits[0] = (uint8_t) X->bitsWord;
		X->bits[1] = (uint8_t) (X->bitsWord >> 8);
		X->bitsAt = 0;
	} else {
		++X->bit2;
	}
	int v = (X->bits[(X->bitsAt & 1) ^ 1] >> X->bit) & 1;
	if (--X->bit < 0) {
		X->bit = 7;
		++X->bitsAt;
	}
	return v;
}

#define M2_COMPRESSED 0x20000

static void m2Start(struct DC* dc) {
	struct M2Crypt* X = &dc->board.m2;
	X->blockAt = 0;
	X->done = 0;
	X->wordAt = 2;
	if (X->bit2 < 14) {
		// (bits left from the compressed stream before: the header starts in them)
		X->header = (uint32_t) (X->bitsWord & 3) << 16;
	} else {
		X->last = 0;
		X->header = (uint32_t) m2Next(dc) << 16;
	}
	X->header |= m2Next(dc);
	X->blockLines = (int32_t) (X->header & 0xFF) + 1;
	int32_t length = (int32_t) ((X->header >> 8) & 0x1FF) + 1;
	X->blockSize = X->blockLines * length;
	if (X->header & M2_COMPRESSED) {
		X->lineSize = length;
		X->lineAt = length;
		X->bit = 7;
		X->bit2 = 15;
	}
	X->ready = 1;
}

static void m2Line(struct DC* dc) {
	static const int along[4] = {0, 1, 0, -1};
	struct M2Crypt* X = &dc->board.m2;
	X->lineSel ^= 1;
	uint8_t* now = X->lines[X->lineSel];
	const uint8_t* before = X->lines[X->lineSel ^ 1];
	X->lineAt = 0;
	int size = X->lineSize;
	for (int i = 0; i < size;) {
		// the trees: the line's first byte, inside it, and each of its last 7
		int tree = i == 0 ? 0 : i < size - 7 ? 1 : (i & 7) + 1;
		unsigned node = 0;
		while (!(node & 0x80)) {
			node = m2Trees[tree][m2Bit(dc)][node];
		}
		if (node == 0xFF) {
			continue;
		}
		int count = (int) (node & 7) + 1;
		if (node & 0x40) {
			int offset = along[(node >> 3) & 3];
			for (int j = 0; j < count && i < size; ++j, ++i) {
				now[i ^ 1] = before[((i + offset + size) % size) ^ 1];
			}
		} else {
			uint8_t byte = 0;
			for (int k = 0; k < 8; ++k) {
				byte = (uint8_t) (byte << 1 | m2Bit(dc));
			}
			for (int j = 0; j < count && i < size; ++j, ++i) {
				now[i ^ 1] = byte;
			}
		}
	}
	if (++X->blockAt == X->blockLines) {
		X->done = 1;
	}
}

// The next two bytes of the stream
static void m2Take(struct DC* dc, uint8_t out[2]) {
	struct M2Crypt* X = &dc->board.m2;
	if (!X->ready) {
		m2Start(dc);
	}
	if (X->header & M2_COMPRESSED) {
		if (X->lineAt >= X->lineSize) {
			if (X->done) {
				m2Start(dc);
			}
			m2Line(dc);
		}
		const uint8_t* p = &X->lines[X->lineSel][X->lineAt];
		X->lineAt += 2;
		out[0] = p[0];
		out[1] = p[1];
		return;
	}
	if (X->wordAt >= 2) {
		uint16_t v = m2Next(dc);
		X->word[0] = (uint8_t) v;
		X->word[1] = (uint8_t) (v >> 8);
		X->blockAt += 2;
		X->wordAt = 0;
		if (X->blockAt == X->blockSize) {
			m2Start(dc);
			X->wordAt = 0;
		}
	}
	out[0] = X->word[X->wordAt];
	out[1] = X->word[X->wordAt + 1];
	X->wordAt += 2;
}

// ---- The cartridge's X76F100
//
// Its lines are the board's register H'78 (bit 0 SDA, 1 SCL, 2 CS, 3 RST, all as written) and H'7C (bit
// 15 SDA as read). CS low selects it; RST rising answers with its 4 bytes (each bit as SCL falls, the
// lowest first). SDA falling while SCL is high starts a command, rising stops; then 8-bit bytes in
// (each bit as SCL rises, the highest first, a ninth clock for the acknowledge): the command (H'80 + 2
// times the 8-byte sector write, H'81 + that read, H'FC and H'FE change the write and read passwords),
// the 8-byte password, then H'55 polls until it's taken; then data, 8 bytes at a time, in or out (out
// until the program stops acknowledging). Eight wrong passwords in a row clear it all. As MAME's
// x76f100.cpp (BSD-3-Clause; smf) has it.

enum { X76_STOP, X76_RESET, X76_COMMAND, X76_PASSWORD, X76_VERIFY, X76_READ, X76_WRITE };
#define X76_RESPONSE 0
#define X76_WRITE_PASSWORD 4
#define X76_READ_PASSWORD 12
#define X76_DATA 20

static int x76Offset(const struct X76f100* X) {
	int at = ((X->command >> 1) & 15) * 8 + X->byte;
	return at < 112 ? at : -1;
}

static void x76Clock(struct X76f100* X, int scl) {
	if (X->cs) {
		X->scl = (uint8_t) scl;
		return;
	}
	bool rising = !X->scl && scl, falling = X->scl && !scl;
	switch (X->state) {
	case X76_RESET:
		if (falling) {
			if (X->bit == 0) {
				X->shift = X->data[X76_RESPONSE + X->byte];
			}
			X->sdar = X->shift & 1;
			X->shift >>= 1;
			if (++X->bit == 8) {
				X->bit = 0;
				X->byte = (uint8_t) ((X->byte + 1) & 3);
			}
		}
		break;
	case X76_COMMAND:
	case X76_PASSWORD:
	case X76_VERIFY:
	case X76_WRITE:
		if (!rising) {
			break;
		}
		if (X->bit < 8) {
			X->shift = (uint8_t) (X->shift << 1 | (X->sdaw != 0));
			++X->bit;
			break;
		}
		// the acknowledge's clock: the byte's taken
		X->sdar = 0;
		if (X->state == X76_COMMAND) {
			X->command = X->shift;
			X->state = X76_PASSWORD;
		} else if (X->state == X76_PASSWORD) {
			X->buffer[X->byte++] = X->shift;
			if (X->byte == 8) {
				X->state = X76_VERIFY;
				const uint8_t* password = X->data + ((X->command & 0xE1) == 0x81 ? X76_READ_PASSWORD : X76_WRITE_PASSWORD);
				X->accepted = !memcmp(password, X->buffer, 8);
				if (!X->accepted && ++X->tries >= 8) {
					memset(X->data + X76_WRITE_PASSWORD, 0, sizeof(X->data) - X76_WRITE_PASSWORD);
					X->tries = 0;
					X->changed = 1;
				}
			}
		} else if (X->state == X76_VERIFY) {
			if (X->shift == 0x55) {
				if (X->accepted) {
					X->tries = 0;
					if ((X->command & 0x81) == 0x81) {
						X->state = X76_READ;
					} else if ((X->command & 0x81) == 0x80) {
						X->state = X76_WRITE;
					}
				} else {
					X->sdar = 1;  // not acknowledged
				}
			}
		} else {
			X->buffer[X->byte++] = X->shift;
			if (X->byte == 8) {
				if (X->command == 0xFC || X->command == 0xFE) {
					memcpy(X->data + (X->command == 0xFC ? X76_WRITE_PASSWORD : X76_READ_PASSWORD), X->buffer, 8);
				} else {
					for (X->byte = 0; X->byte < 8; ++X->byte) {
						int at = x76Offset(X);
						if (at < 0) {
							break;
						}
						X->data[X76_DATA + at] = X->buffer[X->byte];
					}
				}
				X->byte = 0;
				X->changed = 1;
			}
		}
		X->bit = 0;
		X->shift = 0;
		break;
	case X76_READ:
		if (!rising) {
			break;
		}
		if (X->bit < 8) {
			if (X->bit == 0) {
				int at = x76Offset(X);
				X->shift = at < 0 ? 0 : X->data[X76_DATA + at];
			}
			X->sdar = (X->shift >> 7) & 1;
			X->shift = (uint8_t) (X->shift << 1);
			++X->bit;
		} else {
			X->bit = 0;
			X->sdar = 0;
			if (!X->sdaw) {
				++X->byte;  // acknowledged: the next byte
			}
		}
		break;
	}
	X->scl = (uint8_t) scl;
}

static void x76Write(struct X76f100* X, uint32_t v) {
	int cs = (v >> 2) & 1, rst = (v >> 3) & 1, scl = (v >> 1) & 1, sda = v & 1;
	if (X->cs != cs) {
		X->state = X76_STOP;
		if (cs) {
			X->sdar = 0;
		}
		X->cs = (uint8_t) cs;
	}
	if (!X->rst && rst && !cs) {
		X->state = X76_RESET;
		X->bit = 0;
		X->byte = 0;
	}
	X->rst = (uint8_t) rst;
	x76Clock(X, scl);
	if (!cs && X->scl) {
		if (!X->sdaw && sda) {
			X->state = X76_STOP;
			X->sdar = 0;
		} else if (X->sdaw && !sda) {
			if (X->state == X76_STOP) {
				X->state = X76_COMMAND;
			}
			X->bit = 0;
			X->byte = 0;
			X->shift = 0;
			X->sdar = 0;
		}
	}
	X->sdaw = (uint8_t) sda;
}

// A cartridge's X76F100 as it comes when its set has none: its answer to reset, no write password, the
// read password the BIOS uses, and its data blank (H'A1 H'09, 30 spaces, 16 '0's, then zeros), as the
// x76f100_eeprom.bin of MAME's NAOMI BIOS set has it
static void boardX76Blank(struct X76f100* X) {
	static const uint8_t blank[20] = { 0x19, 0x00, 0xAA, 0x55, 0, 0, 0, 0, 0, 0, 0, 0, 'i', 'y', 'h', 'k', 't', 'm', 'h', 'm' };
	memcpy(X->data, blank, sizeof(blank));
	X->data[X76_DATA] = 0xA1;
	X->data[X76_DATA + 1] = 0x09;
	memset(X->data + X76_DATA + 2, ' ', 30);
	memset(X->data + X76_DATA + 32, '0', 16);
	memset(X->data + X76_DATA + 48, 0, 64);
	X->changed = 0;
}

static uint32_t x76Read(const struct X76f100* X) {
	return (uint32_t) (X->cs ? 1 : X->sdar) << 15;
}

// ---- The M1 board's decompression
//
// Its DMA (with the offset's bit 29 clear) reads a compressed stream: 32-bit words (each XORed with the
// board's key, its bytes mixed), whose bits, from the top, code bytes. The stream starts with a
// dictionary of 111 bytes; then 00 and 2 bits is one of the first 4 (0 a byte that follows), 010 and 2
// the next 4, 011 and 3 the next 8, 10 and 5 the next 32, 11 and 6 the last 63 (the last of them the
// stream's end). With the dictionary's first byte's bit 6 each byte is taken from the one two before.
// As MAME's naomim1.cpp (BSD-3-Clause; Olivier Galibert, Andreas Naive) has it.

static uint32_t m1Word(struct DC* dc) {
	struct M1M4* S = &dc->board.m14;
	const struct BoardCart* C = &dc->cart;
	uint8_t b[4];
	for (int i = 0; i < 4; ++i) {
		b[i] = (uint64_t) S->address + i < C->size ? C->rom[S->address + i] : 0xFF;
	}
	S->address += 4;
	// (the key as the board holds it: its bytes the other way)
	uint32_t key = __builtin_bswap32(C->key);
	return key ^ ((uint32_t) (b[1] ^ b[3]) << 24 | (uint32_t) (b[0] ^ b[2]) << 16 | (uint32_t) b[1] << 8 | b[0]);
}

static uint32_t m1Bits(struct DC* dc, int n) {
	struct M1M4* S = &dc->board.m14;
	if (n > S->bitsHave) {
		S->bits = S->bits << 32 | m1Word(dc);
		S->bitsHave += 32;
	}
	S->bitsHave -= n;
	return (uint32_t) (S->bits >> S->bitsHave) & ((1u << n) - 1);
}

static uint32_t m1Look(struct DC* dc, int n) {
	struct M1M4* S = &dc->board.m14;
	if (n > S->bitsHave) {
		S->bits = S->bits << 32 | m1Word(dc);
		S->bitsHave += 32;
	}
	return (uint32_t) (S->bits >> (S->bitsHave - n)) & ((1u << n) - 1);
}

static void m1Start(struct DC* dc) {
	struct M1M4* S = &dc->board.m14;
	S->bits = 0;
	S->bitsHave = 0;
	S->ended = 0;
	S->made = 0;
	for (int i = 0; i < 111; ++i) {
		S->dict[i] = (uint8_t) m1Bits(dc, 8);
	}
}

static uint8_t m1Byte(struct DC* dc) {
	struct M1M4* S = &dc->board.m14;
	if (S->ended) {
		return 0;
	}
	unsigned at;
	switch (m1Look(dc, 3)) {
	case 0: case 1:
		m1Bits(dc, 2);
		at = m1Bits(dc, 2);
		if (at == 0) {
			at = 0x100 | m1Bits(dc, 8);  // the byte itself
		}
		break;
	case 2:
		m1Bits(dc, 3);
		at = m1Bits(dc, 2) + 4;
		break;
	case 3:
		m1Bits(dc, 3);
		at = m1Bits(dc, 3) + 8;
		break;
	case 4: case 5:
		m1Bits(dc, 2);
		at = m1Bits(dc, 5) + 16;
		break;
	default:
		m1Bits(dc, 2);
		at = m1Bits(dc, 6) + 48;
		if (at == 111) {
			S->ended = 1;
			return 0;
		}
		break;
	}
	uint8_t v = at & 0x100 ? (uint8_t) at : S->dict[at];
	if ((S->dict[0] & 0x40) && S->made >= 2) {
		v = (uint8_t) (S->last[0] - v);
	}
	S->last[0] = S->last[1];
	S->last[1] = v;
	++S->made;
	return v;
}

// ---- The M4 board's decryption (board/m4.h), with the PIO's offset's bit 30

static uint16_t m4Word(struct DC* dc) {
	struct M1M4* S = &dc->board.m14;
	const struct BoardCart* C = &dc->cart;
	uint16_t in = (uint64_t) S->address + 1 < C->size ? (uint16_t) (C->rom[S->address] | C->rom[S->address + 1] << 8) : 0;
	uint16_t v = m4Decrypt(C->key, in, &S->iv);
	S->address += 2;
	if (++S->counter == 16) {
		S->counter = 0;
		S->iv = 0;
	}
	return v;
}

// The flash's CFI answers (from the S29GL512N's data sheet, as MAME's naomim4.cpp has them)
static const uint8_t m4Cfi[] = {
	0x51, 0x00, 0x52, 0x00, 0x59, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x27, 0x00, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x00, 0x07, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x00, 0x05, 0x00, 0x04, 0x00,
	0x00, 0x00, 0x1A, 0x00, 0x02, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x01, 0x00, 0xFF, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x50, 0x00, 0x52, 0x00, 0x49, 0x00, 0x31, 0x00, 0x33, 0x00, 0x10, 0x00, 0x02, 0x00,
	0x01, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0xB5, 0x00, 0xC5, 0x00, 0x04, 0x00, 0x01, 0x00,
};
#define M4_CFI_FROM 0x20  // (the table's first 32 bytes are zeros)

// ---- The M1 and M4 boards' reads

static bool naomiStreams(const struct DC* dc) {
	return dc->cart.type == BOARD_M1 || dc->cart.type == BOARD_M4;
}

static void m14Setup(struct DC* dc, uint32_t address, bool dma) {
	struct M1M4* S = &dc->board.m14;
	S->haveWord = 0;
	if (dc->cart.type == BOARD_M1) {
		S->address = address & 0x1FFFFFFF;
		S->on = dma && !(address & 0x20000000);
		if (S->on) {
			m1Start(dc);
		}
	} else {
		S->address = address & 0x1FFFFFFE;
		S->on = (dc->board.romOffset & 0x40000000) != 0;
		S->iv = 0;
		S->counter = 0;
	}
}

// The next two bytes (step: past them, as a counting offset or a DMA goes on)
static void m14Take(struct DC* dc, uint8_t out[2], bool step) {
	struct M1M4* S = &dc->board.m14;
	const struct BoardCart* C = &dc->cart;
	if (S->cfi && ((S->address >> 26) & 7) < (C->id & 0x7F)) {
		uint32_t at = (S->address & 0xFFFF) - M4_CFI_FROM;
		out[0] = (S->address & 0xFFFF) >= M4_CFI_FROM && at < sizeof(m4Cfi) ? m4Cfi[at] : 0;
		out[1] = (S->address & 0xFFFF) >= M4_CFI_FROM && at + 1 < sizeof(m4Cfi) ? m4Cfi[at + 1] : 0;
	} else if (S->on && dc->cart.type == BOARD_M1) {
		if (!S->haveWord) {
			S->word = m1Byte(dc);
			S->word |= (uint16_t) (m1Byte(dc) << 8);
			S->haveWord = 1;
		}
		out[0] = (uint8_t) S->word;
		out[1] = (uint8_t) (S->word >> 8);
		S->haveWord = !step;
		return;
	} else if (S->on) {
		if (!S->haveWord) {
			S->word = m4Word(dc);
			S->haveWord = 1;
		}
		out[0] = (uint8_t) S->word;
		out[1] = (uint8_t) (S->word >> 8);
		S->haveWord = !step;
		return;
	} else {
		bool in = (uint64_t) S->address + 1 < C->size;
		uint8_t none = dc->cart.type == BOARD_M4 ? 0 : 0xFF;
		out[0] = in ? C->rom[S->address] : none;
		out[1] = in ? C->rom[S->address + 1] : none;
	}
	if (step) {
		S->address += 2;
	}
}

// Two bytes of the cartridge at an offset (PIO's or DMA's: bit 30 the M2's decryption, bit 29 its ROM's
// 8 MB layout and not the 4 MB one)
static bool naomiDecrypting(const struct DC* dc, uint32_t at) {
	return dc->cart.type == BOARD_M2 && (at & 0x40000000) && (at & 0x1FFFF) == 0x1FFFE;
}

static void naomiTake(struct DC* dc, uint32_t at, uint8_t out[2]) {
	const struct BoardCart* C = &dc->cart;
	if (dc->cart.type == BOARD_M2) {
		if (at & 0x40000000) {
			if (naomiDecrypting(dc, at)) {
				m2Take(dc, out);
			} else {
				out[0] = out[1] = 0xFF;
			}
			return;
		}
		if (!(dc->board.romOffset & 0x20000000)) {
			at = (at & 0x103FFFFF) | (at & 0x07C00000) << 1;
		}
	}
	at &= 0x1FFFFFFF;
	out[0] = at < C->size ? C->rom[at] : 0xFF;
	out[1] = at + 1 < C->size ? C->rom[at + 1] : 0xFF;
}

#include "board/dimm.inc"

static uint32_t naomiRead(struct DC* dc, uint32_t offset) {
	struct Board* B = &dc->board;
	if (dc->cart.dimm && offset >= 0x3C && offset <= 0x4C) {
		return dimmRead(dc, offset);
	}
	switch (offset) {
	case 0x08: {
		if (naomiStreams(dc)) {
			if (!B->pioReady) {
				m14Setup(dc, B->romOffset, false);
				B->pioReady = 1;
			}
			uint8_t two[2];
			m14Take(dc, two, (B->romOffset & 0x80000000) != 0);
			return (uint32_t) (two[0] | two[1] << 8);
		}
		if (!B->pioReady) {
			B->pioAt = B->romOffset & 0x7FFFFFFF;
			B->pioReady = 1;
		}
		uint8_t two[2];
		naomiTake(dc, B->pioAt, two);
		if ((B->romOffset & 0x80000000) && !naomiDecrypting(dc, B->pioAt)) {
			B->pioAt += 2;
		}
		return (uint32_t) (two[0] | two[1] << 8);
	}
	case 0x14:
		// the M1 board's ID
		return dc->cart.type == BOARD_M1 ? dc->cart.id & 0xFFFF : 0xFFFF;
	case 0x34:
		// the M4 board's ID (its bit 7: the EPR ROM, IC7, on)
		return dc->cart.type == BOARD_M4 ? dc->cart.id & 0xFF80 : 0xFFFF;
	case 0x50:
	case 0x54:
		// the multi-board link's offset and data, which a board with no link reads as 1 (Flycast's
		// notes): its BIOS and games take that for a board on its own, rather than waiting half a minute
		// for the others to sync
		return 1;
	case 0x7C:
		return x76Read(&B->x76);
	}
	return 0xFFFF;
}

static void naomiWrite(struct DC* dc, uint32_t offset, uint32_t v) {
	struct Board* B = &dc->board;
	v &= 0xFFFF;
	if (dc->cart.dimm && offset >= 0x3C && offset <= 0x4C) {
		dimmWrite(dc, offset, v);
		return;
	}
	switch (offset) {
	case 0x00: B->romOffset = (B->romOffset & 0xFFFF) | v << 16; B->pioReady = 0; break;
	case 0x04: B->romOffset = (B->romOffset & 0xFFFF0000) | v; B->pioReady = 0; break;
	case 0x08:
		if (dc->cart.type == BOARD_M4) {
			// the flash's CFI query, and its end
			if ((B->romOffset & 0xFFFF) == 0x00AA && v == 0x98) {
				B->m14.cfi = 1;
			} else if ((B->romOffset & 0xFFFF) == 0 && v == 0xF0) {
				B->m14.cfi = 0;
			}
		}
		if (dc->cart.type == BOARD_M2 && (B->romOffset & 0x40000000)) {
			// the M2's RAM, or its decryption's address and subkey
			uint32_t at = B->romOffset & 0x1FFFF;
			struct M2Crypt* X = &B->m2;
			if (B->romOffset & 0x20000) {
				B->m2Ram[at & 0xFFFE] = (uint8_t) v;
				B->m2Ram[(at & 0xFFFE) + 1] = (uint8_t) (v >> 8);
			} else if (at == 0x1FFF8) {
				X->address = (X->address & 0xFFFF0000) | v;
				X->ready = 0;
			} else if (at == 0x1FFFA) {
				X->address = (X->address & 0xFFFF) | v << 16;
				X->ready = 0;
				X->bit = 7;
				X->bit2 = 15;
			} else if (at == 0x1FFFC) {
				X->subkey = (uint16_t) v;
				X->ready = 0;
			}
		}
		if (B->romOffset & 0x80000000) {
			B->romOffset += 2;
		}
		break;
	case 0x0C: B->naomiDmaOffset = (B->naomiDmaOffset & 0xFFFF) | v << 16; B->dmaReady = 0; break;
	case 0x10: B->naomiDmaOffset = (B->naomiDmaOffset & 0xFFFF0000) | v; B->dmaReady = 0; break;
	case 0x14: B->dmaCount = v; break;
	case 0x78: x76Write(&B->x76, v); break;
	}
}

static uint32_t naomiDmaTake(struct DC* dc, uint8_t* out, uint32_t max) {
	struct Board* B = &dc->board;
	if (naomiStreams(dc)) {
		if (!B->dmaReady) {
			m14Setup(dc, B->naomiDmaOffset, true);
			B->dmaReady = 1;
		}
		for (uint32_t i = 0; i < max; i += 2) {
			uint8_t two[2];
			m14Take(dc, two, true);
			out[i] = two[0];
			if (i + 1 < max) {
				out[i + 1] = two[1];
			}
		}
		return max;
	}
	if (!B->dmaReady) {
		B->dmaAt = B->naomiDmaOffset & 0x7FFFFFFF;
		B->dmaReady = 1;
	}
	if (naomiDecrypting(dc, B->dmaAt)) {
		for (uint32_t i = 0; i + 1 < max; i += 2) {
			m2Take(dc, &out[i]);
		}
		if (max & 1) {
			uint8_t two[2];
			m2Take(dc, two);
			out[max - 1] = two[0];
		}
		return max;
	}
	if (dc->cart.type != BOARD_M2 || (B->romOffset & 0x20000000) || (B->dmaAt & 0x40000000)) {
		const struct BoardCart* C = &dc->cart;
		uint32_t at = B->dmaAt & 0x1FFFFFFF;
		for (uint32_t i = 0; i < max; ++i) {
			out[i] = (uint64_t) at + i < C->size && !(B->dmaAt & 0x40000000) ? C->rom[at + i] : 0xFF;
		}
	} else {
		for (uint32_t i = 0; i < max; i += 2) {
			uint8_t two[2];
			naomiTake(dc, B->dmaAt + i, two);
			out[i] = two[0];
			if (i + 1 < max) {
				out[i + 1] = two[1];
			}
		}
	}
	B->dmaAt += max;
	return max;
}

// ---- The NAOMI's settings (the MIE's EEPROM), fitted to the cartridge
//
// (The main board's EEPROM holds the board's serial, as the cartridge's X76F100 does; the BIOS only
// reads it.) The BIOS keeps two records in the MIE's: its own settings (bytes 2-17, repeated at 20; a CRC
// of them at 0 and 18) and the game's (its CRC, size and padded size at 36, those again at 40, its data
// twice from 44). Its own hold the game's ID (3-6), the screen's orientation (2, bit 0 vertical), the
// cabinet's players (8, bits 4-5) and the coins' settings (9-17). A game stops at the BIOS's check when
// they don't fit it (a vertical screen's game on a horizontal screen, a 4-player game on a 2-player
// cabinet), until the operator sets them in the test menu: as Flycast does, the record is made for the
// cartridge when it isn't the cartridge's, and the orientation and players set to what the header asks.

// (the BIOS's CRC: a 32-bit register, its top half the CRC, each byte put in its lowest and shifted up a
// bit at a time, H'1021 added to the top half as a bit leaves it; then 8 more shifts)
static uint16_t naomiEepromCrc(const uint8_t* p, unsigned n) {
	uint32_t r = 0xDEBDEB00;
	for (unsigned i = 0; i <= n; ++i) {
		if (i < n) {
			r = (r & 0xFFFFFF00) + p[i];
		}
		for (int b = 0; b < 8; ++b) {
			r = r & 0x80000000 ? (r << 1) + 0x10210000 : r << 1;
		}
	}
	return (uint16_t) (r >> 16);
}

static void naomiEepromSet(uint8_t* e, unsigned at, uint8_t v) {
	e[at] = e[at + 18] = v;
	uint16_t crc = naomiEepromCrc(e + 2, 16);
	e[0] = e[18] = (uint8_t) crc;
	e[1] = e[19] = (uint8_t) (crc >> 8);
}

static void boardEepromFit(struct DC* dc) {
	const struct BoardCart* C = &dc->cart;
	uint8_t h[0x430];
	if (C->type < BOARD_ROM || C->type == BOARD_GD || C->size < sizeof(h)) {
		return;
	}
	if (C->type == BOARD_M4) {
		m4Header(C->rom, C->key, h, sizeof(h));
	} else {
		memcpy(h, C->rom, sizeof(h));
	}
	if (memcmp(h, "NAOMI", 5) && memcmp(h, "Naomi2", 6)) {
		return;
	}
	struct Eeprom93* E = &dc->board.mie.eeprom;
	uint8_t* e = E->data;
	uint8_t cabinet = h[0x429], vertical = h[0x42B];
	if (memcmp(e + 3, h + 0x134, 4) || naomiEepromCrc(e + 2, 16) != (uint16_t) (e[0] | e[1] << 8)) {
		for (unsigned i = 0; i < 4; ++i) {
			naomiEepromSet(e, 3 + i, h[0x134 + i]);
		}
		naomiEepromSet(e, 7, 9);
		naomiEepromSet(e, 8, cabinet & 8 ? 0x30 : cabinet & 4 ? 0x20 : cabinet & 2 ? 0x10 : 0);
		const uint8_t* coin = h + 0x1E0;  // the header's coin settings for Japan, used where it gives them
		if (coin[0] == 1) {
			naomiEepromSet(e, 2, (coin[1] & 1) | 0x10);
			if (coin[2] == 1) {
				naomiEepromSet(e, 8, e[8] | 1);
			}
			naomiEepromSet(e, 9, (uint8_t) (coin[3] - 1));
			naomiEepromSet(e, 10, coin[6] ? coin[6] : 1);
			naomiEepromSet(e, 11, coin[4] ? coin[4] : 1);
			naomiEepromSet(e, 12, coin[5] ? coin[5] : 1);
			naomiEepromSet(e, 13, coin[7]);
			for (unsigned i = 0; i < 4; ++i) {
				naomiEepromSet(e, 14 + i, (uint8_t) (coin[8 + 2 * i] | coin[9 + 2 * i] << 4));
			}
		} else {
			naomiEepromSet(e, 2, vertical & 2 ? 0x11 : 0x10);
			naomiEepromSet(e, 9, 0);
			naomiEepromSet(e, 10, 1);
			naomiEepromSet(e, 11, 1);
			naomiEepromSet(e, 12, 1);
			naomiEepromSet(e, 13, 0);
			for (unsigned i = 0; i < 4; ++i) {
				naomiEepromSet(e, 14 + i, 0x11);
			}
		}
		E->changed = 1;
	}
	uint8_t at2 = vertical == 2 ? e[2] | 1 : vertical == 1 ? e[2] & ~1 : e[2];
	if (at2 != e[2]) {
		naomiEepromSet(e, 2, at2);
		E->changed = 1;
	}
	// the players: the most the header allows, unless it allows those set
	unsigned players = e[8] >> 4 & 3;
	if (cabinet && cabinet < 0x10 && !(cabinet & 1u << players)) {
		uint8_t to = cabinet & 8 ? 0x30 : cabinet & 4 ? 0x20 : cabinet & 2 ? 0x10 : 0;
		naomiEepromSet(e, 8, (uint8_t) (to | (e[8] & 1)));
		E->changed = 1;
	}
}

// ---- The NAOMI's drive board
//
// A driving game sends its wheel's motor 4-byte packets on MIDI: the command with bit 7 set (0 the
// motor on or off, 1 the forces' limits, 3 its power, 4 the torque, 5 a rumble, 6 a damper, 7 a spring's
// offset...), two bytes of 7 bits, and the three's XOR in 7 bits. The board answers each with the wheel's
// position, the same way: H'90, its upper and lower 7 bits (of 14, H'2000 the centre), their XOR. The
// games wait for that answer. After a reset (H'7F) the game checks the motor turns the wheel: until it
// turns the motor off, nobody holds the wheel and it turns as the torque (command 4: 14 bits, H'80
// none) pushes it, each frame, until it reaches a stop. The wheel is the I/O board's first analog
// channel (every driving cabinet's), so the game sees it turn there too, as it does on the cabinet,
// where the wheel's potentiometer is what the I/O board reads; a game may wait for it to move (one
// that doesn't see it move says the board doesn't answer). Otherwise the wheel is where the player
// holds it. What the commands ask of the motor isn't felt. (The protocol as Flycast's notes on it, and
// the drive board translators' documentation, describe it.)

static void boardDriveMidi(struct DC* dc, uint8_t byte) {
	struct DriveBoard* D = &dc->board.drive;
	if (byte & 0x80) {
		D->at = 0;
	}
	if (D->at >= 4) {
		return;
	}
	D->packet[D->at++] = byte;
	if (D->at == 4 && ((D->packet[0] ^ D->packet[1] ^ D->packet[2]) & 0x7F) == D->packet[3]) {
		switch (D->packet[0] & 0x7F) {
		case 0:
			if (D->packet[2] == 0) {
				D->calibrating = 0;
			}
			break;
		case 4: D->torque = (D->packet[1] << 7 | D->packet[2]) - 0x80; break;
		case 0x7F:
			D->calibrating = 1;
			D->position = 0x2000;
			break;
		}
		unsigned position = (unsigned) D->position;
		uint8_t answer[4] = { 0x90, (uint8_t) (position >> 7 & 0x7F), (uint8_t) (position & 0x7F), 0 };
		answer[3] = (answer[0] ^ answer[1] ^ answer[2]) & 0x7F;
		for (unsigned i = 0; i < 4; ++i) {
			aicaMidiIn(&dc->aica, answer[i]);
		}
	}
}

// Each frame: the wheel turned by the motor (a step as large as the torque's four packet bytes made
// before), or where the player holds it
static void boardDriveFrame(struct DC* dc) {
	struct DriveBoard* D = &dc->board.drive;
	if (D->calibrating) {
		int32_t p = D->position + 4 * D->torque;
		D->position = p < 0 ? 0 : p > 16383 ? 16383 : p;
	} else {
		D->position = dc->arcadeIn.analog[0] >> 2;
	}
}

// The controls as the I/O board reads them: the wheel where the motor has turned it, while it does
static const struct ArcadeInputs* boardInputs(struct DC* dc) {
	if (!dc->board.drive.calibrating) {
		return &dc->arcadeIn;
	}
	dc->boardIn = dc->arcadeIn;
	dc->boardIn.analog[0] = (uint16_t) (dc->board.drive.position << 2);
	return &dc->boardIn;
}

// ---- The board, whichever it is

// (the EEPROMs keep what they hold)
static void boardReset(struct DC* dc) {
	struct Eeprom93 mainEeprom = dc->board.mainEeprom, mieEeprom = dc->board.mie.eeprom;
	struct X76f100 x76 = dc->board.x76;
	struct CardRw cards = dc->board.cards;
	struct Hopper hopper = dc->board.hopper;
	struct KartCards kart = dc->board.kart;
	uint8_t encoderBoard = dc->board.mie.encoderBoard, dispenser = dc->board.mie.dispenser, floorMat = dc->board.mie.floorMat;
	memset(&dc->board, 0, sizeof(dc->board));
	dc->board.cards = cards;  // (the cards stay in)
	dc->board.hopper = hopper;  // (and the hopper board keeps its counts and settings)
	dc->board.hopper.started = 0;
	dc->board.hopper.length = 0;
	dc->board.kart = kart;  // (the card reader keeps its card)
	dc->board.kart.length = 0;
	memcpy(dc->board.x76.data, x76.data, sizeof(x76.data));
	dc->board.x76.changed = x76.changed;
	dc->board.x76.cs = 1;
	dc->board.mainEeprom = mainEeprom;
	dc->board.mainEeprom.wide = 1;
	eeprom93Reset(&dc->board.mainEeprom);
	dc->board.mie.eeprom = mieEeprom;
	dc->board.mie.encoderBoard = encoderBoard;  // (the cabinet's I/O boards stay)
	dc->board.mie.dispenser = dispenser;
	dc->board.mie.floorMat = floorMat;
	mieReset(&dc->board.mie);
	dc->board.elan.instance = dc->board.elan.gmp = dc->board.elan.lightModel = ELAN_NONE;
	dc->board.elan.reg30 = 0x31;
	for (unsigned i = 0; i < 16; ++i) {
		dc->board.elan.lights[i] = ELAN_NONE;
	}
}

static bool boardNaomi(const struct DC* dc) {
	return dc->cart.type == BOARD_ROM || dc->cart.type == BOARD_M1 || dc->cart.type == BOARD_M2 || dc->cart.type == BOARD_M4;
}

static uint32_t boardRead(struct DC* dc, uint32_t offset) {
	if (dc->cart.type == BOARD_AW) {
		return awRead(dc, offset);
	}
	if (boardNaomi(dc)) {
		return naomiRead(dc, offset);
	}
	return 0;
}

static void boardWrite(struct DC* dc, uint32_t offset, uint32_t v) {
	if (dc->cart.type == BOARD_AW) {
		awWrite(dc, offset, v);
	} else if (boardNaomi(dc)) {
		naomiWrite(dc, offset, v);
	}
}

static uint32_t boardDmaTake(struct DC* dc, uint8_t* out, uint32_t max) {
	if (dc->cart.type == BOARD_AW) {
		return awDmaTake(dc, out, max);
	}
	if (boardNaomi(dc)) {
		return naomiDmaTake(dc, out, max);
	}
	// nothing there: zeros
	memset(out, 0, max);
	return max;
}

// The Atomiswave's I/O at H'00600000 (MAME's notes): H'280 the coins (bits 0-3 coin 1-4, 0 for in),
// H'284 its EX ID (the controls' type in bits 4-7, read back as written)
static bool awIoRead(struct DC* dc, uint32_t offset, uint32_t* v) {
	switch (offset) {
	case 0x280: *v = ~dc->coins & 0xF; return true;
	case 0x284: *v = dc->board.awExId; return true;
	}
	*v = 0;
	return true;
}

static void awIoWrite(struct DC* dc, uint32_t offset, uint32_t v) {
	if (offset == 0x284) {
		dc->board.awExId = v & 0xF0;
	}
}
