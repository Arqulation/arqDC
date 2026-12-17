// NAOMI's GD-ROM board: its DIMM board's link to the main board (MAME's and Flycast's notes)
//
// The DIMM board has its own SH4 and firmware; the main board talks to it through four 16-bit
// communication registers at H'005F703C-H'005F7048 and an interrupt register at H'005F704C. A command
// word holds a flag (bit 15: a command waiting), the command (bits 14-9: its group in 14-13 and its
// number in 12-9) and the top 8 bits of a 24-bit offset; the next register holds the offset's low 16
// bits, the last two a 32-bit parameter. The main board writes 0 to the interrupt register's bit 0 to
// interrupt the DIMM board; the DIMM board interrupts the main board on Holly's external interrupt 3,
// which the main board clears by writing its bit 8.
//
// Here the board answers its startup command (group 0, command 15) by writing its configuration where
// the BIOS reads it in main RAM, and asks the main board to read its test-request word now and then, as
// its firmware does; any other command from the main board fails. The games read the firmware's version
// there, and some ask for a recent one.

enum {
	DIMM_INFO = 0x01FC00,  // where in main RAM the board puts what it tells the BIOS
	DIMM_STATUS = 0x111,
	DIMM_PEEK32 = 6, DIMM_SET_BASE = 3, DIMM_STARTUP = 15,
	DIMM_LOOK_FRAMES = 60,  // how often the board looks at the test request (about a second)
};

static void dimmPut(struct DC* dc, uint32_t at, uint32_t v) {
	for (unsigned i = 0; i < 4; ++i) {
		dc->ram[(DIMM_INFO + at + i) & dc->ramMask] = (uint8_t) (v >> (8 * i));
	}
}

static uint32_t dimmGet(const struct DC* dc, uint32_t at) {
	uint32_t v = 0;
	for (unsigned i = 0; i < 4; ++i) {
		v |= (uint32_t) dc->ram[(DIMM_INFO + at + i) & dc->ramMask] << (8 * i);
	}
	return v;
}

static void dimmSend(struct DC* dc, uint16_t command, uint16_t offset, uint32_t parameter) {
	struct Dimm* D = &dc->board.dimm;
	D->command = command;
	D->offset = offset;
	D->parameterLow = (uint16_t) parameter;
	D->parameterHigh = (uint16_t) (parameter >> 16);
	hollyExternal(&dc->holly, HOLLY_INT_EXTERNAL, true);
}

static bool dimmWaiting(const struct DC* dc) {
	return (HOLLY_SB(&dc->holly, SB_ISTEXT) >> (HOLLY_INT_EXTERNAL & 31)) & 1;
}

// The startup command: the memory fitted (bits 16-17 the first DIMM's size, 1-3 for 128-512 MB; bit 29
// set, bit 30 a GD-ROM drive connected; the low bits the memory's size in MB), the firmware's version
// (the last, 3.17, which the later games ask for and the earlier run on, with the words it adds), and the
// board's serial number (the cartridge's X76F100's); then it tells the main board where its RAM starts
// for it
static void dimmStartup(struct DC* dc) {
	unsigned code = dc->cart.size > (256u << 20) ? 3 : dc->cart.size > (128u << 20) ? 2 : 1;
	dimmPut(dc, 0x04, (uint32_t) code << 16 | 0x60000000 | (64u << code));
	dimmPut(dc, 0x0C, 0x03170264);
	static const uint32_t added[8] = { 0, 1, 0, 0, 0x00078000, 0x003E000A, 0x0018077F, 0x00010014 };
	for (unsigned i = 0; i < 8; ++i) {
		dimmPut(dc, 0x10 + 4 * i, added[i]);
	}
	for (unsigned i = 0; i < 4; ++i) {
		const uint8_t* s = dc->board.x76.data + X76_DATA + 32 + 4 * i;
		dimmPut(dc, 0x40 + 4 * i, (uint32_t) s[0] | s[1] << 8 | s[2] << 16 | (uint32_t) s[3] << 24);
	}
	dc->board.dimm.started = 1;
	dc->board.dimm.frames = DIMM_LOOK_FRAMES;
	dimmSend(dc, 0x8000 | DIMM_SET_BASE << 9, 0, 0x0C000000);
}

static void dimmCommand(struct DC* dc) {
	struct Dimm* D = &dc->board.dimm;
	unsigned group = (D->command >> 13) & 3, number = (D->command >> 9) & 15;
	if (group == 0 && number == DIMM_STARTUP) {
		dimmStartup(dc);
	} else if (group != 0) {
		// (the network's and others: failed)
		dimmSend(dc, (uint16_t) (((D->command & 0x7E00) + 0x400) | 0xFF), 0, 0xFFFFFFFF);
	}
	// (group 0's others are the main board's answers to the board's own commands)
}

// Now and then, the board reads the main board's test-request word: a request for the DIMM test (bit 0)
// gets its report and the old firmware's version, any other request the new firmware's (3.17)
static void dimmFrame(struct DC* dc) {
	struct Dimm* D = &dc->board.dimm;
	if (!D->started || --D->frames) {
		return;
	}
	D->frames = DIMM_LOOK_FRAMES;
	if (dimmWaiting(dc)) {
		return;
	}
	uint32_t at = 0x0C000000 + DIMM_INFO + 0x08;
	dimmSend(dc, (uint16_t) (0x8000 | DIMM_PEEK32 << 9 | ((at >> 16) & 0x1FF)), (uint16_t) at, 0);
	uint32_t request = dimmGet(dc, 0x08);
	if (request & 1) {
		static const char report[4][17] = { "CHECKING DIMM BD", "DIMM0 - GOOD", "DIMM1 - GOOD", "--- COMPLETED---" };
		dimmPut(dc, 0x08, request & ~1u);
		for (unsigned i = 0; i < 4; ++i) {
			for (unsigned j = 0; j < 16; ++j) {
				dc->ram[(DIMM_INFO + 0x100 + 16 * i + j) & dc->ramMask] = (uint8_t) report[i][j];
			}
		}
		dimmPut(dc, 0x0C, 0x0102A264);
	} else if (request) {
		dimmPut(dc, 0x08, 0);
		dimmPut(dc, 0x0C, 0x03170100);
	}
}

static uint32_t dimmRead(struct DC* dc, uint32_t offset) {
	const struct Dimm* D = &dc->board.dimm;
	switch (offset) {
	case 0x3C: return D->command;
	case 0x40: return D->offset;
	case 0x44: return D->parameterLow;
	case 0x48: return D->parameterHigh;
	case 0x4C: return DIMM_STATUS & ~(dimmWaiting(dc) ? 0x100u : 0);
	}
	return 0xFFFF;
}

static void dimmWrite(struct DC* dc, uint32_t offset, uint32_t v) {
	struct Dimm* D = &dc->board.dimm;
	switch (offset) {
	case 0x3C: D->command = (uint16_t) v; break;
	case 0x40: D->offset = (uint16_t) v; break;
	case 0x44: D->parameterLow = (uint16_t) v; break;
	case 0x48: D->parameterHigh = (uint16_t) v; break;
	case 0x4C:
		if (v & 0x100) {
			hollyExternal(&dc->holly, HOLLY_INT_EXTERNAL, false);
		}
		if (!(v & 1)) {
			dimmCommand(dc);
		}
		break;
	}
}
