// A NAOMI medal cabinet's hopper board (board.h's struct Hopper), on the CPU's serial port. Included by
// dc.c after board.inc.
//
// The medal and prize games talk to the board that takes their coins and pays them out in messages:
// 'H', the command, the message's length in bytes (16 bits, low first, all of it counted), what it
// carries, and the 8-bit sum of all the bytes before. The board answers in the same form. Here it's the
// SWP board (the commands H'20-H'32), which answers once a well-formed message (its sum right) for it
// comes: a game without one never sends such a message. What each command carries and its answer are
// from Flycast's notes on the protocol; the answers' values are words, low byte first, the last word's
// top byte left off.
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
// The board sends some on its own too: 01 when a coin goes in (100 more credits), 03 when it pays a
// win out.

enum {
	HOPPER_SWP = 1,
	HOPPER_ERRORS = 35,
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
	uint32_t w[9] = { 0 };
	hopperCredits(P, w + 2);
	w[6] = P->won;
	w[7] = P->paid;
	hopperSend(dc, 0x03, w, 9);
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
		// the bets: on credit 0 (the rest from credit 1), on credit 1 (the rest from credit 0), and premium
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
		if (sum == P->message[P->length - 1] && command >= 0x20 && command <= 0x32 && (P->kind || command == 0x20)) {
			P->kind = HOPPER_SWP;
			hopperMessage(dc);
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
	uint32_t w[7] = { 0 };
	hopperCredits(P, w + 2);
	hopperSend(dc, 0x01, w, 7);
	return true;
}
