/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The NAOMI's MIE, its JVS I/O board and its serial EEPROMs (naomi.h). A source file of its own, because
// the Z80's register names (z80.inc's macros) are the SH-4's too.
//
// The MIE is a Z80 at about 16 MHz with 2 KB of boot ROM; the BIOS sends it its program over Maple and it
// runs that from its RAM. Its memory: the ROM at H'0000, the Maple interface at H'7000 (repeated every
// H'40 to H'77FF: its control register's 3 bytes, the length register, the 8-word transfer buffer), RAM
// at H'7800-H'FFFF. Its ports: H'00-H'07 general I/O (3 drives its EEPROM; 5 reads the board's DIP switch,
// test and service buttons and the EEPROM's data), H'08 their directions (a bit set: input), H'10-H'15
// the JVS serial port's data, destination, line control and status, H'30 the interrupts enabled, H'50 the
// Maple interrupt's level, H'70 those pending (an interrupt's vector is H'F2 + 2 x its level), H'90 the
// JVS line's control (bit 0 falling: a message sent), H'91 its sense lines (H'8C, bit 1 set once the board
// nearest the MIE has its address). A frame from Maple goes into
// the transfer buffer and raises the Maple interrupt; the program sets the control register's transmit
// bit with its reply there, which goes back 20 us later. MAME's notes (mie.cpp) are the source, its
// patch of the boot ROM's RAM test too, which the BIOS doesn't wait for after a reset.

#include "board/naomi.h"

#include <string.h>

enum {
	CTRL_TXB = 0x000001,   // transmit
	CTRL_CTXB = 0x000002,  // transmit, more to come
	CTRL_ENDP = 0x000004,  // the reply ends with this part
	CTRL_EMP = 0x000100,   // the buffer is empty
	CTRL_BFOV = 0x000800,  // overflow
	CTRL_RXB = 0x001000,   // receiving
	CTRL_RFB = 0x002000,   // received
	CTRL_TFB = 0x004000,   // transmitted
	CTRL_HRES = 0x008000,  // the reset pattern came
};

enum {
	MIE_CLOCK = 16000000,
	MIE_REPLY_DELAY = MIE_CLOCK / 50000,  // 20 us
	MIE_WAIT_MAX = MIE_CLOCK / 200,       // how long a frame is waited for: 5 ms
};

// ---- The 93C46
//
// Each instruction: a start bit (1), two opcode bits, the address (6 bits for words, 7 for bytes), then
// for WRITE and WRAL the data. READ (10) shifts the word out after a dummy 0; WRITE (01) and ERASE (11)
// change one word, ERAL (00 10) and WRAL (00 01) all, after EWEN (00 11) and until EWDS (00 00). A write
// is done at once (its ready signal is high when CS next rises).

void eeprom93Reset(struct Eeprom93* E) {
	E->cs = E->clk = E->di = 0;
	E->out = 1;
	E->writable = 0;
	E->reading = 0;
	E->bits = 0;
	E->shift = 0;
	E->outBits = 0;
}

static unsigned eeprom93Words(const struct Eeprom93* E) {
	return E->wide ? 64 : 128;
}

static void eeprom93Store(struct Eeprom93* E, unsigned address, uint32_t value) {
	if (E->wide) {
		E->data[(address & 63) * 2] = (uint8_t) value;
		E->data[(address & 63) * 2 + 1] = (uint8_t) (value >> 8);
	} else {
		E->data[address & 127] = (uint8_t) value;
	}
	E->changed = 1;
}

static uint32_t eeprom93Load(const struct Eeprom93* E, unsigned address) {
	return E->wide ? (uint32_t) (E->data[(address & 63) * 2] | E->data[(address & 63) * 2 + 1] << 8) : E->data[address & 127];
}

void eeprom93Lines(struct Eeprom93* E, bool cs, bool clk, bool di) {
	if (!cs) {
		E->cs = 0;
		E->bits = 0;
		E->shift = 0;
		E->reading = 0;
		E->out = 1;  // ready
		E->clk = clk;
		return;
	}
	bool rising = clk && !E->clk;
	E->cs = 1;
	E->clk = clk;
	E->di = di;
	if (!rising) {
		return;
	}
	if (E->reading) {
		E->out = (uint8_t) ((E->outWord >> (E->outBits - 1)) & 1);
		if (!--E->outBits) {
			E->reading = 0;
		}
		return;
	}
	if (!E->bits && !di) {
		return;  // waiting for the start bit
	}
	E->shift = E->shift << 1 | di;
	++E->bits;
	unsigned addressBits = E->wide ? 6 : 7, dataBits = E->wide ? 16 : 8;
	unsigned head = 3 + addressBits;
	if (E->bits < head) {
		return;
	}
	unsigned op = (E->shift >> (E->bits - 3)) & 3;
	unsigned address = (E->shift >> (E->bits - head)) & ((1u << addressBits) - 1);
	if (E->bits == head) {
		if (op == 2) {
			// READ: a dummy 0, then the word, its top bit first
			E->outWord = eeprom93Load(E, address);
			E->outBits = (uint8_t) dataBits;
			E->reading = 1;
			E->out = 0;
			E->bits = 0;
			E->shift = 0;
		} else if (op == 3) {
			if (E->writable) {
				eeprom93Store(E, address, E->wide ? 0xFFFF : 0xFF);
			}
			E->bits = 0x80;  // done until CS falls
		} else if (op == 0) {
			unsigned sub = address >> (addressBits - 2);
			if (sub == 3) {
				E->writable = 1;
			} else if (sub == 0) {
				E->writable = 0;
			} else if (sub == 2 && E->writable) {
				for (unsigned w = 0; w < eeprom93Words(E); ++w) {
					eeprom93Store(E, w, E->wide ? 0xFFFF : 0xFF);
				}
			}
			if (sub != 1) {
				E->bits = 0x80;
			}
		}
		return;
	}
	if (E->bits == head + dataBits && (op == 1 || op == 0)) {
		uint32_t value = E->shift & ((1u << dataBits) - 1);
		if (E->writable) {
			if (op == 1) {
				eeprom93Store(E, address, value);
			} else {
				for (unsigned w = 0; w < eeprom93Words(E); ++w) {
					eeprom93Store(E, w, value);
				}
			}
		}
		E->bits = 0x80;
	}
}

// ---- The JVS I/O board (Sega's 837-13551): 2 players of 13 switches, 2 coin slots, 8 analog
// channels, 6 outputs

static const char ioName[] = "SEGA ENTERPRISES,LTD.;I/O BD JVS;837-13551";

// One command of a message to the board: what it adds to the reply at d, and how many bytes of the
// message it took (0: a bad parameter)
static unsigned ioCommand(struct Mie* M, const struct ArcadeInputs* in, const uint8_t* s, unsigned n, uint8_t** d, uint8_t resets) {
	uint8_t* o = *d;
	unsigned took = 0;
	switch (s[0]) {
	case 0xF0:
		// the reset, twice in a row
		if (n >= 2 && s[1] == 0xD9) {
			M->ioResets = (uint8_t) (resets + 1);
			if (M->ioResets == 2) {
				M->ioAddress = 0xFF;
				M->ioResets = 0;
				M->ioOutputs = 0;
			}
			took = 2;
		}
		break;
	case 0x10:
		*o++ = 1;
		memcpy(o, ioName, sizeof(ioName));
		o += sizeof(ioName);
		took = 1;
		break;
	case 0x11: *o++ = 1; *o++ = 0x11; took = 1; break;  // the command format's version
	case 0x12: *o++ = 1; *o++ = 0x20; took = 1; break;  // JVS's
	case 0x13: *o++ = 1; *o++ = 0x10; took = 1; break;  // the communication's
	case 0x14: {
		static const uint8_t features[] = { 0x01, 2, 13, 0, 0x02, 2, 0, 0, 0x03, 8, 16, 0, 0x12, 6, 0, 0, 0x00 };
		*o++ = 1;
		memcpy(o, features, sizeof(features));
		o += sizeof(features);
		took = 1;
		break;
	}
	case 0x20:
		// the switches: the system byte, then each player's
		if (n >= 3 && s[1] <= 2 && s[2] <= 2) {
			uint8_t system = in->system;
			uint16_t players[2] = { in->players[0], in->players[1] };
			if (M->dispenser) {
				// A card dispenser's lines: the first player's start when it's ready, right when it's
				// empty, the second's start when a card has jammed. It's kept stocked and ready, but
				// for while the test switch is held (the BIOS's menu takes start with it); the switch
				// itself shows from the read after it's first seen.
				if (!(system & 0x80)) {
					players[0] |= 0x8000;
					M->dispenserTest = 0;
				} else if (!M->dispenserTest) {
					M->dispenserTest = 1;
					system &= 0x7F;
				}
				players[0] &= ~0x0400;
				players[1] &= ~0x8000;
			}
			if (M->floorMat) {
				players[0] |= 0x0020;  // the mat's connected line, on the first player's fifth button
			}
			*o++ = 1;
			*o++ = system;
			for (unsigned p = 0; p < s[1]; ++p) {
				for (unsigned b = 0; b < s[2]; ++b) {
					*o++ = (uint8_t) (players[p] >> (8 * (1 - b)));
				}
			}
			took = 3;
		}
		break;
	case 0x21:
		if (n >= 2 && s[1] >= 1 && s[1] <= 2) {
			*o++ = 1;
			for (unsigned c = 0; c < s[1]; ++c) {
				*o++ = (uint8_t) (M->ioCoins[c] >> 8 & 0x3F);
				*o++ = (uint8_t) M->ioCoins[c];
			}
			took = 2;
		}
		break;
	case 0x22:
		if (n >= 2 && s[1] <= 8) {
			*o++ = 1;
			for (unsigned c = 0; c < s[1]; ++c) {
				*o++ = (uint8_t) (in->analog[c] >> 8);
				*o++ = (uint8_t) in->analog[c];
			}
			took = 2;
		}
		break;
	case 0x30:
	case 0x31:
		if (n >= 4 && s[1] >= 1 && s[1] <= 2) {
			int32_t count = s[2] << 8 | s[3];
			M->ioCoins[s[1] - 1] = (uint16_t) (M->ioCoins[s[1] - 1] + (s[0] == 0x30 ? -count : count));
			*o++ = 1;
			took = 4;
		}
		break;
	case 0x32:
		if (n >= 2 && s[1] <= 1 && n >= 2u + s[1]) {
			if (s[1]) {
				M->ioOutputs = s[2] & 0xFC;
			}
			*o++ = 1;
			took = 2u + s[1];
		}
		break;
	case 0x38:
		if (n >= 3 && s[1] <= 6) {
			uint8_t m = (uint8_t) (0x80 >> s[1]);
			M->ioOutputs = s[2] == 0 ? M->ioOutputs & ~m : s[2] == 1 ? M->ioOutputs | m : M->ioOutputs ^ m;
			*o++ = 1;
			took = 3;
		}
		break;
	default:
		return ~0u;  // unknown
	}
	*d = o;
	return took;
}

// ---- The encoder board (Sega's 837-13938): a player of 9 switches, 4 rotary encoders, 8 outputs. In the
// cabinets that have one it sits at the line's far end, so it takes the first address. What it reports
// is from Flycast's notes on the board.

static const char encName[] = "SEGA ENTERPRISES,LTD.;837-13938 ENCORDER BD  ;Ver0.01;99/08";

// As ioCommand(), for the encoder board
static unsigned encCommand(struct Mie* M, const struct ArcadeInputs* in, const uint8_t* s, unsigned n, uint8_t** d, uint8_t resets) {
	uint8_t* o = *d;
	unsigned took = 0;
	switch (s[0]) {
	case 0xF0:
		if (n >= 2 && s[1] == 0xD9) {
			M->encResets = (uint8_t) (resets + 1);
			if (M->encResets == 2) {
				M->encAddress = 0xFF;
				M->encResets = 0;
				M->encOutputs = 0;
			}
			took = 2;
		}
		break;
	case 0x10:
		*o++ = 1;
		memcpy(o, encName, sizeof(encName));
		o += sizeof(encName);
		took = 1;
		break;
	case 0x11: *o++ = 1; *o++ = 0x11; took = 1; break;
	case 0x12: *o++ = 1; *o++ = 0x20; took = 1; break;
	case 0x13: *o++ = 1; *o++ = 0x10; took = 1; break;
	case 0x14: {
		static const uint8_t features[] = { 0x01, 1, 9, 0, 0x04, 4, 0, 0, 0x12, 8, 0, 0, 0x00 };
		*o++ = 1;
		memcpy(o, features, sizeof(features));
		o += sizeof(features);
		took = 1;
		break;
	}
	case 0x20:
		// the system byte, then the player's switches (the first player's, as the other board has them)
		if (n >= 3 && s[1] <= 1 && s[2] <= 2) {
			*o++ = 1;
			*o++ = in->system;
			for (unsigned p = 0; p < s[1]; ++p) {
				for (unsigned b = 0; b < s[2]; ++b) {
					*o++ = (uint8_t) (in->players[0] >> (8 * (1 - b)));
				}
			}
			took = 3;
		}
		break;
	case 0x23:
		// the encoders' counts, 16 bits each
		if (n >= 2 && s[1] <= 4) {
			*o++ = 1;
			for (unsigned c = 0; c < s[1]; ++c) {
				int16_t count = in->rotary[c];
				if (M->encoderBoard == MIE_TURNTABLES && !(c & 1)) {
					// a turntable: its motor turns it on while the player's hand isn't turning it
					unsigned t = c / 2;
					if ((M->ioOutputs & 0x10) && count == M->platterHeld[t]) {
						M->platter[t] = (int16_t) (M->platter[t] - 10);
					}
					M->platterHeld[t] = count;
					count = (int16_t) (count + M->platter[t]);
				}
				*o++ = (uint8_t) ((uint16_t) count >> 8);
				*o++ = (uint8_t) count;
			}
			took = 2;
		}
		break;
	case 0x32:
		if (n >= 2 && s[1] <= 1 && n >= 2u + s[1]) {
			if (s[1]) {
				M->encOutputs = s[2];
			}
			*o++ = 1;
			took = 2u + s[1];
		}
		break;
	case 0x38:
		if (n >= 3 && s[1] <= 8) {
			uint8_t m = (uint8_t) (0x80 >> s[1]);
			M->encOutputs = s[2] == 0 ? M->encOutputs & ~m : s[2] == 1 ? M->encOutputs | m : M->encOutputs ^ m;
			*o++ = 1;
			took = 3;
		}
		break;
	default:
		return ~0u;
	}
	*d = o;
	return took;
}

// A message on the line (decoded: destination, length, its commands): the reply (decoded too) in
// M->jvsRecv. A message to every board (H'FF) is answered by the one nearest the MIE.
static void ioMessage(struct Mie* M, const struct ArcadeInputs* in) {
	const uint8_t* s = M->jvsSend;
	unsigned n = M->jvsSendSize;
	M->jvsRecvSize = 0;
	M->jvsRecvEncoded = 0;
	if (n < 3 || !s[0] || s[1] != n - 1) {
		// a checksum error, as near as can be said
		M->jvsRecv[0] = 0;
		M->jvsRecv[1] = 2;
		M->jvsRecv[2] = 3;
		M->jvsRecvSize = 3;
		return;
	}
	uint8_t dest = s[0];
	const uint8_t* body = s + 2;
	unsigned size = n - 2;
	uint8_t* r = M->jvsRecv + 2;
	unsigned replied = 0;
	bool toEncoder = M->encoderBoard && dest != 0xFF && dest == M->encAddress;
	if (size == 2 && body[0] == 0xF1) {
		// the address set, to the board without one furthest along the line
		if (M->encoderBoard && M->encAddress == 0xFF) {
			M->encAddress = body[1];
		} else {
			M->ioAddress = body[1];
		}
		r[0] = 1;
		r[1] = 1;
		replied = 2;
	} else if (dest == 0xFF || dest == M->ioAddress || toEncoder) {
		uint8_t resets = M->ioResets, encResets = M->encResets;
		M->ioResets = 0;
		M->encResets = 0;
		if (dest == 0xFF && M->encoderBoard && size == 2 && body[0] == 0xF0) {
			// a reset reaches every board; the encoder board's answer is lost under the other's
			uint8_t scratch[8], *e = scratch;
			encCommand(M, in, body, size, &e, encResets);
		}
		uint8_t* d = r;
		*d++ = 1;
		for (unsigned at = 0; at < size;) {
			unsigned took = toEncoder ? encCommand(M, in, body + at, size - at, &d, encResets)
				: ioCommand(M, in, body + at, size - at, &d, resets);
			if (took == ~0u) {
				d = r;
				*d++ = 2;  // an unknown command
				break;
			}
			if (!took) {
				*d++ = 2;  // a bad parameter
				break;
			}
			at += took;
		}
		replied = (unsigned) (d - r);
	}
	if (replied) {
		M->jvsRecv[0] = 0;
		M->jvsRecv[1] = (uint8_t) (replied + 1);
		M->jvsRecvSize = (uint16_t) (replied + 2);
	}
}

// The line's framing: a sync byte (H'E0), then each byte, H'D0 and H'E0 sent as H'D0 and the byte less
// 1; the sum of the bytes last
static void jvsEncode(uint8_t* b, uint16_t* size) {
	if (!*size) {
		return;
	}
	uint8_t sum = 0;
	for (unsigned i = 0; i < *size; ++i) {
		sum = (uint8_t) (sum + b[i]);
	}
	uint8_t plain[JVS_BUFFER];
	unsigned n = *size;
	memcpy(plain, b, n);
	plain[n++] = sum;
	unsigned o = 0;
	b[o++] = 0xE0;
	for (unsigned i = 0; i < n && o + 2 < JVS_BUFFER; ++i) {
		if (plain[i] == 0xD0 || plain[i] == 0xE0) {
			b[o++] = 0xD0;
			b[o++] = (uint8_t) (plain[i] - 1);
		} else {
			b[o++] = plain[i];
		}
	}
	*size = (uint16_t) o;
}

static void jvsDecode(uint8_t* b, uint16_t* size) {
	unsigned o = 0;
	for (unsigned i = 0; i < *size; ++i) {
		uint8_t t = b[i];
		if (!i && t == 0xE0) {
			continue;
		}
		if (t == 0xD0 && i + 1 < *size) {
			t = (uint8_t) (b[++i] + 1);
		}
		b[o++] = t;
	}
	*size = (uint16_t) (o ? o - 1 : 0);  // the sum dropped
}

// ---- The Z80's bus

static struct Mie* mie;
static const uint8_t* mieRom;
static const struct ArcadeInputs* mieIn;
static int64_t mieClocks;

#define z80 (mie->z80)

static void mieRecalcIrq(void);

static uint8_t mieMemRead(uint16_t a) {
	if (a < 0x0800) {
		// (the RAM test skipped: MAME's patch, a jump at H'144 to H'1D8)
		if (a >= 0x144 && a < 0x147) {
			static const uint8_t jump[3] = { 0xC3, 0xD8, 0x01 };
			return jump[a - 0x144];
		}
		return mieRom ? mieRom[a] : 0xFF;
	}
	if (a < 0x7000) {
		return 0xFF;
	}
	if (a < 0x7800) {
		unsigned o = a & 0x3F;
		if (o < 3) {
			return (uint8_t) (mie->control >> (8 * o));
		}
		if (o == 3) {
			return mie->lreg;
		}
		if (o < 0x24) {
			o -= 4;
			return (uint8_t) (mie->tbuf[o >> 2] >> (8 * (o & 3)));
		}
		return 0;
	}
	return mie->ram[a - 0x7800];
}

static void mieControlWrite(unsigned o, uint8_t v) {
	uint32_t before = mie->control;
	mie->control = (mie->control & ~(0xFFu << (8 * o))) | (uint32_t) v << (8 * o);
	if ((!(before & CTRL_TXB) && (mie->control & CTRL_TXB)) || (!(before & CTRL_CTXB) && (mie->control & CTRL_CTXB))) {
		mie->control &= ~(uint32_t) (CTRL_TFB | CTRL_RXB | CTRL_RFB | CTRL_BFOV | CTRL_EMP);
		unsigned words = mie->lreg + 1u;
		words = words > MIE_TBUF ? MIE_TBUF : words;
		mie->replyWords = (uint8_t) words;
		memcpy(mie->replyTbuf, mie->tbuf, words * 4);
		mie->replyPartial = !(mie->control & CTRL_ENDP);
		mie->timer = MIE_REPLY_DELAY;
	}
}

static void mieMemWrite(uint16_t a, uint8_t v) {
	if (a < 0x7000) {
		return;
	}
	if (a < 0x7800) {
		unsigned o = a & 0x3F;
		if (o < 3) {
			mieControlWrite(o, v);
		} else if (o == 3) {
			mie->lreg = v;
		} else if (o < 0x24) {
			o -= 4;
			unsigned shift = 8 * (o & 3);
			mie->tbuf[o >> 2] = (mie->tbuf[o >> 2] & ~(0xFFu << shift)) | (uint32_t) v << shift;
		}
		return;
	}
	mie->ram[a - 0x7800] = v;
}

// Port 5: the DIP switch (bit 0 set: 31 kHz), test (bit 4) and service (5, 6) low when pressed, the
// EEPROM's data (7)
static uint8_t mieGpioIn(unsigned port) {
	if (port == 5) {
		uint8_t v = 0x0F;
		v |= mieIn && mieIn->test ? 0 : 0x10;
		v |= mieIn && mieIn->service ? 0 : 0x60;
		v |= mie->eeprom.out ? 0x80 : 0;
		return v;
	}
	return 0xFF;
}

static void mieGpioOut(unsigned port) {
	if (port == 3) {
		uint8_t v = mie->gpio[3];
		eeprom93Lines(&mie->eeprom, v & 0x20, v & 0x40, v & 0x10);
	}
}

static uint8_t miePortRead(uint16_t address) {
	uint8_t p = (uint8_t) address;
	if (p < 8) {
		return mie->gpioDir & (1u << p) ? mieGpioIn(p) : mie->gpio[p];
	}
	switch (p) {
	case 0x08: return mie->gpioDir;
	case 0x10:
		if (mie->jvsLcr & 0x80) {
			return 0;
		}
		if (!mie->jvsRecvEncoded) {
			jvsEncode(mie->jvsRecv, &mie->jvsRecvSize);
			mie->jvsRecvEncoded = 1;
		}
		return mie->jvsReadAt < mie->jvsRecvSize ? mie->jvsRecv[mie->jvsReadAt++] : 0;
	case 0x15:
		if (!mie->jvsRecvEncoded) {
			jvsEncode(mie->jvsRecv, &mie->jvsRecvSize);
			mie->jvsRecvEncoded = 1;
		}
		return (uint8_t) (0x60 | (mie->jvsReadAt < mie->jvsRecvSize));
	case 0x30: return mie->irqEnable;
	case 0x50: return mie->mapleIrqLevel;
	case 0x70: return mie->irqPending;
	case 0x91:
		// the I/O board is there, and has its address once it's set
		return (uint8_t) (0x8C | (mie->ioAddress != 0xFF ? 2 : 0));
	}
	return 0;
}

static void miePortWrite(uint16_t address, uint8_t v) {
	uint8_t p = (uint8_t) address;
	if (p < 8) {
		mie->gpio[p] = v;
		if (!(mie->gpioDir & (1u << p))) {
			mieGpioOut(p);
		}
		return;
	}
	switch (p) {
	case 0x08: {
		uint8_t nowOut = (uint8_t) ((v ^ mie->gpioDir) & ~v);
		mie->gpioDir = v;
		for (unsigned i = 0; i < 7; ++i) {
			if (nowOut & (1u << i)) {
				mieGpioOut(i);
			}
		}
		break;
	}
	case 0x10:
		if (!(mie->jvsLcr & 0x80) && mie->jvsSendSize < JVS_BUFFER) {
			mie->jvsSend[mie->jvsSendSize++] = v;
		}
		break;
	case 0x12: mie->jvsDest = v; break;
	case 0x13: mie->jvsLcr = v; break;
	case 0x30: mie->irqEnable = v; mieRecalcIrq(); break;
	case 0x50: mie->mapleIrqLevel = v; break;
	case 0x70: mie->irqPending = v; mieRecalcIrq(); break;
	case 0x90:
		if ((mie->jvsControl & 1) && !(v & 1)) {
			// a message sent: decoded, answered
			mie->jvsRecvSize = 0;
			if (mie->jvsSendSize) {
				jvsDecode(mie->jvsSend, &mie->jvsSendSize);
				ioMessage(mie, mieIn);
			}
			mie->jvsSendSize = 0;
			mie->jvsReadAt = 0;
		}
		mie->jvsControl = v;
		break;
	}
}

static void mieRecalcIrq(void) {
}

static void mieRaise(int level) {
	if (level >= 0 && level < 7) {
		mie->irqPending |= (uint8_t) (1u << level);
	}
}

#define Z80_STEP(clocks) (mieClocks += (clocks))
#define Z80_READ(address) mieMemRead(address)
#define Z80_FETCH(address) mieMemRead(address)
#define Z80_WRITE(address, data) mieMemWrite((address), (data))
#define Z80_IN(address) miePortRead(address)
#define Z80_OUT(address, data) miePortWrite((address), (data))
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"  // (the MIE has no NMI)
#include "z80.inc"
#pragma GCC diagnostic pop

// The 20 us after a frame came or a reply was asked for
static void mieTimer(void) {
	if (mie->control & CTRL_RXB) {
		mie->control &= ~(uint32_t) CTRL_RXB;
		mie->control |= CTRL_RFB;
		mieRaise(mie->mapleIrqLevel);
	}
	if (mie->control & (CTRL_TXB | CTRL_CTXB)) {
		for (unsigned i = 0; i < mie->replyWords && mie->replyCount < MIE_REPLY; ++i) {
			mie->reply[mie->replyCount++] = mie->replyTbuf[i];
		}
		mie->lreg = (uint8_t) (mie->lreg - mie->replyWords);
		if (mie->replyPartial) {
			mie->control &= ~(uint32_t) CTRL_CTXB;
			mie->control |= CTRL_EMP;
		} else {
			mie->control &= ~(uint32_t) (CTRL_TXB | CTRL_CTXB);
			mie->control |= CTRL_TFB | CTRL_EMP;
			mie->replyDone = 1;
		}
	}
	if (mie->control & CTRL_HRES) {
		mieRaise(mie->mapleIrqLevel);
	}
}

// Runs up to clocks, or until a reply is done (stopAtReply)
static void mieExecute(int64_t clocks, bool stopAtReply) {
	mieClocks = 0;
	while (mieClocks < clocks && !(stopAtReply && mie->replyDone)) {
		int64_t before = mieClocks;
		uint8_t ready = mie->irqEnable & mie->irqPending & 0x7F;
		if (ready && z80.iff1 && !z80.ei) {
			unsigned level = 0;
			while (!(ready & (1u << level))) {
				++level;
			}
			if (z80Irq((uint8_t) (0xF2 + 2 * level))) {
				mie->irqPending &= (uint8_t) ~(1u << level);
			}
		}
		if (z80.halt && !(mie->irqEnable & mie->irqPending & 0x7F) && mie->timer <= 0) {
			// halted, nothing to wake it before the time is up
			mieClocks = clocks;
			break;
		}
		z80Instruction();
		if (mie->timer > 0) {
			mie->timer -= (int32_t) (mieClocks - before);
			if (mie->timer <= 0) {
				mie->timer = 0;
				mieTimer();
			}
		}
	}
}

static void mieEnter(struct Mie* M, const uint8_t* rom, const struct ArcadeInputs* in) {
	mie = M;
	mieRom = rom;
	mieIn = in;
}

void mieReset(struct Mie* M) {
	struct Eeprom93 eeprom = M->eeprom;
	uint8_t encoderBoard = M->encoderBoard, dispenser = M->dispenser, floorMat = M->floorMat;
	memset(M, 0, sizeof(*M));
	M->eeprom = eeprom;
	M->encoderBoard = encoderBoard;
	M->dispenser = dispenser;
	M->floorMat = floorMat;
	M->encAddress = 0xFF;
	eeprom93Reset(&M->eeprom);
	M->gpioDir = 0xFF;
	M->mapleIrqLevel = 0xFF;
	M->ioAddress = 0xFF;
	mie = M;
	z80Power(MOSFET_CMOS);
	z80Reset();
}

void mieLoaded(struct Mie* M) {
	mie = M;
	z80Loaded();
	if (M->replyCount > MIE_REPLY) {
		M->replyCount = 0;
	}
	if (M->replyWords > MIE_TBUF) {
		M->replyWords = MIE_TBUF;
	}
	if (M->jvsSendSize > JVS_BUFFER) {
		M->jvsSendSize = 0;
	}
	if (M->jvsRecvSize > JVS_BUFFER) {
		M->jvsRecvSize = 0;
	}
}

static void mieCoins(struct Mie* M, const struct ArcadeInputs* in) {
	if (!in) {
		return;
	}
	uint8_t rising = (uint8_t) (in->coins & ~M->coinsBefore);
	for (unsigned c = 0; c < 2; ++c) {
		if (rising & (1u << c)) {
			M->ioCoins[c] = (uint16_t) ((M->ioCoins[c] + 1) & 0x3FFF);
		}
	}
	M->coinsBefore = in->coins;
}

void mieRun(struct Mie* M, const uint8_t* rom, const struct ArcadeInputs* in, uint64_t cpuNow) {
	mieEnter(M, rom, in);
	mieCoins(M, in);
	// (2 of its clocks for 25 of the CPU's: what is left over waits for the next time)
	uint64_t steps = cpuNow > M->synced ? (cpuNow - M->synced) / 25 : 0;
	M->synced = cpuNow > M->synced ? M->synced + steps * 25 : cpuNow;
	M->owed += (int64_t) (steps * 2);
	if (M->owed > MIE_CLOCK / 10) {
		M->owed = MIE_CLOCK / 10;
	}
	if (M->owed > 0) {
		int64_t want = M->owed;
		mieExecute(want, false);
		M->owed -= mieClocks;
	}
}

unsigned mieFrame(struct Mie* M, const uint8_t* rom, const struct ArcadeInputs* in, const uint32_t* frame, unsigned words, uint32_t* reply, unsigned max) {
	mieEnter(M, rom, in);
	mieCoins(M, in);
	unsigned n = words < MIE_TBUF ? words : MIE_TBUF;
	memcpy(M->tbuf, frame, n * 4);
	M->lreg = (uint8_t) (n - 1);
	M->control &= ~(uint32_t) (CTRL_HRES | CTRL_TXB | CTRL_TFB | CTRL_RFB | CTRL_BFOV);
	M->control |= CTRL_RXB;
	M->timer = MIE_REPLY_DELAY;
	M->replyCount = 0;
	M->replyDone = 0;
	mieExecute(MIE_WAIT_MAX, true);
	M->owed -= mieClocks;
	if (M->replyDone) {
		// it goes on as the reply goes back (the CPU's Maple DMA takes it meanwhile): its program sees
		// the reply sent before the next frame comes
		M->replyDone = 0;
		mieExecute(MIE_REPLY_DELAY * 4, false);
		M->owed -= mieClocks;
		M->replyDone = 1;
	}
	if (!M->replyDone) {
		return 0;
	}
	unsigned out = M->replyCount < max ? M->replyCount : max;
	memcpy(reply, M->reply, out * 4);
	M->replyCount = 0;
	M->replyDone = 0;
	return out;
}

void mieMapleReset(struct Mie* M) {
	mie = M;
	M->control &= ~(uint32_t) (CTRL_RXB | CTRL_TXB | CTRL_TFB | CTRL_RFB | CTRL_BFOV);
	M->control |= CTRL_HRES;
	M->timer = MIE_REPLY_DELAY;
}
