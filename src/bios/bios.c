/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// arqDC's own boot ROM, used when there is no dc_boot.bin: it starts the disc and answers the services
// games call through the addresses in low RAM (H'8C0000B0 on). With no disc that starts it shows its menu (menu.c).
//
// Nothing of Sega's boot ROM is in it. Its code wasn't read either, but for one small routine that was
// taken for the disc's own (the loader of Windows CE programs); this ROM loads those in another way, from
// the table in the program's file. It was written from:
// - Sega's "GD-ROM Protocol SPI" specification (the drive's packets) and "System Architecture" manual
//   (Holly's registers, the video timings);
// - what KallistiOS documents of the services: their numbers, arguments and the font's layout;
// - what a console's boot ROM answered in arqDC when games called it: the values and the hand-over.
//
// It runs on arqDC. A real console needs its memory controller set up first, which this doesn't do.

#include "bios.h"

#define ROM __attribute__((section(".rom.text")))

// The drive's registers (the SPI's chapter 3), and its DMA (the manual's G1 bus)
#define GD_ALT 0xA05F7018
#define GD_DATA 0xA05F7080
#define GD_ERROR 0xA05F7084
#define GD_REASON 0xA05F7088
#define GD_COUNT_LOW 0xA05F7090
#define GD_COUNT_HIGH 0xA05F7094
#define GD_SELECT 0xA05F7098
#define GD_STATUS 0xA05F709C
enum { CHECK = 0x01, DRQ = 0x08, BSY = 0x80 };

#define SB_ISTNRM 0xA05F6900
#define SB_GDSTAR 0xA05F7404
#define SB_GDLEN 0xA05F7408
#define SB_GDDIR 0xA05F740C
#define SB_GDEN 0xA05F7414
#define SB_GDST 0xA05F7418
enum { GD_DMA_END = 1 << 14 };

#define FLASH 0xA0200000
#define SYSTEM_ID ((u8*) 0x8C000068)

void* memcpy(void* to, const void* from, u32 n) {
	u8* t = to;
	const u8* f = from;
	while (n--) {
		*t++ = *f++;
	}
	return to;
}

void* memset(void* to, int v, u32 n) {
	u8* t = to;
	while (n--) {
		*t++ = (u8) v;
	}
	return to;
}

// ---- The flash (vector B8). Its partitions: where each starts, and the last one's end

static const u32 partition[6] = { 0x1A000, 0x18000, 0x1C000, 0x10000, 0x00000 };
static const u32 partitionSize[5] = { 0x2000, 0x2000, 0x4000, 0x8000, 0x10000 };

static void flashCommand(u8 v) {
	R8(FLASH + 0x5555) = 0xAA;
	R8(FLASH + 0x2AAA) = 0x55;
	R8(FLASH + 0x5555) = v;
}

int flashrom(u32 a, u32 b, u32 n, u32 function) {
	switch (function) {
	case 0:  // where partition a is: its start and size, into b
		if (a > 4) {
			return -1;
		}
		((u32*) b)[0] = partition[a];
		((u32*) b)[1] = partitionSize[a];
		return 0;
	case 1:  // n bytes from a into b
		if (a + n > 0x20000 || n > 0x20000) {
			return -1;
		}
		for (u32 i = 0; i < n; ++i) {
			((u8*) b)[i] = R8(FLASH + a + i);
		}
		return 0;
	case 2:  // n bytes from b to a: bits only go from 1 to 0
		if (a + n > 0x20000 || n > 0x20000) {
			return -1;
		}
		for (u32 i = 0; i < n; ++i) {
			u8 v = ((const u8*) b)[i];
			flashCommand(0xA0);
			R8(FLASH + a + i) = v;
			while (R8(FLASH + a + i) != v) {
				// done, or a bit that was 0 already and can't be 1
				if (R8(FLASH + a + i) == R8(FLASH + a + i)) {
					break;
				}
			}
			if (R8(FLASH + a + i) != v) {
				return -1;
			}
		}
		return (int) n;
	case 3:  // the partition that starts at a, erased
		for (int i = 0; i < 5; ++i) {
			if (partition[i] == a) {
				flashCommand(0x80);
				R8(FLASH + 0x5555) = 0xAA;
				R8(FLASH + 0x2AAA) = 0x55;
				R8(FLASH + a) = 0x30;
				while (R8(FLASH + a) != 0xFF) {
				}
				return 0;
			}
		}
		return -1;
	}
	return -1;
}

// ---- The console (vector B0): its number, and its region as the flash keeps it, in low RAM

u32 sysinfo(u32 a, u32 b, u32 c, u32 function) {
	(void) a;
	(void) b;
	(void) c;
	switch (function) {
	case 0:
		flashrom(0x1A056, (u32) SYSTEM_ID, 8, 1);
		flashrom(0x1A000, (u32) SYSTEM_ID + 8, 5, 1);
		SYSTEM_ID[13] = SYSTEM_ID[14] = SYSTEM_ID[15] = 0;
		return 0;
	case 3:
		return (u32) SYSTEM_ID;
	}
	return (u32) -1;  // 2: a VMU icon, which this ROM hasn't
}

// ---- The font (vector B4): where it is in the ROM. Reading the ROM needs no turns taken with the
// drive here, so the lock is always free

u32 romfont(u32 function) {
	return function == 0 ? 0xA0100020 : 0;
}

// ---- The drive (vector BC): one request at a time, moved on a little by each call of function 2

// What a request answers (function 1)
enum { FAILED = -1, NONE = 0, WORKING = 1, COMPLETE = 2, STREAMING = 3, BUSY = 4 };
enum { PIO_IN, PIO_OUT, DMA_IN, STREAM_DMA, STREAM_PIO };

static struct {
	u32 id, active, command, args[4];
	volatile u32 busy;  // function 2 is running
	int state;
	u32 result[4];
	int step;       // where the request's own routine is
	int sessions;
	u8 select;      // CD_READ's byte 1
	// the packet under way: its step, bytes, and where its data goes
	int packetStep, mode;
	u8 packet[12];
	u8* data;
	u32 left, moved;
	u8 sense[10];
	u8 buffer[12];
	// a stream's part asked for by function 6 or 12, and what is left of the stream
	u32 part, partLeft, streamLeft, blockLeft;
	u32 callback, callbackArg, callBack;  // callBack: a part has come, so the callback is due
	u8 tocKept[2];  // whether each area's table is kept below
} g;

// The table of contents of each area (0 a CD's or the low one, 1 a GD-ROM's high one), kept as a disc is
// found: command 19 answers from here, and Windows CE doesn't go on if it takes time
static u32 toc[2][102];

static void packetStart(int mode, void* data, u32 length, const u8* p) {
	memcpy(g.packet, p, 12);
	g.mode = mode;
	g.data = data;
	g.left = length;
	g.moved = 0;
	g.packetStep = 1;
}

static void dmaStart(u32 to, u32 length) {
	R32(SB_GDSTAR) = to & 0x1FFFFFE0;
	R32(SB_GDLEN) = length;
	R32(SB_GDDIR) = 1;
	R32(SB_GDEN) = 1;
	R32(SB_GDST) = 1;
}

// A stream's part by DMA has come: what is left of the stream
static void partEnd(void) {
	if (g.mode == STREAM_DMA && g.partLeft && !R32(SB_GDST)) {
		g.moved += g.partLeft;
		g.streamLeft -= g.partLeft < g.streamLeft ? g.partLeft : g.streamLeft;
		g.partLeft = 0;
	}
}

// Moves the packet on as far as the drive lets it: 0 while it isn't done, 1 done, -1 failed
static int packetRun(void) {
	for (;;) {
		u8 s = R8(GD_ALT);
		switch (g.packetStep) {
		case 1:
			if (s & (BSY | DRQ)) {
				return 0;
			}
			R8(GD_SELECT) = 0;
			R8(GD_ERROR) = g.mode == DMA_IN || g.mode == STREAM_DMA;
			R8(GD_COUNT_LOW) = 0xFE;
			R8(GD_COUNT_HIGH) = 0xFF;
			R8(GD_STATUS) = 0xA0;
			g.packetStep = 2;
			break;
		case 2:
			if ((s & BSY) || !(s & DRQ)) {
				if (!(s & BSY) && (s & CHECK)) {
					g.packetStep = 5;
					break;
				}
				return 0;
			}
			for (int i = 0; i < 12; i += 2) {
				R16(GD_DATA) = (u16) (g.packet[i] | g.packet[i + 1] << 8);
			}
			g.packetStep = g.mode == DMA_IN || g.mode == STREAM_DMA ? 4 : 3;
			if (g.mode == DMA_IN) {
				dmaStart((u32) g.data, g.left);
			}
			return 0;
		case 3:  // by PIO: a block each time the drive has one; a stream's part may end inside one
			if (!g.blockLeft) {
				if (s & BSY) {
					return 0;
				}
				if (!(s & DRQ)) {
					g.packetStep = 5;
					break;
				}
				if (g.mode == STREAM_PIO && !g.partLeft) {
					return 0;
				}
				(void) R8(GD_STATUS);
				g.blockLeft = R8(GD_COUNT_LOW) | (u32) R8(GD_COUNT_HIGH) << 8;
			}
			while (g.blockLeft && (g.mode != STREAM_PIO || g.partLeft)) {
				g.blockLeft -= g.blockLeft < 2 ? g.blockLeft : 2;
				if (g.mode == PIO_OUT) {
					R16(GD_DATA) = (u16) (g.data[0] | g.data[1] << 8);
					g.data += 2;
					continue;
				}
				u16 v = R16(GD_DATA);
				u8** to = g.mode == STREAM_PIO ? (u8**) &g.part : &g.data;
				u32* left = g.mode == STREAM_PIO ? &g.partLeft : &g.left;
				for (int k = 0; k < 2 && *left; ++k, --*left) {
					*(*to)++ = (u8) (v >> 8 * k);
					++g.moved;
				}
			}
			if (g.mode == STREAM_PIO && !g.partLeft && g.callback) {
				g.callBack = 1;
			}
			return 0;
		case 4:  // by DMA
			if (!(s & BSY) && (s & CHECK)) {
				R32(SB_GDEN) = 0;
				g.packetStep = 5;
				break;
			}
			if (R32(SB_GDST)) {
				return 0;
			}
			if (g.mode == STREAM_DMA) {
				partEnd();
				if (g.streamLeft) {
					return 0;
				}
			} else {
				g.moved = g.left;
			}
			if (s & (BSY | DRQ)) {
				return 0;
			}
			g.packetStep = 5;
			break;
		case 5:
			g.packetStep = 0;
			return R8(GD_STATUS) & CHECK ? -1 : 1;
		default:
			return 1;
		}
	}
}

// A request's routine goes on where it waited (the case it had reached). The drive gets the packet in the
// same call: a game that calls once a frame would lose a frame with each request
#define WAIT_PACKET(on_fail) \
	do { \
		g.step = __LINE__; \
		__attribute__((fallthrough)); \
		case __LINE__: { \
			int r = packetRun(); \
			if (!r) { \
				return; \
			} \
			if (r < 0) { \
				on_fail; \
			} \
		} \
	} while (0)

#define PACKET(mode, data, length, ...) \
	do { \
		const u8 p[12] = { __VA_ARGS__ }; \
		packetStart(mode, data, length, p); \
	} while (0)

#define B(v, n) ((u8) ((v) >> (n)))

static void finish(int state) {
	g.state = state;
	g.step = 0;
	g.result[2] = g.moved;
	g.result[3] = 0;
}

static u32 swap(u32 v) {
	return v << 24 | (v & 0xFF00) << 8 | (v >> 8 & 0xFF00) | v >> 24;
}

static u32 trackStart(u32 track, const u32* toc) {
	return toc[track - 1] & 0xFFFFFF;
}

static void tocKeep(int area) {
	for (int i = 0; i < 102; ++i) {
		toc[area][i] = swap(toc[area][i]);
	}
	g.tocKept[area] = 1;
}

// The kind of sectors data is read as: CD-ROM XA discs have mode 2 form 1, the others mode 1
static u8 dataSelect(void) {
	return (R8(GD_SECTOR) & 0xF0) == 0x20 ? 0x28 : 0x24;
}

static void run(void) {
	const u32* a = g.args;
	switch (g.step) {
	case 0:
		g.moved = 0;
		switch (g.command) {
		case 16:  // sectors by PIO: frame address, how many, where
		case 17:  // by DMA
			PACKET(g.command == 17 ? DMA_IN : PIO_IN, (u8*) a[2], a[1] * 2048, 0x30, g.select ? g.select : dataSelect(),
			       B(a[0], 16), B(a[0], 8), B(a[0], 0), 0, 0, 0, B(a[1], 16), B(a[1], 8), B(a[1], 0), 0);
			break;
		case 28:  // a stream, by DMA or by PIO: the parts are asked for as they are wanted
		case 38:
		case 37:
		case 39:
			g.streamLeft = a[1] * 2048;
			g.partLeft = 0;
			PACKET(g.command == 28 || g.command == 38 ? STREAM_DMA : STREAM_PIO, 0, 0, 0x30, g.select ? g.select : dataSelect(),
			       B(a[0], 16), B(a[0], 8), B(a[0], 0), 0, 0, 0, B(a[1], 16), B(a[1], 8), B(a[1], 0), 0);
			g.state = STREAMING;
			break;
		case 19:  // the table of contents: the area, where
			if (a[0] < 2 && g.tocKept[a[0]]) {
				memcpy((void*) a[1], toc[a[0]], 408);
				finish(COMPLETE);
				return;
			}
			// fall through
		case 18:  // the same, read from the disc
			PACKET(PIO_IN, (u8*) a[1], 408, 0x14, (u8) a[0], 0, 408 >> 8, 408 & 0xFF);
			break;
		case 20:  // tracks played: the first, the last, how often again
			goto play;
		case 21:  // frame addresses played
			PACKET(PIO_IN, 0, 0, 0x20, 1, B(a[0], 16), B(a[0], 8), B(a[0], 0), 0, (u8) (a[2] & 15), 0, B(a[1], 16), B(a[1], 8), B(a[1], 0), 0);
			break;
		case 22: PACKET(PIO_IN, 0, 0, 0x21, 4); break;  // pause
		case 23: PACKET(PIO_IN, 0, 0, 0x20, 7); break;  // and on again
		case 27: PACKET(PIO_IN, 0, 0, 0x21, 1, B(a[0], 16), B(a[0], 8), B(a[0], 0)); break;
		case 33: PACKET(PIO_IN, 0, 0, 0x21, 3); break;  // stop
		case 24:
			goto init;
		case 26: PACKET(PIO_IN, 0, 0, 0x16); break;  // the lid
		case 30:  // the drive's settings, to where the argument says
			PACKET(PIO_IN, g.buffer, 10, 0x11, 0, 0, 0, 10);
			break;
		case 31:
			g.buffer[0] = g.buffer[1] = g.buffer[3] = g.buffer[7] = g.buffer[8] = 0;
			g.buffer[2] = (u8) a[0];
			g.buffer[4] = B(a[1], 8);
			g.buffer[5] = (u8) a[1];
			g.buffer[6] = (u8) a[2];
			g.buffer[9] = (u8) a[3];
			PACKET(PIO_OUT, g.buffer, 10, 0x12, 0, 0, 0, 10);
			break;
		case 34:  // the subcode: its form, how many bytes, where
			PACKET(PIO_IN, (u8*) a[2], a[1], 0x40, (u8) a[0], 0, B(a[1], 8), B(a[1], 0));
			break;
		case 35:  // a session: which, where
			PACKET(PIO_IN, (u8*) a[1], 6, 0x15, 0, (u8) a[0], 0, 6);
			break;
		case 36:  // what the drive does, into four places
			PACKET(PIO_IN, g.buffer, 10, 0x10, 0, 0, 0, 10);
			break;
		case 40: {  // the services' version, which is how games know this interface
			static const char version[] = "GDC Version 1.10 1999-03-31";
			memcpy((void*) a[0], version, sizeof(version));
			finish(COMPLETE);
			return;
		}
		default:  // 25 and 29 among them: nothing to do
			finish(COMPLETE);
			return;
		}
		WAIT_PACKET(goto fail);
		switch (g.command) {
		case 18:
		case 19:
			for (int i = 0; i < 102; ++i) {
				((u32*) a[1])[i] = swap(((u32*) a[1])[i]);
			}
			break;
		case 30:
			((u32*) a[0])[0] = g.buffer[2];
			((u32*) a[0])[1] = (u32) g.buffer[4] << 8 | g.buffer[5];
			((u32*) a[0])[2] = g.buffer[6];
			((u32*) a[0])[3] = g.buffer[9];
			break;
		case 31:
			g.moved = 10;
			break;
		case 36:
			*(u32*) a[0] = g.buffer[0] & 15;
			*(u32*) a[1] = g.buffer[3];
			*(u32*) a[2] = (u32) g.buffer[2] << 24 | (u32) g.buffer[5] << 16 | (u32) g.buffer[6] << 8 | g.buffer[7];
			*(u32*) a[3] = g.buffer[4];
			break;
		}
		finish(COMPLETE);
		return;

	play:
		{
			const u32* t = toc[(R8(GD_SECTOR) & 0xF0) == 0x80];
			u32 last = t[100] >> 16 & 0xFF, from = trackStart(a[0], t);
			u32 to = a[1] >= last ? t[101] & 0xFFFFFF : trackStart(a[1] + 1, t);
			PACKET(PIO_IN, 0, 0, 0x20, 1, B(from, 16), B(from, 8), B(from, 0), 0, (u8) (a[2] & 15), 0, B(to, 16), B(to, 8), B(to, 0), 0);
			WAIT_PACKET(goto fail);
			finish(COMPLETE);
			return;
		}

	init:
		// the drive says once that it was reset or its disc changed; then its security check, without
		// which it reads no GD-ROM
		PACKET(PIO_IN, 0, 0, 0x00);
		WAIT_PACKET((void) 0);
		PACKET(PIO_IN, 0, 0, 0x00);
		WAIT_PACKET(goto fail);
		PACKET(PIO_IN, 0, 0, 0x70, 0x1F);
		WAIT_PACKET(goto fail);
		// (arqDC's drive doesn't know this one, and what a console's answers isn't documented)
		PACKET(PIO_IN, 0, 0, 0x71, 0x1F);
		WAIT_PACKET((void) 0);
		g.tocKept[0] = g.tocKept[1] = 0;
		PACKET(PIO_IN, toc[0], 408, 0x14, 0, 0, 408 >> 8, 408 & 0xFF);
		WAIT_PACKET(goto fail);
		tocKeep(0);
		if ((R8(GD_SECTOR) & 0xF0) == 0x80) {
			PACKET(PIO_IN, toc[1], 408, 0x14, 1, 0, 408 >> 8, 408 & 0xFF);
			WAIT_PACKET(goto fail);
			tocKeep(1);
		}
		finish(COMPLETE);
		return;

	fail:
		PACKET(PIO_IN, g.sense, 10, 0x13, 0, 0, 0, 10);
		WAIT_PACKET((void) 0);
		g.moved = 0;
		finish(FAILED);
		g.result[0] = g.sense[2] & 15;
		g.result[1] = g.sense[8];
		return;
	}
}

static int request(u32 command, const u32* args) {
	if (g.active) {
		return 0;
	}
	g.command = command;
	for (int i = 0; i < 4; ++i) {
		g.args[i] = args ? args[i] : 0;
		g.result[i] = 0;
	}
	g.step = 0;
	g.state = WORKING;
	g.active = 1;
	if (!++g.id) {
		g.id = 1;
	}
	return (int) g.id;
}

static u32 interruptsOff(void) {
	u32 sr;
	__asm__ volatile("stc sr, %0" : "=r"(sr));
	__asm__ volatile("ldc %0, sr" : : "r"(sr | 0xF0));
	return sr;
}

static void interruptsBack(u32 sr) {
	__asm__ volatile("ldc %0, sr" : : "r"(sr));
}

// Games call this from their interrupt handlers too, and some switch threads in those: so none comes while
// a request is moved on, or the thread that was at it might not get to finish. (busy: a stream's callback,
// which has the interrupts back, may call this again)
static void server(void) {
	u32 sr = interruptsOff();
	if (g.active && !g.busy && (g.state == WORKING || g.state == STREAMING)) {
		g.busy = 1;
		run();
		if (g.callBack) {
			g.callBack = 0;
			interruptsBack(sr);
			((void (*)(u32)) g.callback)(g.callbackArg);  // (which may ask for the next part)
			interruptsOff();
		}
		g.busy = 0;
	}
	interruptsBack(sr);
}

static int check(u32 id, u32* status) {
	if (status) {
		memcpy(status, g.result, 16);
	}
	if (!g.active || id != g.id) {
		return NONE;
	}
	int s = g.state == STREAMING && g.packetStep < 3 ? WORKING : g.state;  // (a stream once it is under way)
	if (s == COMPLETE || s == FAILED) {
		g.active = 0;
	} else if (s == STREAMING && status) {
		status[3] = 1;
	} else if (s == WORKING && status) {
		status[2] = g.moved;
		status[3] = g.packetStep ? 1 : 0;
	}
	return s;
}

static void initialize(void) {
	u32 id = g.id;
	u8 kept[2] = { g.tocKept[0], g.tocKept[1] };
	R32(SB_GDEN) = 0;
	if (g.packetStep) {
		// what the drive was at is given up
		R8(GD_STATUS) = 0x08;
	}
	memset(&g, 0, sizeof(g));
	g.id = id;
	g.tocKept[0] = kept[0];
	g.tocKept[1] = kept[1];
}

int gdrom(u32 a, u32 b, u32 which, u32 function) {
	if (which) {
		return function > 1 ? -1 : 0;  // -1: the services' own set-up and vectors
	}
	switch (function) {
	case 0: return request(a, (const u32*) b);
	case 1: return check(a, (u32*) b);
	case 2: server(); return 0;
	case 3: initialize(); g.id = 0; return 0;
	case 4: {  // what the drive does, and its disc's kind (also while it reads: "busy" makes one game give up)
		u8 n = R8(GD_SECTOR);
		((u32*) a)[0] = n & 15;
		((u32*) a)[1] = n & 0xF0;
		return 0;
	}
	case 5:  // for a game's handler of the DMA's end: what to call, with what
		R32(SB_ISTNRM) = GD_DMA_END;
		if (a) {
			((void (*)(u32)) a)(b);
		}
		return 0;
	case 11:  // what to call, with what, as each of a PIO stream's parts has come
		g.callback = a;
		g.callbackArg = b;
		return 0;
	case 6:  // a stream's next part: where, how many bytes
	case 12:
		partEnd();  // (the next part may be asked for as soon as the last one is there)
		// (nor is there one when all of a DMA stream has come: two games ask once more, and its DMA would never end)
		if (!g.active || a != g.id || g.state != STREAMING || g.partLeft || (function == 6 && !g.streamLeft)) {
			return -1;
		}
		g.part = ((u32*) b)[0];
		g.partLeft = ((u32*) b)[1];
		if (function == 6) {
			dmaStart(g.part, g.partLeft);
		}
		return 0;
	case 7:  // whether it is there: 1 while it comes, else 0 and what of the stream hasn't been asked for
	case 13: {
		partEnd();
		int coming = g.partLeft != 0;
		if (b) {
			*(u32*) b = coming ? 0 : function == 7 ? g.streamLeft : g.streamLeft - g.moved;
		}
		return coming;
	}
	case 8:  // a request given up: it is complete, with nothing read
		if (!g.active || a != g.id) {
			return -1;
		}
		initialize();
		g.active = 1;
		g.state = COMPLETE;
		return 0;
	case 9: initialize(); return 0;
	case 10: {  // how sectors are read: 0 to set and 1 to ask, then the part, the kind and the size
		u32* p = (u32*) a;
		if (p[0] == 1) {
			p[1] = 0x2000;
			p[2] = dataSelect() == 0x28 ? 0x800 : 0x400;
			p[3] = 2048;
		} else {
			g.select = p[1] == 0x1000 ? 0x10 : p[2] == 0x800 ? 0x28 : p[2] == 0x400 ? 0x24 : 0;
		}
		return 0;
	}
	}
	return -1;
}

// ---- The console's own calls (vector E0): 0 from the disc's startup code as its screen ends, 1 back
// to the menu

enum { TO_MENU = 0x4D454E55 };  // what the ROM's start is given for it

int system(int function) {
	if (function == 1) {
		((void (*)(u32)) 0xA0000000)(TO_MENU);
	}
	return 0;
}

// ---- Starting the disc

// The logo's next step, once a frame
static u32 logoStep, logoBlank;

ROM static void logoFrame(void) {
	u32 blank = R32(0xA05F810C) & 0x2000;
	if (blank && !logoBlank && logoStep && logoStep <= LOGO_STEPS) {
		logo((int) logoStep++);
	}
	logoBlank = blank;
}

ROM static int ask(u32 command, u32 a, u32 b, u32 c) {
	u32 args[4] = { a, b, c, 0 }, status[4];
	int id = request(command, args), s;
	do {
		logoFrame();
		server();
		s = check((u32) id, status);
	} while (s == WORKING);
	return s == COMPLETE;
}

// The memory controllers, the DMA and the buses set up as a game finds them, with what a console's registers
// hold as a disc starts: games, and Windows CE above all, count on it
ROM static void hardware(void) {
	static const struct { u32 at, v; } set[] __attribute__((section(".rom.data"))) = {
		// the CPU's: the bus state controller, port A, the DMA controller (channel 2 is the TA's)
		{ 0xFF800000, 0xA3020008 }, { 0xFF800008, 0x01110111 }, { 0xFF80000C, 0x618066D8 },
		{ 0xFF800010, 0x07777777 }, { 0xFF800014, 0xC00A0E24 }, { 0xFF80002C, 0x000A03F0 },
		{ 0xFFA0001C, 0x00005440 }, { 0xFFA0002C, 0x000012C0 }, { 0xFFA0003C, 0x00005440 }, { 0xFFA00040, 0x00008201 },
		// Holly's: Maple, the G1 bus's timings, G2's DMA and timings, the PowerVR's DMA
		{ 0xA05F6C80, 0xC3500000 }, { 0xA05F6C8C, 0x6155404F }, { 0xA05F6CE8, 1 },
		{ 0xA05F7480, 0x400 }, { 0xA05F7484, 0x400 }, { 0xA05F7488, 0x200 }, { 0xA05F748C, 0x200 },
		{ 0xA05F7490, 0x222 }, { 0xA05F7494, 0x222 }, { 0xA05F74A0, 0x2001 }, { 0xA05F74A4, 0x2001 }, { 0xA05F74B4, 1 },
		{ 0xA05F74B8, 0x8843407F },  // the drive's DMA may write to all of RAM
		{ 0xA05F7414, 1 },
		{ 0xA05F7810, 5 }, { 0xA05F7830, 5 }, { 0xA05F7850, 5 }, { 0xA05F7870, 5 },
		{ 0xA05F7890, 0x1B }, { 0xA05F7894, 0x271 }, { 0xA05F789C, 1 }, { 0xA05F78BC, 0x4659404F },
		{ 0xA05F7C80, 0x67027F00 },
		// the PowerVR2's texture memory
		{ 0xA05F8098, 0x00800408 }, { 0xA05F80A0, 0x20 }, { 0xA05F80A8, 0x15D1C951 },
	};
	R16(0xFF800004) = 1;
	R16(0xFF800024) = 0xA55E;  // the refresh: RTCOR, then RTCSR, each with its key
	R16(0xFF80001C) = 0xA594;
	for (u32 i = 0; i < sizeof(set) / sizeof(set[0]); ++i) {
		R32(set[i].at) = set[i].v;
	}
}

// The video as Sega's manual sets it up, for the cable (port A's bits 8 and 9: 0 is VGA) and the TV
// standard (the fifth character of the flash's region code): a black screen
ROM static void video(void) {
	R32(0xFF80002C) = (R32(0xFF80002C) & ~0x000F0000u) | 0x000A0000;
	int vga = !(R16(0xFF800030) & 0x0300), pal = SYSTEM_ID[12] == '1';
	R32(0xA05F8008) = 0;
	R32(0xA05F8040) = 0;
	R32(0xA05F8044) = vga ? 0x00800005 : 0x00000005;
	R32(0xA05F8048) = 9;
	R32(0xA05F804C) = 0xA0;
	R32(0xA05F8050) = 0x00600000;
	R32(0xA05F8054) = vga ? 0x00600000 : 0x00600500;
	R32(0xA05F805C) = vga ? 0x00177D3F : 0x1413B53F;
	R32(0xA05F80C8) = 0x03450000;
	R32(0xA05F80CC) = vga ? 0x00150208 : pal ? 0x00150136 : 0x00150104;
	R32(0xA05F80D0) = vga ? 0x00000100 : pal ? 0x00000190 : 0x00000150;
	R32(0xA05F80D4) = pal && !vga ? 0x008D034B : 0x007E0345;
	R32(0xA05F80D8) = pal && !vga ? 0x0270035F : 0x020C0359;
	R32(0xA05F80DC) = vga ? 0x00280208 : pal ? 0x002C026C : 0x00240204;
	R32(0xA05F80E0) = vga ? 0x03F1933F : pal ? 0x07D6A53F : 0x07D6C63F;
	R32(0xA05F80E8) = 0x00160000;
	R32(0xA05F80EC) = vga ? 0xA8 : pal ? 0xAE : 0xA4;
	R32(0xA05F80F0) = vga ? 0x00280028 : pal ? 0x002E002E : 0x00120012;
	for (u32 i = 0; i < 640 * 480 * 2; i += 4) {
		R32(0xA5600000 + i) = 0;
	}
}

// A CD's program is stored out of order: 32-byte pieces of parts of 2 MB, then halves of that down to 32
// bytes, each part shuffled by a sequence the file's size starts. (GD-ROMs' aren't.)
ROM static void unscramble(u8* to, const u8* from, u32 size) {
	u16* order = (u16*) 0x8CF80000;
	u32 seed = size & 0xFFFF;
	for (u32 part = 2048 * 1024; part >= 32; part >>= 1) {
		while (size >= part) {
			u32 n = part / 32;
			for (u32 i = 0; i < n; ++i) {
				order[i] = (u16) i;
			}
			for (int i = (int) n - 1; i >= 0; --i) {
				seed = (seed * 2109 + 9273) & 0x7FFF;
				u32 k = (((seed + 0xC000) & 0xFFFF) * (u32) i) >> 16;
				u16 t = order[i];
				order[i] = order[k];
				order[k] = t;
				for (u32 w = 0; w < 32; w += 4) {
					*(u32*) (to + 32 * order[i] + w) = *(const u32*) (from + w);
				}
				from += 32;
			}
			to += part;
			size -= part;
		}
	}
	memcpy(to, from, size);
}

ROM static u32 word(const u8* p) {
	return p[0] | (u32) p[1] << 8 | (u32) p[2] << 16 | (u32) p[3] << 24;
}

// The program IP.BIN names, found in the root directory: whether it could be read
ROM static int program(u32 start, u32 base, int scrambled) {
	const u8* name = (const u8*) 0xAC008060;
	u8* sector = (u8*) 0xACF00000;
	if (!ask(17, start + 16, 1, (u32) sector) || sector[1] != 'C' || sector[2] != 'D') {
		return 0;
	}
	u32 at = word(sector + 156 + 2), size = word(sector + 156 + 10);
	int length = 0;
	while (length < 16 && name[length] > ' ') {
		++length;
	}
	for (; size && size < 0x100000; size -= size < 2048 ? size : 2048, ++at) {
		if (!ask(17, at + base, 1, (u32) sector)) {
			return 0;
		}
		for (const u8* e = sector; e < sector + 2048 && e[0]; e += e[0]) {
			int i = 0;
			while (i < length && e[33 + i] == name[i]) {
				++i;
			}
			if (i < length || (e[32] > length && e[33 + length] != ';')) {
				continue;
			}
			u32 bytes = word(e + 10), from = word(e + 2) + base, to = scrambled ? 0x8C800000 : 0xAC010000;
			// a Windows CE program's first sector is a table: the number of parts at H'10, the start address, then
			// each part's place in the file, size and address. IP.BIN looks for it at H'8CE01000
			if (name[0] == '0' && name[1] == 'W' && name[2] == 'I' && name[3] == 'N') {
				const u32* table = (const u32*) 0xACE01000;
				if (!ask(17, from, 1, (u32) table) || !table[4] || table[4] > 168) {
					return 0;
				}
				for (u32 i = 0; i < table[4]; ++i) {
					const u32* part = table + 6 + 3 * i;
					if (!ask(17, from + part[0] / 2048, (part[1] + 2047) / 2048, part[2])) {
						return 0;
					}
				}
				return 1;
			}
			if (!ask(17, from, (bytes + 2047) / 2048, to)) {
				return 0;
			}
			if (scrambled) {
				unscramble((u8*) 0xAC010000, (const u8*) 0xAC800000, bytes);
			}
			return 1;
		}
	}
	return 0;
}

// The disc's startup code and its program read into RAM: 1, or 0 when that can't be
ROM static int load(void) {
	u32 since = R32(0xA0710004);
	logoStep = 0;
	for (;;) {
		u32 drive = R8(GD_SECTOR) & 15;
		if (drive == 6 || drive == 7 || ((R32(0xA0710004) - since) & 0xFFFF) > 3) {
			return 0;  // no disc, or three seconds without one that starts
		}
		if (!logoStep) {
			logo(0);
			logoStep = 1;
		}
		g.packetStep = 1;  // whatever a game left the drive at is given up
		initialize();
		if (!ask(24, 0, 0, 0)) {
			continue;  // not ready yet
		}
		int gd = (R8(GD_SECTOR) & 0xF0) == 0x80;
		u32 start = 45150, base = 150;
		if (!gd) {
			// a CD's game is in its last session
			u8* s = (u8*) 0xACF00000;
			if (!ask(35, 0, (u32) s, 0) || !ask(35, s[2], (u32) s, 0)) {
				continue;
			}
			start = (u32) s[3] << 16 | (u32) s[4] << 8 | s[5];
		}
		if (!ask(17, start, 16, 0xAC008000) || R32(0xAC008000) != 0x41474553 /* SEGA */) {
			continue;
		}
		if (program(start, base, !gd)) {
			logo(-1);  // games find the screen black
			return 1;
		}
	}
}

ROM void bios_main(u32 why) {
	sysinfo(0, 0, 0, 0);
	hardware();
	video();
	if (why == TO_MENU) {
		// the game's sound: its ARM program stopped, and each slot's note ended
		R32(0xA0702C00) = 1;
		for (u32 slot = 0; slot < 64; ++slot) {
			R32(0xA0700000 + 128 * slot) = 0x8000;
		}
	}
	if (why == TO_MENU || !load()) {
		int back = why == TO_MENU;
		do {
			menu(back);
			video();
			back = 1;  // a disc that doesn't start isn't tried again by itself
		} while (!load());
		hardware();
	}
	initialize();
	R32(0x8C000048) = 1;  // the disc's startup code goes back to the menu when it finds 6, 7 or 9 here
}
