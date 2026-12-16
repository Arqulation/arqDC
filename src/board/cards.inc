// The NAOMI's card reader/writers (board.h's struct CardRw). Included by dc.c after maple.inc.
//
// The cabinets of the beetle card games had an RFID chip reader/writer in front of each player, on
// Maple ports B and C through a "MAPLE/232C CONVERT BD" (MIE-based) each. MAME's NAOMI notes name the
// boards the sets need; Flycast's notes give what the game asks of them, which is all that's done here
// (not the MIE's program or the serial line to the reader). Each answers as a Maple device whose function
// is a custom one (H'00100000 as the word lies in RAM), and to the game's own commands with H'FE (an
// unknown function's code) whose first word is the reader's status: bit 0 no card in, bit 6 the card
// locked. Those replies keep the frame's recipient and sender where they were instead of swapping them,
// and the games look at that. Being MIEs, they also answer as one does from its boot ROM: H'82 with
// the MIE's ID, and H'80 taking a program (each part answered with H'81, its first word with the sum of
// its bytes in the low byte; the last part, H'FF in its second byte, with H'07). Those replies carry the
// addresses the MIE gives every reply (recipient H'00, sender H'20), whatever the port. The commands:
//
//   D0, 90, 91, A0, C1      the status (D0 also forgets a D4)
//   D4                      the status; the next A1 reads the whole card
//   A1                      the status and the card's serial number (8 bytes), or all 128 bytes after a D4
//   B1 n m 0 0 data         m words of data written at word n
//   D1 c                    a counter taken down by one (c: 03, 0C, 30 or C0 for byte 19, 18, 17 or 16)
//   D9, DA                  the card locked; unlocked and given back (no card in until another goes in)
//
// A card is in from the start, as the cabinet's attendant would put one in: the card's 128 bytes are
// its two serial words, a key made from the second, its access settings, four counters (19 down to 16)
// and user data.

enum {
	CARDS_FUNCTION = 0x00100000,
	CARDS_ANSWER = MAPLE_REPLY_BAD_FUNCTION,
};

static const struct MapleIdentity cardsIdentity = {
	{ CARDS_FUNCTION & 0xFF, (CARDS_FUNCTION >> 8) & 0xFF, (CARDS_FUNCTION >> 16) & 0xFF, CARDS_FUNCTION >> 24 },
	0xFF, 0, "MAPLE/232C CONVERT BD", 0x0069, 0x0120, "",
};

// A blank card for the reader of unit (0 or 1): its serial numbers fixed for each (the same card each
// time, for repeatable runs), the key the second's complement with each byte's halves swapped; series
// two of the beetle cards have bit 6 of the second serial number's top byte set
static void cardsBlank(uint8_t* card, unsigned unit, bool second) {
	static const uint8_t blank[48] = {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
		0x04, 0xF6, 0x00, 0xAA,  // its extension, access and mode
		0x23, 0xFF, 0xFF, 0xFF,  // the counters
		[44] = 0x23, 0xFF, 0xFF, 0xFF,  // the counters' most
	};
	memset(card, 0, 128);
	memcpy(card, blank, sizeof(blank));
	const uint8_t serial[8] = { 0x4E, 0x41, 0x4F, 0x4D, 0x00, 0x86, 0x07, (uint8_t) (0x31 + unit) };
	memcpy(card, serial, 8);
	card[4] = (uint8_t) ((card[4] & 0x3F) | (second ? 0x40 : 0));
	uint32_t key = ~((uint32_t) card[4] << 24 | (uint32_t) card[5] << 16 | (uint32_t) card[6] << 8 | card[7]);
	key = (key >> 4 & 0x0F0F0F0F) | (key << 4 & 0xF0F0F0F0);
	for (unsigned i = 0; i < 4; ++i) {
		card[8 + i] = (uint8_t) (key >> (24 - 8 * i));
	}
}

// After a cartridge goes in: whether its cabinet has the readers (the header's name for Japan), and a
// card in each that has none yet
static void cardsFit(struct DC* dc) {
	struct CardRw* R = &dc->board.cards;
	const struct BoardCart* C = &dc->cart;
	uint8_t h[0x50];
	R->present = 0;
	if (C->type < BOARD_ROM || C->type == BOARD_GD || C->size < sizeof(h)) {
		return;
	}
	if (C->type == BOARD_M4) {
		m4Header(C->rom, C->key, h, sizeof(h));
	} else {
		memcpy(h, C->rom, sizeof(h));
	}
	// The beetle card cabinets' card dispenser, on the I/O board (mie.c): the card games' and the
	// earlier ones' that sold cards without the readers
	dc->board.mie.dispenser = !memcmp(h + 0x30, "MKG TKOB", 8) || !memcmp(h + 0x30, "MUSHIKING", 9) ||
	                          !memcmp(h + 0x30, "MUSHIUSA '04 1ST VER0.900-", 26);
	if (memcmp(h + 0x30, "MKG TKOB", 8)) {
		return;
	}
	R->present = 1;
	bool second = !memcmp(h + 0x30, "MKG TKOB 2 JPN VER2.001-", 24) || !memcmp(h + 0x30, "MKG TKOB 4 JPN VER2.000-", 24);
	for (unsigned unit = 0; unit < 2; ++unit) {
		static const uint8_t none[128];
		if (!memcmp(R->data[unit], none, sizeof(none))) {
			cardsBlank(R->data[unit], unit, second);
			R->changed = 1;
		}
		R->in[unit] = 1;
		R->locked[unit] = 0;
		R->whole[unit] = 0;
	}
}

static uint32_t cardsStatus(const struct CardRw* R, unsigned unit) {
	return (R->in[unit] ? 0 : 1) | (R->locked[unit] ? 0x40 : 0);
}

// A frame to the reader on port (1 or 2): its reply into reply, and how many words
static unsigned cardsFrame(struct DC* dc, unsigned port, const uint32_t* frame, unsigned words, uint32_t* reply) {
	struct CardRw* R = &dc->board.cards;
	unsigned unit = port - 1;
	uint32_t command = frame[0] & 0xFF, to = (frame[0] >> 8) & 0xFF, from = (frame[0] >> 16) & 0xFF;
	unsigned size = frame[0] >> 24;
	size = size < words ? size : words - 1;
	if (!(to & 0x20)) {
		return 0;  // (no sockets)
	}
	uint8_t in[1024];
	mapleUnpack(in, frame + 1, size * 4);
	uint32_t self = port << 6 | 0x20, code, length = 0;
	bool kept = false;  // the recipient and sender as they came
	switch (command) {
	case 0x82: {
		// in two parts, each with its own first word
		static const char id[] = "315-6149    COPYRIGHT SEGA ENTERPRISES CO,LTD.  1998    ";
		reply[0] = 0x83 | 0x20u << 16 | 7u << 24;
		maplePack(reply + 1, (const uint8_t*) id, 28);
		reply[8] = 0x83 | 0x20u << 16 | 5u << 24;
		maplePack(reply + 9, (const uint8_t*) id + 28, 28);
		return 16;
	}
	case 0x80: {
		if (size >= 1 && in[1] == 0xFF) {
			reply[0] = MAPLE_REPLY_OK | 0x20u << 16;
			return 1;
		}
		uint8_t sum = 0;
		for (unsigned i = 0; i < size * 4; ++i) {
			sum = (uint8_t) (sum + in[i]);
		}
		reply[0] = 0x81 | 0x20u << 16 | 1u << 24;
		reply[1] = (size ? frame[1] & 0xFFFFFF00 : 0) | sum;
		return 2;
	}
	case MAPLE_DEVICE_INFO:
	case MAPLE_ALL_INFO:
		length = mapleStatus(&cardsIdentity, command == MAPLE_ALL_INFO, reply + 1);
		code = command == MAPLE_DEVICE_INFO ? MAPLE_REPLY_DEVICE_INFO : MAPLE_REPLY_ALL_INFO;
		break;
	case MAPLE_RESET:
	case MAPLE_SHUTDOWN:
		code = MAPLE_REPLY_OK;
		break;
	case MAPLE_GET_CONDITION:
		reply[1] = mapleFunctions(&cardsIdentity);
		length = 1;
		code = MAPLE_REPLY_DATA;
		break;
	case 0xD0:
		R->whole[unit] = 0;
		/* fall through */
	case 0x90:
	case 0x91:
	case 0xA0:
	case 0xC1:
	case 0xD4:
		R->whole[unit] |= command == 0xD4;
		reply[1] = cardsStatus(R, unit);
		length = 1;
		code = CARDS_ANSWER;
		kept = true;
		break;
	case 0xA1: {
		unsigned bytes = R->whole[unit] ? 128 : 8;
		reply[1] = cardsStatus(R, unit);
		maplePack(reply + 2, R->data[unit], bytes);
		length = 1 + bytes / 4;
		code = CARDS_ANSWER;
		kept = true;
		break;
	}
	case 0xB1: {
		unsigned at = 4u * (size >= 1 ? in[0] : 0), count = 4u * (size >= 1 ? in[1] : 0);
		count = count < size * 4 - 4 ? count : size * 4 - 4;
		count = at + count <= 128 ? count : at < 128 ? 128 - at : 0;
		memcpy(R->data[unit] + at, in + 4, count);
		R->changed = 1;
		reply[1] = cardsStatus(R, unit);
		length = 1;
		code = CARDS_ANSWER;
		kept = true;
		break;
	}
	case 0xD1: {
		uint8_t which = size ? in[0] : 3;
		unsigned counter = which == 0x0C ? 1 : which == 0x30 ? 2 : which == 0xC0 ? 3 : 0;
		--R->data[unit][19 - counter];
		R->changed = 1;
		reply[1] = cardsStatus(R, unit);
		length = 1;
		code = CARDS_ANSWER;
		kept = true;
		break;
	}
	case 0xD9:
	case 0xDA:
		R->locked[unit] = command == 0xD9;
		R->in[unit] &= command == 0xD9;
		reply[1] = cardsStatus(R, unit);
		length = 1;
		code = CARDS_ANSWER;
		kept = true;
		break;
	default:
		code = MAPLE_REPLY_BAD_COMMAND;
		break;
	}
	reply[0] = code | (kept ? to << 8 | from << 16 : from << 8 | self << 16) | length << 24;
	return 1 + length;
}
