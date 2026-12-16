// A NAOMI medal cabinet's hopper board (board.h's struct Hopper), on the CPU's serial port. Included by
// dc.c after board.inc.
//
// The medal and prize games talk to the board that takes their coins and pays them out in messages:
// 'H', the command, the message's length in bytes (16 bits, low first, all of it counted), what it
// carries, and the 8-bit sum of all the bytes before. The board answers in the same form. There are two
// boards, each with commands of its own: the SWP board (H'20-H'32) and Sega's 837-14438 (H'40-H'4B). The
// board is the one whose power-on command (H'20, or H'40/H'41) comes first in a well-formed message (its
// sum right), and it answers from then on: a game without one never sends such a message. What each
// command carries and its answer are from Flycast's notes on the protocol; the answers' values are
// words, low byte first, the last word's top byte left off.
//
// The SWP board:
//
//   20 power on (its currency at byte 8)  10  the counts, settings and the board's error messages
//   21 status                             11
//   22 a game starts (its bets at 4)      12  the game's number and the credits left
//   23 a game ends (the win at 8)         13  the credits
//   24 the test menu                      14  the board's clock and the game's number
//   25 the counts cleared                 15
//   26 a bet (at 4)                       16  the bet
//   2A the settings (at 4, if 40 bytes)   1A  the settings
//   29, 2F, 31, 32                        no answer
//
// The 837-14438:
//
//   40 version                            20  1.1, 3
//   41 power on (its currency at byte 8)  21  the counts, settings, the currency's defaults and ranges
//   42 status                             22
//   43 a game starts (its bets at 4)      23  the game's number and the credits left
//   44 a game ends                        24  the credits
//   45 the test menu                      25
//   4B the settings (at 4, if 44 bytes)   2B  the settings
//   4A, 61, 62                            no answer
//
// Both boards send some on their own too: 01 when a coin goes in (100 more credits), 03 when they pay a
// win out.

enum {
	HOPPER_SWP = 1,
	HOPPER_14438 = 2,
	HOPPER_ERRORS = 35,
	HOPPER_FLOAT = 200,  // the 837-14438's most coins kept in the hopper
};

static void hopperDefaults(struct Hopper* P) {
	*P = (struct Hopper) { .currency = 0xFF, .twoWay = 1, .rate = 5, .discrimination = 1, .betButton = 1, .totalCredit = 100, .base = 100,
		.maxPay = 1999900, .maxCredit = 1999900, .size = 39900, .maxBet = 10000, .minBet = 100, .addBet = 100 };
}

// The settings a currency starts with: medals (0), pounds (1), dollars or euros (2, 3), tokens (4)
static void hopperCurrency(struct Hopper* P, uint8_t currency) {
	P->currency = currency;
	bool medals = currency == 0, pounds = currency == 1;
	if (currency > 4) {
		return;
	}
	P->rate = medals ? 5 : 0;
	P->twoWay = medals;
	P->autoPayOut = pounds;
	P->discrimination = medals;
	P->base = medals || currency == 4 ? 100 : 5;
	P->betButton = !pounds;
	P->maxPay = pounds ? 4000 : 1999900;
	P->maxCredit = 1999900;
	P->size = pounds ? 1999900 : 39900;
	P->maxBet = pounds ? 100 : 10000;
	P->minBet = medals ? 1000 : 100;
	P->addBet = pounds ? 50 : 100;
	P->totalCredit = P->minBet;
}

// The 837-14438's settings for each currency (medals, pounds, dollars, euros, tokens, any cash): the two
// settings words (as hopperSettings() makes them), the most paid, the most credit, the hopper's size, the
// most bet, the least, and a bet's step; then the ranges its test menu offers, 23 words
static const uint32_t hopper14438Defaults[6][8] = {
	{ 0x05010000, 0x01640100, 1999900, 1999900, 39900, 10000, 1000, 100 },
	{ 0x100, 0x50000, 10000, 1999900, 39900, 100, 100, 50 },
	{ 0x100, 0x50000, 10000, 1999900, 39900, 100, 100, 100 },
	{ 0x100, 0x50000, 10000, 1999900, 39900, 100, 100, 100 },
	{ 0, 0x01640000, 1999900, 1999900, 39900, 10000, 100, 100 },
	{ 0x100, 0x50000, 10000, 1999900, 39900, 100, 100, 100 },
};
#define HOPPER_PAIR(a, b) ((uint32_t) (a) | (uint32_t) (b) << 16)
static const uint32_t hopper14438Ranges[5][23] = {
	// medals
	{ 100, 10000, HOPPER_PAIR(100, 499), HOPPER_PAIR(500, 499), HOPPER_PAIR(500, 49), 50, 200, 0, 0, 0,
	  HOPPER_PAIR(2000, 200), 100, 0, 100, 0, 0, 0, HOPPER_PAIR(100, 200), HOPPER_PAIR(300, 400),
	  HOPPER_PAIR(500, 1000), HOPPER_PAIR(2000, 2500), HOPPER_PAIR(5000, 10000), 0 },
	// pounds
	{ 50, 100, HOPPER_PAIR(50, 5), HOPPER_PAIR(5, 499), HOPPER_PAIR(500, 19), 20, 70, 0, 0, 0,
	  HOPPER_PAIR(70, 70), 0, 0, HOPPER_PAIR(5, 10), HOPPER_PAIR(20, 50), HOPPER_PAIR(50, 100), 200,
	  HOPPER_PAIR(5, 10), HOPPER_PAIR(20, 50), HOPPER_PAIR(100, 200), HOPPER_PAIR(500, 1000), 0, 0 },
	// dollars and any cash
	{ 50, 100, HOPPER_PAIR(50, 5), HOPPER_PAIR(5, 499), HOPPER_PAIR(500, 19), 20, 200, 0, 0, 0,
	  HOPPER_PAIR(200, 50), 10, 0, HOPPER_PAIR(5, 10), HOPPER_PAIR(20, 25), HOPPER_PAIR(50, 100),
	  HOPPER_PAIR(200, 100), HOPPER_PAIR(5, 10), HOPPER_PAIR(20, 25), HOPPER_PAIR(50, 100),
	  HOPPER_PAIR(200, 500), 1000, 0 },
	// euros
	{ 50, 100, HOPPER_PAIR(50, 5), HOPPER_PAIR(5, 499), HOPPER_PAIR(500, 19), 20, 200, 0, 0, 0,
	  HOPPER_PAIR(200, 50), 10, 0, HOPPER_PAIR(5, 10), HOPPER_PAIR(20, 50), HOPPER_PAIR(50, 100),
	  HOPPER_PAIR(200, 100), HOPPER_PAIR(5, 10), HOPPER_PAIR(20, 50), HOPPER_PAIR(100, 200),
	  HOPPER_PAIR(500, 1000), 0, 0 },
	// tokens
	{ 100, 10000, HOPPER_PAIR(100, 499), HOPPER_PAIR(500, 499), HOPPER_PAIR(500, 19), 20, 200, 0, 0, 0,
	  HOPPER_PAIR(200, 50), 10, 0, 100, 0, 0, 0, HOPPER_PAIR(100, 200), HOPPER_PAIR(300, 400),
	  HOPPER_PAIR(500, 1000), HOPPER_PAIR(2000, 2500), HOPPER_PAIR(5000, 10000), 0 },
};

static const uint32_t* hopper14438Default(uint8_t currency) {
	return hopper14438Defaults[currency < 6 ? currency : 0];
}

static void hopper14438Currency(struct Hopper* P, uint8_t currency) {
	const uint32_t* d = hopper14438Default(currency);
	P->currency = currency;
	P->freePlay = d[0] & 1;
	P->autoPayOut = d[0] >> 8 & 1;
	P->twoWay = d[0] >> 16 & 1;
	P->rate = (uint8_t) (d[0] >> 24);
	P->autoExchange = d[1] & 1;
	P->discrimination = d[1] >> 8 & 1;
	P->base = d[1] >> 16 & 0xFF;
	P->betButton = d[1] >> 24 & 1;
	P->maxPay = d[2];
	P->maxCredit = d[3];
	P->size = d[4];
	P->maxBet = d[5];
	P->minBet = d[6];
	P->addBet = d[7];
	P->totalCredit = P->minBet;
}

// A message to the CPU: command, then count words of what it carries (all but the last's top byte)
static void hopperSend(struct DC* dc, uint8_t command, const uint32_t* words, unsigned count) {
	struct BoardSerial* Q = &dc->board.serial;
	unsigned length = 4 * count - 1 + 5;
	if (Q->count + length > BOARD_SERIAL_QUEUE) {
		return;
	}
	if (!Q->count) {
		// (the board answers once the last byte has crossed the line, its first byte crossing then)
		Q->at = dc->cpu.cycles + 2 * dcSerialByte(dc);
	}
	uint8_t sum = 0;
	for (unsigned i = 0; i < length; ++i) {
		uint8_t b;
		if (i == 0) {
			b = 'H';
		} else if (i == 1) {
			b = command;
		} else if (i == 2 || i == 3) {
			b = (uint8_t) (length >> (8 * (i - 2)));
		} else if (i == length - 1) {
			b = sum;
		} else {
			b = (uint8_t) (words[(i - 4) / 4] >> (8 * ((i - 4) % 4)));
		}
		sum = (uint8_t) (sum + b);
		Q->queue[(Q->head + Q->count++) % BOARD_SERIAL_QUEUE] = b;
	}
}

static uint32_t hopperWord(const struct Hopper* P, unsigned at) {
	return at + 4 <= P->length ? (uint32_t) P->message[at] | (uint32_t) P->message[at + 1] << 8 | (uint32_t) P->message[at + 2] << 16 | (uint32_t) P->message[at + 3] << 24 : 0;
}

static uint32_t hopperSettings(const struct Hopper* P, unsigned which) {
	return which ? P->autoExchange | P->discrimination << 8 | P->base << 16 | (uint32_t) P->betButton << 24
	             : P->freePlay | P->autoPayOut << 8 | P->twoWay << 16 | (uint32_t) P->rate << 24;
}

// The board's clock as the test menu shows it: a fixed time, for repeatable runs
#define HOPPER_DATE (2026u | 12u << 16 | 1u << 24)
#define HOPPER_TIME (0u | 0u << 8 | 12u << 16 | 2u << 24)

static void hopperCredits(const struct Hopper* P, uint32_t* w) {
	w[0] = P->credit[0];
	w[1] = P->credit[1];
	w[2] = P->totalCredit;
	w[3] = P->premium;
}

static void hopperWin(struct DC* dc, uint32_t value) {
	struct Hopper* P = &dc->board.hopper;
	if (!value) {
		return;
	}
	P->won += value;
	if (!P->autoPayOut) {
		P->credit[0] += value;
		return;
	}
	P->paid += value;
	uint32_t w[10] = { 0 };
	unsigned at = P->kind == HOPPER_14438;  // (that board's answers have a status word more)
	hopperCredits(P, w + 2 + at);
	w[6 + at] = P->won;
	w[7 + at] = P->paid;
	hopperSend(dc, 0x03, w, 9 + at);
}

// A bet: on credit 0 (the rest from credit 1), on credit 1 (the rest from credit 0), and premium (the
// three words at 4)
static void hopperBet(struct Hopper* P) {
	for (unsigned i = 0; i < 2; ++i) {
		uint32_t bet = hopperWord(P, 4 + 4 * i), *first = &P->credit[i], *other = &P->credit[1 - i];
		if (*first >= bet) {
			*first -= bet;
		} else {
			uint32_t rest = bet - *first;
			*first = 0;
			*other = *other > rest ? *other - rest : 0;
		}
	}
	uint32_t premium = hopperWord(P, 12);
	P->premium = P->premium > premium ? P->premium - premium : 0;
}

static void hopper14438Message(struct DC* dc) {
	struct Hopper* P = &dc->board.hopper;
	uint32_t w[0x1EA] = { 0 };
	switch (P->message[1]) {
	case 0x40:
		w[0] = 0x00010001;
		w[1] = 3;
		hopperSend(dc, 0x20, w, 4);
		break;
	case 0x41: {
		uint8_t currency = P->length > 8 ? P->message[8] : 0;
		if (currency != P->currency) {
			hopper14438Currency(P, currency);
		}
		w[0] = P->gameNumber;
		w[4] = hopperSettings(P, 0);
		w[5] = hopperSettings(P, 1);
		w[7] = P->maxPay;
		w[8] = P->maxCredit;
		w[9] = P->size;
		w[10] = P->maxBet;
		w[11] = P->minBet;
		w[12] = P->addBet;
		w[13] = P->currency;
		hopperCredits(P, w + 14);
		w[0x2D] = P->won;
		w[0x32] = P->paid;
		w[0x33] = HOPPER_FLOAT;
		w[0x37] = 0x80;  // the data port's protocol on for good
		const uint32_t* d = hopper14438Default(P->currency);
		w[0x1C0] = d[0];
		w[0x1C1] = d[1];
		memcpy(w + 0x1C3, d + 2, 6 * sizeof(uint32_t));
		memcpy(w + 0x1C9, hopper14438Ranges[P->currency == 5 ? 2 : P->currency < 5 ? P->currency : 2], 23 * sizeof(uint32_t));
		w[0x1E9] = 1;  // ready
		hopperSend(dc, 0x21, w, 0x1EA);
		P->started = 1;
		break;
	}
	case 0x42:
		hopperSend(dc, 0x22, w, 4);
		break;
	case 0x43:
		hopperBet(P);
		P->won = P->paid = 0;
		w[0] = ++P->gameNumber;
		hopperCredits(P, w + 4);
		hopperSend(dc, 0x23, w, 0x1F);
		break;
	case 0x44:
		w[0] = P->gameNumber;
		hopperCredits(P, w + 1);
		w[27] = 2;
		hopperSend(dc, 0x24, w, 0x1E);
		break;
	case 0x45:
		hopperSend(dc, 0x25, w, 0x3C);
		break;
	case 0x4B:
		if (P->length == 0x2C) {
			P->freePlay = P->message[4] & 1;
			P->autoPayOut = P->message[5] & 1;
			P->twoWay = P->message[6] & 1;
			P->rate = P->message[7];
			P->autoExchange = P->message[8] & 1;
			P->discrimination = P->message[9] & 1;
			P->base = P->message[10];
			P->betButton = P->message[11] & 1;
			P->maxPay = hopperWord(P, 16);
			P->maxCredit = hopperWord(P, 20);
			P->size = hopperWord(P, 24);
			P->maxBet = hopperWord(P, 28);
			P->minBet = hopperWord(P, 32);
			P->addBet = hopperWord(P, 36);
		}
		w[0] = hopperSettings(P, 0);
		w[1] = hopperSettings(P, 1);
		w[3] = P->maxPay;
		w[4] = P->maxCredit;
		w[5] = P->size;
		w[6] = P->maxBet;
		w[7] = P->minBet;
		w[8] = P->addBet;
		w[9] = P->currency;
		hopperSend(dc, 0x2B, w, 0xA);
		break;
	default:
		break;  // (4A the switches, 61 and 62 acknowledgements)
	}
}

static void hopperMessage(struct DC* dc) {
	struct Hopper* P = &dc->board.hopper;
	uint32_t w[0x13A] = { 0 };
	switch (P->message[1]) {
	case 0x20: {
		static const char errors[HOPPER_ERRORS][32] = {
			"UNKNOWN ERROR", "ROM IS BAD", "LOW BATTERY", "ROM HAS CHANGED", "RAM DATA IS BAD", "I/O ERROR",
			"UNKNOWN ERROR", "UNKNOWN ERROR", "UNKNOWN ERROR", "COIN IN JAM(HOPPER)", "COIN IN JAM(GAME)",
			"HOPPER OVER PAID", "HOPPER RUNAWAY", "HOPPER EMPTY/JAM", "UNKNOWN ERROR", "UNKNOWN ERROR",
			"UNKNOWN ERROR", "COM. TIME OUT", "UNKNOWN ERROR", "UNKNOWN ERROR", "UNKNOWN ERROR", "UNKNOWN ERROR",
			"UNKNOWN ERROR", "UNKNOWN ERROR", "UNKNOWN ERROR", "I/O BOARD IS BAD", "UNKNOWN ERROR",
			"UNKNOWN ERROR", "UNKNOWN ERROR", "UNKNOWN ERROR", "UNKNOWN ERROR", "UNKNOWN ERROR",
			"ATP NONE\0\0\0\0\0\0\0\0MAX. PAY", "HOPPER SIZE\0\0\0\0\0MAX. CREDIT",
			"\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0DOOR IS OPEN",
		};
		uint8_t currency = P->length > 8 ? P->message[8] : 0;
		if (currency != P->currency) {
			hopperCurrency(P, currency);
		}
		w[0] = P->gameNumber;
		w[3] = hopperSettings(P, 0);
		w[4] = hopperSettings(P, 1);
		w[5] = P->maxPay;
		w[6] = P->maxCredit;
		w[7] = P->size;
		w[8] = P->maxBet;
		w[9] = P->minBet;
		w[10] = P->addBet;
		w[11] = P->currency;
		hopperCredits(P, w + 12);
		w[16] = P->won;
		w[17] = P->paid;
		// the error messages, 32 bytes each, from byte H'84
		for (unsigned i = 0; i < HOPPER_ERRORS * 32; ++i) {
			unsigned at = 0x84 + i;
			w[at / 4] |= (uint32_t) (uint8_t) errors[i / 32][i % 32] << (8 * (at % 4));
		}
		w[0x139] = 1;  // ready
		hopperSend(dc, 0x10, w, 0x13A);
		P->started = 1;
		break;
	}
	case 0x21:
		hopperSend(dc, 0x11, w, 3);
		break;
	case 0x22: {
		hopperBet(P);
		P->won = P->paid = 0;
		w[0] = ++P->gameNumber;
		hopperCredits(P, w + 3);
		hopperSend(dc, 0x12, w, 0x17);
		break;
	}
	case 0x23:
		hopperWin(dc, hopperWord(P, 8));
		w[0] = P->gameNumber;
		hopperCredits(P, w + 1);
		hopperSend(dc, 0x13, w, 0x15);
		break;
	case 0x24:
		w[0x12] = HOPPER_DATE;
		w[0x13] = HOPPER_TIME;
		w[0x14] = P->gameNumber;
		hopperSend(dc, 0x14, w, 0x33);
		break;
	case 0x25:
		P->credit[0] = P->credit[1] = P->premium = P->paid = P->won = 0;
		hopperCredits(P, w);
		w[0x23] = HOPPER_DATE;
		w[0x24] = HOPPER_TIME;
		w[0x25] = P->gameNumber;
		hopperSend(dc, 0x15, w, 0x44);
		break;
	case 0x26:
		w[0] = hopperWord(P, 4);
		hopperSend(dc, 0x16, w, 2);
		break;
	case 0x2A:
		if (P->length == 0x28) {
			P->freePlay = P->message[4] & 1;
			P->autoPayOut = P->message[5] & 1;
			P->twoWay = P->message[6] & 1;
			P->rate = P->message[7];
			P->autoExchange = P->message[8] & 1;
			P->discrimination = P->message[9] & 1;
			P->base = P->message[10];
			P->betButton = P->message[11] & 1;
			P->maxPay = hopperWord(P, 12);
			P->maxCredit = hopperWord(P, 16);
			P->size = hopperWord(P, 20);
			P->maxBet = hopperWord(P, 24);
			P->minBet = hopperWord(P, 28);
			P->addBet = hopperWord(P, 32);
		}
		w[0] = hopperSettings(P, 0);
		w[1] = hopperSettings(P, 1);
		w[2] = P->maxPay;
		w[3] = P->maxCredit;
		w[4] = P->size;
		w[5] = P->maxBet;
		w[6] = P->minBet;
		w[7] = P->addBet;
		hopperSend(dc, 0x1A, w, 9);
		break;
	default:
		break;  // (29 the switches, 2F the lamps and the hopper's motor, 31 and 32 acknowledgements)
	}
}

// A byte the CPU's serial port sends: a message for the board builds up from its 'H'
static void hopperByte(struct DC* dc, uint8_t byte) {
	struct Hopper* P = &dc->board.hopper;
	if (dc->system == DC_SYSTEM_DREAMCAST || (!P->length && byte != 'H')) {
		return;
	}
	P->message[P->length++] = byte;
	if (P->length == 4) {
		P->expected = (uint16_t) (P->message[2] | P->message[3] << 8);
		if (P->expected < 5 || P->expected > sizeof(P->message)) {
			P->length = 0;
		}
	} else if (P->length > 4 && P->length == P->expected) {
		uint8_t sum = 0;
		for (unsigned i = 0; i + 1 < P->length; ++i) {
			sum = (uint8_t) (sum + P->message[i]);
		}
		uint8_t command = P->message[1];
		if (sum == P->message[P->length - 1]) {
			if (!P->kind) {
				P->kind = command == 0x20 ? HOPPER_SWP : command == 0x40 || command == 0x41 ? HOPPER_14438 : 0;
			}
			if (P->kind == HOPPER_SWP && command >= 0x20 && command <= 0x32) {
				hopperMessage(dc);
			} else if (P->kind == HOPPER_14438 && ((command >= 0x40 && command <= 0x4B) || command == 0x61 || command == 0x62)) {
				hopper14438Message(dc);
			}
		}
		P->length = 0;
	}
}

// Each frame: a coin in the cabinet's first slot goes to the board, once the game has powered it on.
// True when the board sent something.
static bool hopperFrame(struct DC* dc) {
	struct Hopper* P = &dc->board.hopper;
	if (dc->system == DC_SYSTEM_DREAMCAST || !P->started) {
		return false;
	}
	bool rising = (dc->arcadeIn.coins & ~P->coinsBefore) & 1;
	P->coinsBefore = dc->arcadeIn.coins;
	if (!rising) {
		return false;
	}
	P->credit[0] += 100;
	uint32_t w[8] = { 0 };
	unsigned at = P->kind == HOPPER_14438;
	hopperCredits(P, w + 2 + at);
	hopperSend(dc, 0x01, w, 7 + at);
	return true;
}
