// The magnetic card reader/writers on the CPU's serial port (board.h's struct KartCards): the kart
// cabinet's, then the driving cabinets'. Included by dc.c after hopper.inc.
//
// The game sends a command as STX (H'02), its two letters, a parameter letter for some, the data for one,
// ETX (H'03) and the exclusive or of every byte after STX. The reader acknowledges it at once (ACK, H'06)
// and answers when it has done it in the same form: STX, "OK" or for the status six '0'/'1' characters,
// the card's track after "OK" for a read, ETX and the exclusive or. Its commands, from Flycast's notes on
// the reader (a Sanwa CR-1231R):
//
//   IN start, CA cancel, CL clean, RT5 (unknown)  OK
//   OT0 eject                                     OK, the card out
//   HI a new card from the dispenser              OK, a blank card in
//   RL read                                       OK and the track (69 bytes), once a card is in
//   WL write (the track follows)                  OK
//   SS status                                     the card sensors (5) and the dispenser full (1)
//
// A read with no card in waits for one: the player's card goes in then if the frontend has it
// (dcSetKartCards()); without one, the game goes on waiting or offers a new card.

enum { KART_STX = 0x02, KART_ETX = 0x03, KART_ACK = 0x06 };

// Bytes to the CPU, after what's already on the line
static void kartSend(struct DC* dc, const uint8_t* bytes, unsigned n) {
	struct BoardSerial* Q = &dc->board.serial;
	if (Q->count + n > BOARD_SERIAL_QUEUE) {
		return;
	}
	if (!Q->count) {
		Q->at = dc->cpu.cycles + 2 * dcSerialByte(dc);
	}
	for (unsigned i = 0; i < n; ++i) {
		Q->queue[(Q->head + Q->count++) % BOARD_SERIAL_QUEUE] = bytes[i];
	}
}

// The answer to a command: STX, what it carries, ETX and the exclusive or of those after STX
static void kartReply(struct DC* dc, const uint8_t* body, unsigned n) {
	uint8_t out[KART_TRACK + 8];
	unsigned at = 0;
	uint8_t sum = 0;
	out[at++] = KART_STX;
	for (unsigned i = 0; i < n; ++i) {
		out[at++] = body[i];
		sum ^= body[i];
	}
	out[at++] = KART_ETX;
	out[at++] = (uint8_t) (sum ^ KART_ETX);
	kartSend(dc, out, at);
}

static void kartOk(struct DC* dc, bool track) {
	struct KartCards* K = &dc->board.kart;
	uint8_t body[2 + KART_TRACK] = { 'O', 'K' };
	if (track) {
		memcpy(body + 2, K->data, KART_TRACK);
	}
	kartReply(dc, body, track ? 2 + KART_TRACK : 2);
}

static void kartCommand(struct DC* dc) {
	struct KartCards* K = &dc->board.kart;
	const uint8_t* m = K->in;
	unsigned n = K->length;
	uint8_t sum = 0;
	for (unsigned i = 1; i + 1 < n; ++i) {
		sum ^= m[i];
	}
	if (m[n - 2] != KART_ETX || sum != m[n - 1]) {
		return;
	}
	static const uint8_t ack = KART_ACK;
	uint16_t command = (uint16_t) (m[1] << 8 | m[2]);
	switch (command) {
	case 'I' << 8 | 'N':
	case 'C' << 8 | 'A':
	case 'C' << 8 | 'L':
	case 'R' << 8 | 'T':
		kartSend(dc, &ack, 1);
		kartOk(dc, false);
		break;
	case 'O' << 8 | 'T':
		K->inserted = 0;
		kartSend(dc, &ack, 1);
		kartOk(dc, false);
		break;
	case 'H' << 8 | 'I':
		K->inserted = 1;
		memset(K->data, 0, KART_TRACK);
		kartSend(dc, &ack, 1);
		kartOk(dc, false);
		break;
	case 'R' << 8 | 'L':
		kartSend(dc, &ack, 1);
		if (!K->inserted && K->saved) {
			K->inserted = 1;  // (the player's card put in)
		}
		if (K->inserted) {
			kartOk(dc, true);
		}
		break;
	case 'W' << 8 | 'L':
		memcpy(K->data, m + 3, KART_TRACK);
		K->saved = K->changed = 1;
		kartSend(dc, &ack, 1);
		kartOk(dc, false);
		break;
	case 'S' << 8 | 'S': {
		uint8_t in = K->inserted ? '1' : '0';
		const uint8_t body[6] = { '0', '0', '0', in, in, '1' };
		kartSend(dc, &ack, 1);
		kartReply(dc, body, 6);
		break;
	}
	default:
		break;
	}
}

// A byte the CPU's serial port sends: a command builds up from its STX, as long as its letters say
static void kartByte(struct DC* dc, uint8_t byte) {
	struct KartCards* K = &dc->board.kart;
	if (!K->length && byte != KART_STX) {
		return;
	}
	K->in[K->length++] = byte;
	unsigned n = K->length;
	unsigned whole = 5;
	if (n >= 3) {
		if (K->in[1] == 'W' && K->in[2] == 'L') {
			whole = 5 + KART_TRACK;
		} else if (K->in[2] == 'T') {
			whole = 6;  // (OT0, RT5: a parameter letter)
		}
	}
	if (n >= 3 && n == whole) {
		kartCommand(dc);
		K->length = 0;
	} else if (n >= sizeof(K->in)) {
		K->length = 0;
	}
}

// ---- The driving cabinets' card reader/writer/dispenser (Sanwa's CRP-1231BR), from Flycast's notes
//
// The game sends STX, a length (of what follows up to and with ETX), the command and three bytes, any
// data, ETX and the exclusive or of the bytes from the length to ETX; the reader acknowledges it (ACK).
// When the game then sends ENQ (H'05) the reader answers in the same form: the command, three status
// bytes and any data. The status: the shutter (H'40 closed, H'80 open), the card stocker full (H'20)
// and the card sensors (H'18 a card inside); an error character ('0' none); the command's state ('0'
// done, '4' no card). The commands:
//
//   10 start, 20 status, 40 cancel, A0 clean, 78 7A 7C print settings, font, print   the status
//   D0 the shutter (its fourth byte '1' open)
//   B0 a new card from the stocker, in and blank
//   33 read (fourth byte the mode, '2' takes the card in without reading; sixth the tracks)
//   53 write (sixth byte the tracks, the data after it)
//   80 eject
//
// The tracks: '0' '1' '2' one of three, '3' the first two, '4' the first and third, '5' the last two,
// '6' all three.

enum { SANWA_ENQ = 0x05 };

// Where a track number puts the tracks: the first track and how many follow it, the first and third
// (the second's place skipped) for '4'
static bool sanwaTracks(uint8_t t, unsigned* first, unsigned* count) {
	static const uint8_t firsts[7] = { 0, 1, 2, 0, 0, 1, 0 }, counts[7] = { 1, 1, 1, 2, 2, 2, 3 };
	if (t < '0' || t > '6') {
		return false;
	}
	*first = firsts[t - '0'];
	*count = counts[t - '0'];
	return true;
}

static void sanwaAnswer(struct DC* dc) {
	struct KartCards* K = &dc->board.kart;
	if (!K->waiting) {
		return;
	}
	const uint8_t* c = K->command;
	uint8_t state = '0';
	unsigned first = 0, count = 0;
	bool data = false;
	switch (c[0]) {
	case 0xD0: K->open = c[4] == '1'; break;
	case 0xB0:
		K->inserted = 1;
		K->open = 0;
		memset(K->data, 0, sizeof(K->data));
		break;
	case 0x53:
		if (K->waiting >= 7 && sanwaTracks(c[6], &first, &count)) {
			unsigned have = K->waiting - 7 - 1;  // (the data, without ETX)
			for (unsigned i = 0; i < count; ++i) {
				unsigned track = first + i + (c[6] == '4' && i ? 1 : 0);
				if (have >= (i + 1) * KART_TRACK) {
					memcpy(K->data + track * KART_TRACK, c + 7 + i * KART_TRACK, KART_TRACK);
				}
			}
			K->saved = K->changed = 1;
		}
		break;
	case 0x33:
		if (!K->inserted || K->open) {
			state = K->inserted ? '0' : '4';
		} else if (c[4] != '2') {
			data = sanwaTracks(c[6], &first, &count);
		}
		break;
	case 0x80: K->inserted = 0; break;
	default: break;
	}
	uint8_t out[16 + 3 * KART_TRACK];
	unsigned at = 0;
	out[at++] = KART_STX;
	out[at++] = 0;  // (the length, below)
	out[at++] = c[0];
	out[at++] = (uint8_t) ((K->open ? 0x80 : 0x40) | 0x20 | (K->inserted ? 0x18 : 0));
	out[at++] = '0';
	out[at++] = state;
	for (unsigned i = 0; data && i < count; ++i) {
		unsigned track = first + i + (c[6] == '4' && i ? 1 : 0);
		memcpy(out + at, K->data + track * KART_TRACK, KART_TRACK);
		at += KART_TRACK;
	}
	out[at++] = KART_ETX;
	out[1] = (uint8_t) (at - 1);
	uint8_t sum = 0;
	for (unsigned i = 1; i < at; ++i) {
		sum ^= out[i];
	}
	out[at++] = sum;
	kartSend(dc, out, at);
	K->waiting = 0;
}

// A byte the CPU's serial port sends: ENQ for the answer, or a command building up from its STX
static void sanwaByte(struct DC* dc, uint8_t byte) {
	struct KartCards* K = &dc->board.kart;
	if (!K->length && byte == SANWA_ENQ) {
		sanwaAnswer(dc);
		return;
	}
	if (!K->length && byte != KART_STX) {
		return;
	}
	K->in[K->length++] = byte;
	unsigned n = K->length;
	if (n >= 3 && n >= K->in[1] + 2u) {
		uint8_t sum = 0;
		for (unsigned i = 1; i + 1 < n; ++i) {
			sum ^= K->in[i];
		}
		if (sum == K->in[n - 1] && n >= 4) {
			static const uint8_t ack = KART_ACK;
			kartSend(dc, &ack, 1);
			K->waiting = (uint16_t) (n - 3);  // the command to ETX
			memcpy(K->command, K->in + 2, K->waiting);
		}
		K->length = 0;
	} else if (n >= sizeof(K->in)) {
		K->length = 0;
	}
}
