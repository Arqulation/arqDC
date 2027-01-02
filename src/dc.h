/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The Dreamcast as far as it goes: the SH-4 with the boot ROM, the flash and the main RAM on its bus,
// Holly's system block, the PowerVR2's registers with the video timing, the video RAM, the ch2 and G2
// DMAs and the tile accelerator's input (holly/), the AICA with its ARM, timers, clock, sound RAM and
// sound (aica/), the Maple bus and its devices (maple/), the GD-ROM drive with the GD-DMA and CD-DA
// (gdrom/), the flash's commands (flash/), and the renderer. The PVR DMA isn't here yet: the addresses
// nothing answers read as 0 and ignore writes, and the machine counts those accesses so the runner can
// show where the BIOS goes looking.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aica/aica.h"
#include "board/board.h"
#include "flash/flash.h"
#include "gdrom/gdrom.h"
#include "holly/holly.h"
#include "maple/maple.h"
#include "sh4/sh4.h"

enum {
	DC_RAM_SIZE = 16 << 20,     // area 3: H'0C000000, mirrored to H'0FFFFFFF (a NAOMI's is 32 MB: ramMask)
	DC_RAM_MAX = 32 << 20,
	DC_ELAN_RAM_SIZE = 32 << 20,  // the NAOMI 2's Elan's (area 2: H'0A000000)
	DC_BIOS_SIZE = 2 << 20,     // area 0: H'00000000, the boot ROM
	DC_FLASH_SIZE = 128 << 10,  // area 0: H'00200000, the settings and the console's ID
};

// The CPU's clock (Iφ), and its clocks in one NTSC field (59.94 Hz): dcRunFrame() runs a field of the
// SPG's, or two of these if the SPG is set so that its fields don't end.
#define DC_CPU_HZ 200000000
#define DC_FRAME_CLOCKS 3336667

// The video cable, as the console reads it on port A's pins 8 and 9.
enum { DC_CABLE_VGA = 0, DC_CABLE_RGB = 2, DC_CABLE_COMPOSITE = 3 };

// What the SH-4's serial port (SCIF) has sent, the latest DC_SERIAL_KEPT bytes.
enum { DC_SERIAL_KEPT = 4096 };

// The accesses no part of the machine answers yet: how many, and the first DC_UNMAPPED_KEPT distinct
// ones (address, size and direction) with their counts, kept as a hash table (count 0: a free slot).
enum { DC_UNMAPPED_KEPT = 4096 };  // a power of 2
struct DCUnmapped {
	uint32_t address;
	uint8_t size;
	bool write;
	uint32_t count;
};

// The queue of the tile accelerator's thread (src/holly/ta-thread.inc), as compiled code knows it: the
// blocks of 32 bytes, DC_TA_QUEUE of them, and what each is (0 for the FIFO's); how many were queued, given
// to the thread (DC_TA_PUBLISH together) and taken by it. plain: what the CPU's side has to do with a
// vertex's block but queue it is nothing (1), or to flip half, its parameter being of two blocks (2); 0 when
// there may be more, or the thread hasn't the state. stop: the count of queued blocks at which one more has
// to be given, or there may be no room; until then the CPU's side needn't look at what the thread writes.
enum { DC_TA_QUEUE = 1 << 14, DC_TA_PUBLISH = 1 << 6 };
struct DcTaQueue {
	uint32_t (*blocks)[8];
	uint8_t* kinds;
	uint64_t queued, stop;
	uint8_t plain, half;
	uint8_t apart0[64];
	uint64_t published;
	uint8_t apart1[64];
	uint64_t done;
	uint8_t apart2[64];
};

// The machine's state: one flat struct, the CPU first (the bus finds the machine from it).
struct DC {
	struct SH4 cpu;
	// The recompiler (src/jit), when dcSetRecompiler() turned it on, and what its compiled code keeps
	// here: not part of the machine's state. Compiled code finds these from the machine, so they sit
	// next to the CPU, where ARM64 code reaches them with one instruction; ramCode is at the end.
	struct Jit* jit;
	// The interpreter's decoded blocks, when dcSetBlocks() turned them on (sh4/blocks.inc)
	struct Blocks* blocks;
	uint32_t blockFloor;  // where the RAM starts that they reach without the MMU
	struct LookupEntry* lookup;
	// The recompiler's fast map of the guest's 4 GB (jit.c), or NULL; and ramCode, for compiled stores
	// to check
	uint8_t* jitFast;
	uint8_t* jitCodeMap;
	// The recompiler's map of 4 KB pages the MMU translates, for code run while MMUCR.AT is set (jit.c),
	// and the UTLB searches its compiled code made that MMUCR's URC hasn't counted yet
	// The AICA's ARM run from blocks while the recompiler is on (aica/armjit.inc)
	struct AicaJit* armJit;
	struct AicaDspJit* dspJit;
	uint32_t* jitMmuMap;
	uint32_t utlbSearches;
	void* hostStack;
	uint32_t exitPc;
	int32_t exitReason;
	struct Link* exitLink;
	// The return address of the memory routine's caller, for the slow path to find the guest PC
	uint8_t* siteReturn;
	bool siteValid;
	bool jitRunning;
	// A compiled access that the exact CPU would take an exception for: compiled code leaves before
	// its instruction
	bool jitFault;
	// Balanced float (dcSetLeanFloat()): single precision in the host's. Not machine state.
	bool leanFloat;
	// The AICA's effects (its DSP) left out (dcSetSoundEffects()). Not machine state.
	bool noEffects;
	// The tile accelerator's thread (dcSetTaThread(); NULL for none), a struct DcTaQueue first
	struct DcTaThread* taThread;
	// The CPU's renderer's threads, when dcSetRenderThreads() turned them on (holly/core-thread.inc)
	struct DcRenderThreads* renderThreads;
	// The sound side's (dcSetSoundThread())
	struct DcSoundThread* soundThread;
	// While the recompiler goes round a loop on the exact CPU to see whether it waits (jit.c)
	bool idleProbing;
	// Counts the times events ran; and for idle loops, its value when the run loop last looked at an
	// idle head, and the block key, count, cycles and next event of a loop's last time round.
	uint32_t eventRuns;
	uint32_t idleHeadRuns;
	uint32_t idleMark;
	uint32_t idleRuns;
	int32_t idleCycles;
	uint64_t idleNext;
	// A delayed branch's target and T, kept across its slot, and PR from before a BSR, BSRF or JSR
	// set it, for an exception in the slot to put back
	uint32_t jitTarget;
	uint32_t jitT;
	uint32_t jitPr;
	uint64_t frames;
	uint64_t limit;      // the clock dcRunFrame() stops at, at the latest
	uint64_t nextEvent;  // the earliest of Holly's and the AICA's next events
	bool resetPending;  // SB_SFRES was written: the machine resets after the instruction
	uint8_t cable;  // DC_CABLE_*: composite unless the frontend says otherwise
	uint8_t system;  // DC_SYSTEM_*
	// An arcade board's coin inputs (bit 0 coin 1 and up, 1 while a coin goes in), as the frontend sets them
	uint8_t coins;
	uint32_t ramMask;  // the RAM's size less 1: 16 MB, a NAOMI's 32
	// What the CPU's searches of its TLBs found (sh4.inc): not state
	struct SH4TlbKept tlbKept;
	uint32_t serialLength;
	char serial[DC_SERIAL_KEPT];
	uint32_t unmappedCount;
	uint32_t unmappedKept;
	struct DCUnmapped unmapped[DC_UNMAPPED_KEPT];
	// The accesses to the machine's registers (what isn't memory) while ioWatch is set, counted the same
	// way: what a program waits on, for a runner to show
	bool ioWatch;
	uint32_t ioCount;
	uint32_t ioKept;
	struct DCUnmapped io[DC_UNMAPPED_KEPT];
	struct Holly holly;
	struct AICA aica;
	struct GDROM gdrom;
	struct Maple maple;
	uint8_t ram[DC_RAM_MAX];  // (only ramMask + 1 bytes are used, and saved)
	uint8_t bios[DC_BIOS_SIZE];
	uint8_t flash[DC_FLASH_SIZE];
	// The flash's command state; flashChip.changed is set by every change to flash[], for the frontend
	// to save it and clear
	struct FlashChip flashChip;
	// An arcade board's cartridge: its registers (state), and the ROM it reads (dcInsertCart(): not state)
	struct Board board;
	struct BoardCart cart;
	// The NAOMI 2's Elan's RAM (DC_ELAN_RAM_SIZE), NULL on the other systems; it's saved
	uint8_t* elanRam;
	// The NAOMI's controls, as the frontend sets them (not state), and as the I/O board reads them while
	// the drive board's motor turns the wheel (boardInputs())
	struct ArcadeInputs arcadeIn, boardIn;
	// The renderer's scratch, and how the disc in the drive is read: not part of the machine's state.
	// A renderer of the frontend's (dcSetRenderer()) and the render it is given.
	struct HollyCore core;
	struct HollyScene scene;
	struct HollyTaRuns taRuns;
	uint32_t* taRegs;             // the PowerVR2's registers as the tile accelerator has them
	// A render given to the renderer before its scene is made (dcSetRendererLate()): whether it is, its
	// extent in pixels, and the textures its polygons may have (TSP and texture control words)
	bool rendererLate;
	struct {
		bool on;
		unsigned width, height;
		const uint32_t (*textures)[2];
		uint32_t textureCount;
	} late;
	bool (*renderer)(void* user, struct DC* dc);
	void* rendererUser;
	// Renders to the screen left out (dcSetFrameSkip()): how many in a row may be, how many have been, how many
	// to come are all to be drawn, the render after which the console last read one back, and whether an
	// interlaced frame's other field is to come, which goes as the first did (1 or 2: the field that was).
	// Not machine state
	struct {
		unsigned most, run, keep, field;
		uint32_t fetched;
		// The newest render of each frame buffer: where it goes in video RAM, and whether it was left out. If so,
		// whether it can still be drawn (its lists are still there), and the registers it had
		struct {
			uint32_t address, end, render;
			bool left, ready;
			uint32_t pvr[0x800];
		} last[8];
		unsigned at, ready;  // the newest one's place, and how many are ready
		uint8_t here[HOLLY_VRAM_MAX >> 11];  // each 2 KB's place in last[] plus 1, if that one is ready
		uint32_t shown;  // the one shown instead of which the picture before stays, and for how many frames
		unsigned still;
	} skip;
	// Its renders that are still only on the GPU (dcDrawn()): for each 2 KB of video RAM by its 32-bit path
	// offset, 1 for one there, 2 for one that has been written here since; and the CPU's clocks at both
	void (*rendererFetch)(void* user, struct DC* dc);
	uint8_t drawn[HOLLY_VRAM_MAX >> 11];
	uint64_t drawnAt[HOLLY_VRAM_MAX >> 11], fetchedAt[HOLLY_VRAM_MAX >> 11];
	// core.written[]'s count for a 4 KB page where that was a state putting back what was there before such a
	// render was written, which so is still good
	uint32_t drawnBack[HOLLY_VRAM_MAX >> 12];
	// And its renders' count for each 2 KB where a state took a render away, or what was written over one
	uint32_t drawnLost[HOLLY_VRAM_MAX >> 11];
	// Such renders as dcStateSaveWhole() last had them for its states, where they'd be in video RAM, and for
	// each 2 KB drawnAt[] of the one there plus 1
	uint8_t* drawnCopy;
	uint64_t drawnCopyAt[HOLLY_VRAM_MAX >> 11];
	// (called with no sector to fill when a read is about to start there: gdImageRead())
	bool (*discRead)(void* user, uint32_t fad, uint8_t* sector);
	void* discUser;
	// Told of each packet command the drive takes, for a runner to show
	void (*packetTrace)(const struct DC* dc, const uint8_t* packet);
	// Where the struct is when it lives in shared memory (dcCreate(), on Linux), so the recompiler can
	// map RAM and the boot ROM into its fast map as well: the file (-1 when it's on the heap), the
	// struct's offset in it, and the mapping.
	int memFd;
	size_t memOffset;
	void* memMap;
	size_t memSize;
	// For each word of RAM, whether compiled code was made from it (jit-internal.h's CODE_MAP_*)
	uint8_t ramCode[DC_RAM_MAX / 4 + 8];
};

// A machine with nothing loaded, or NULL without the memory for one.
struct DC* dcCreate(void);
void dcDestroy(struct DC* dc);
// Which system it is (DC_SYSTEM_*): the memory and parts each has. A machine starts a Dreamcast; this
// resets it. On the arcade boards the flash's place holds their battery-backed RAM (dcLoadFlash() and
// flash[] are that), and the boot ROM is their BIOS (an Atomiswave's 128 KB at its start).
void dcSetSystem(struct DC* dc, int system);
// An arcade board's cartridge: its ROM as the board sees it (kept by the caller while it's in), its board
// (romset.h's BOARD_*), key and ID, and the NAOMI's MIE's boot ROM (2 KB, kept by the caller).
void dcInsertCart(struct DC* dc, const uint8_t* rom, uint32_t size, int board, uint32_t key, uint32_t id, const uint8_t* mieRom);
// Whether the NAOMI's cabinet has an encoder board (837-13938, for rotary controls) at the far end of
// its JVS line, before the usual I/O board: 0, MIE_ENCODERS (romset.h's BOARD_CONTROLS_ROTARY) or
// MIE_TURNTABLES (BOARD_CONTROLS_TURNTABLE); none unless told.
void dcSetEncoderBoard(struct DC* dc, unsigned kind);
// Whether the cabinet has a floor mat on its I/O board (romset.h's BOARD_CONTROLS_FLOOR_MAT)
void dcSetFloorMat(struct DC* dc, bool fitted);
// Which magnetic card reader/writer is on the CPU's serial port (board.h's KART_CR1231R for romset.h's
// BOARD_CONTROLS_KART, KART_CRP1231BR for BOARD_CONTROLS_DRIVE_CARDS, 0 none), and the player's card
// (dcKartCardSize() bytes, NULL for none) it takes when the game reads one. dcKartCard() is that card as
// the game last wrote it (*changed: written since asked), NULL when it has never been.
void dcSetKartCards(struct DC* dc, unsigned kind, const uint8_t* card);
size_t dcKartCardSize(unsigned kind);
const uint8_t* dcKartCard(struct DC* dc, bool* changed);
// The NAOMI's EEPROMs (which: 0 the main board's, 1 the MIE's, 128 bytes each, the main board's 16-bit
// words little-endian; 2 the cartridge's X76F100, 132 bytes as MAME keeps it): what they start with, and
// what they hold now (*changed: written since asked)
bool dcLoadEeprom(struct DC* dc, int which, const uint8_t* data, size_t size);
uint8_t* dcEeprom(struct DC* dc, int which, bool* changed);
// The boot ROM (2 MB) and the flash (128 KB). False when the size is wrong.
bool dcLoadBios(struct DC* dc, const uint8_t* data, size_t size);
// Without them: arqDC's own boot ROM (src/bios), which starts the disc, answers the games' calls and has
// a menu, and a flash as a new console might have it, with only what games read (settings and
// region; dcSetRegion() sets the region it is for).
void dcOwnBios(struct DC* dc);
void dcNewFlash(struct DC* dc);
bool dcLoadFlash(struct DC* dc, const uint8_t* data, size_t size);
// The console's region and TV standard, as the flash's system area holds them: its first 5
// characters, "00000" for Japan, "00110" for the USA and "00211" for Europe, the last one the
// standard (0 NTSC, 1 PAL). The boot ROM starts only a disc made for its region (IP.BIN's area
// symbols), and starts in the standard's video. dcRegion() is DC_REGION_UNKNOWN for codes of other
// shapes; dcSetRegion() writes the region's code with the standard given (both copies the area keeps,
// at its start and H'A0 on), and changes nothing else (flashChip.changed stays as it is).
enum { DC_REGION_JAPAN, DC_REGION_USA, DC_REGION_EUROPE, DC_REGION_UNKNOWN };
enum { DC_TV_NTSC, DC_TV_PAL };
enum { DC_FLASH_SYSTEM = 0x1A000, DC_FLASH_SYSTEM_COPY = 0x1A0A0, DC_FLASH_REGION_CODE = 5 };
int dcRegion(const struct DC* dc, int* tv);
void dcSetRegion(struct DC* dc, int region, int tv);
// The regions the disc in the drive is made for (a bit for each DC_REGION_*, from its IP.BIN's area
// symbols, J, U and E, less any whose area symbol string at H'3700 is blank, unless that is the only
// one), read from its last session's first data track; 0 with no disc or no IP.BIN there.
unsigned dcDiscRegions(struct DC* dc);
// The region a console would have to start the disc in the drive: the flash's own when the disc is made
// for it (or there's no disc), and otherwise one the disc is made for, the USA first, then Japan, then
// Europe (the USA when neither says)
int dcAutoRegion(struct DC* dc);
// The power-on reset: RAM cleared, the CPU at H'A0000000 (the boot ROM).
void dcReset(struct DC* dc);
// Save states: the machine as it stands in dcStateSize() bytes (the same for every machine of a
// build and system), and back. A load takes a state saved by this layout from the same system (false
// otherwise). The VMUs and the flash
// are in it, so a load takes back what was saved since; a card or the flash that comes back different
// has its changed flag set, for the frontend to write.
size_t dcStateSize(const struct DC* dc);
void dcStateSave(const struct DC* dc, void* data);
// The same with the renders that are only on the GPU (dcDrawn()) in the state's video RAM, for one that isn't
// loaded again at once: the picture on screen stays until the next render. The machine is left as it was.
void dcStateSaveWhole(struct DC* dc, void* data);
bool dcStateLoad(struct DC* dc, const void* data, size_t size);
// The Maple devices in a state (NULL when it isn't one), to look at before loading it.
const struct Maple* dcStateMaple(const struct DC* dc, const void* data, size_t size);
// A disc in the drive, its lid closed: its table of contents, and how its sectors are read (the 2352
// bytes at a frame address, false where it has none), as arqulators/disc/gdimage.h gives them. It stays in
// through resets. dcEjectDisc() takes it out (the drive has none, its lid closed); dcOpenLid() opens the
// lid, the disc out of reach until dcInsertDisc() or dcEjectDisc() closes it. Neither reads the disc
// again once it returns.
void dcInsertDisc(struct DC* dc, const struct GDROMToc* toc, bool (*read)(void* user, uint32_t fad, uint8_t* sector), void* user);
void dcEjectDisc(struct DC* dc);
void dcOpenLid(struct DC* dc);
// The AICA's clock, in seconds since 1 January 1950 (it starts at 1 January 2000), and a host's time
// (seconds since 1970 in UTC) as the clock would read in local time.
void dcSetClock(struct DC* dc, uint32_t seconds);
uint32_t dcLocalTime(int64_t unixTime);
// The settings the boot ROM keeps in the flash's user partition (H'1C000 on): 64-byte blocks after
// the partition's header, taken in order, each a 2-byte number, its data and a CRC, a bitmap in the
// last (a 0 bit for each block taken); of the blocks with one number, the last taken holds its data.
// The settings (number 5) hold from their byte 2 the time the date was last set, and the boot ROM asks
// for the date again when the clock is before it or weeks past it (a console whose battery has run
// down). dcStampSettings() puts the clock's time there, as setting the date would, when the flash has
// settings; the flash is otherwise left as it is (flashChip.changed too).
void dcStampSettings(struct DC* dc);
// The Maple devices. What is plugged into a port (0-3; MAPLE_NONE, MAPLE_CONTROLLER and the others in
// maple/maple.h: a controller is on port 0 from the start) and into its sockets (0 and 1; MAPLE_EMPTY,
// MAPLE_VMU or MAPLE_VIBRATION, for a device that has the socket: the controller has two, the sticks,
// the racing controller and the gun one).
void dcSetDevice(struct DC* dc, unsigned port, unsigned device);
void dcSetSocket(struct DC* dc, unsigned port, unsigned socket, unsigned device);
// A socket's VMU: its flash for the frontend to load and save (changed says it was written), its screen
// (lcdChanged), its clock. dcFormatVmu() makes its flash a VMU as it comes formatted.
struct MapleVmu* dcVmu(struct DC* dc, unsigned port, unsigned socket);
void dcFormatVmu(struct DC* dc, unsigned port, unsigned socket);
// A controller's buttons (MAPLE_A and the others, a 1 for each pressed), triggers (A1 and A2, 0
// released to 255) and stick (A3 and A4, 0-255, 128 centred); or the buttons alone, or one axis (any
// FT0 device's: MAPLE_A1 to MAPLE_A6, as maple/maple.h says each device uses them).
void dcSetController(struct DC* dc, unsigned port, uint16_t buttons, uint8_t rightTrigger, uint8_t leftTrigger, uint8_t x, uint8_t y);
void dcSetButtons(struct DC* dc, unsigned port, uint16_t buttons);
void dcSetAxis(struct DC* dc, unsigned port, unsigned axis, uint8_t value);
// The gun: where it points in the 640 by 480 picture (outside it, or negative: off the screen); its
// trigger is MAPLE_A in its buttons.
void dcSetGun(struct DC* dc, unsigned port, int x, int y);
// The mouse: how far it moved (x right, y down, z the wheel toward the player), added up until the
// console reads it; its buttons are MAPLE_A (left), MAPLE_B (right) and MAPLE_START (the wheel).
void dcMoveMouse(struct DC* dc, unsigned port, int dx, int dy, int dz);
// The keyboard: its shift keys (bit 0 left Ctrl, 1 left Shift, 2 left Alt, 3 S1, 4 right Ctrl, 5 right
// Shift, 6 right Alt, 7 S2) and the other keys down now, as FT6's key codes (H'04 A to H'65 S3).
void dcSetKeys(struct DC* dc, unsigned port, uint8_t shift, const uint8_t* keys, unsigned count);
// How strongly the port's vibration (its packs', or the fishing controller's) shakes now: 0-7.
unsigned dcVibration(struct DC* dc, unsigned port);
// One field of the video, or one instruction.
void dcRunFrame(struct DC* dc);
// Fields a second as the SPG's registers stand now: 59.94 for NTSC, 50 for PAL (and VGA's 59.94)
double dcFieldRate(const struct DC* dc);
// The sound made since it was last taken (44,100 stereo samples a second, left then right), up to max
// samples: how many. Take it each frame: the AICA keeps up to AICA_OUT_MAX.
size_t dcTakeAudio(struct DC* dc, int16_t* lr, size_t max);
void dcStep(struct DC* dc);
// The SH-4 recompiler (src/jit) on or off: dcRunFrame() then runs compiled code where it can. False
// when it can't be turned on (a host it doesn't compile for, or no executable memory). It starts off.
bool dcSetRecompiler(struct DC* dc, bool on);
// The SH-4 interpreted from blocks of instructions decoded once, while the recompiler is off: the same results
// as an instruction at a time, sooner. False without the memory for them, or with the recompiler on (turning
// that on turns this off). It starts off.
bool dcSetBlocks(struct DC* dc, bool on);
// Main RAM at a CPU address written from outside the machine (a cheat): what was compiled or decoded from it goes
void dcRamWritten(struct DC* dc, uint32_t address, uint32_t size);
// The CPU's renderer draws its tiles on that many threads, the calling one among them (up to 9; 0 or 1, the
// default, for it alone): the same pixels at the same clocks. False when they couldn't be started.
bool dcSetRenderThreads(struct DC* dc, unsigned threads);
// Balanced float on or off: single-precision arithmetic, FIPR and FTRV worked in the host's floating
// point, fast but not as the chip rounds them and without its exception flags, by the interpreter and the
// recompiler alike. It starts off (exact).
void dcSetLeanFloat(struct DC* dc, bool on);
// The AICA's DSP run or not (on at first): off is faster, without the echoes and the like it makes, and with
// nothing of what it leaves in the sound RAM. What the slots and the disc send straight out stays.
void dcSetSoundEffects(struct DC* dc, bool on);
// The tile accelerator on a thread of its own (src/holly/ta-thread.inc), for a host with a core to spare.
// Its errors' interrupts come later than without it. Not machine state. False if it can't be had.
bool dcSetTaThread(struct DC* dc, bool on);
// The sound side (the AICA: its ARM, the slots, the DSP) on a thread of its own beside the CPU, which waits
// for it when it reaches the AICA. The sound is the same. False when it can't start.
bool dcSetSoundThread(struct DC* dc, bool on);
// The picture the video output shows, as it stands in video RAM: FB_R_CTRL's format, FB_R_SIZE's size
// and FB_R_SOF1's start (and FB_R_SOF2's for an interlaced mode's second field, woven in), converted
// to 0x00RRGGBB, without the border or the scaling. width and height say its size; false when the
// output is off or the size won't fit in DC_SHOT_MAX pixels.
enum { DC_SHOT_MAX = 1024 * 1024 };
// pixels NULL: only the size. dcFramebufferSpan() says where a field's lines are: the 32-bit path offsets
// from FB_R_SOF1's start (field 0) or FB_R_SOF2's (1) to past its last line.
bool dcFramebuffer(struct DC* dc, uint32_t* pixels, unsigned* width, unsigned* height);
// Whether VO_CONTROL blanks the picture (blank_video), as a game does while it changes the mode or clears the
// frame buffer: the output is then the border's colour all over, and dcFramebuffer() gives that.
bool dcBlanked(const struct DC* dc);
void dcFramebufferSpan(const struct DC* dc, unsigned field, uint32_t* first, uint32_t* end);
// A renderer of the frontend's in place of the CPU's (src/gpu draws on the GPU): at each STARTRENDER the
// machine sets dc->scene up (holly.h's struct HollyScene) and calls draw, and draws the render on the CPU
// only when that returns false. NULL for the CPU's alone. dc->core.renders counts the renders.
void dcSetRenderer(struct DC* dc, bool (*draw)(void* user, struct DC* dc), void* user);
// The renderer can take a render before its scene is made, while the tile accelerator's thread is on:
// dc->late.on is set and dc->scene isn't the render's. It says no by returning false (it is then called
// again with the scene), or asks for the scene with dcSceneInto() once nothing can fail: into gets it, its
// polys exchanged for the ones it had, and ready is called, on the thread.
void dcSetRendererLate(struct DC* dc, bool on);
void dcSceneInto(struct DC* dc, struct HollyScene* into, void (*ready)(void* user, struct HollyScene* into), void* user);
// For such a renderer. A texture's mipmap level (0 the largest; tcw and tsp its words) as video RAM
// stores its texels: a palette texture's palette indices (with the bank), a bump map's S and R (bits
// 8-15 and 0-7), the others' colours as ARGB; (w >> level) by (h >> level), rows pitch texels apart.
// Where its levels are in video RAM (64-bit path offsets, first and end), and whether any of that was
// written since render n began. The palette's 1024 entries as ARGB. And a render drawn to be a texture
// (ARGB, the scene's width by height), out to the frame buffer through the scaler as the CPU's renderer
// writes it.
void dcTextureLevel(const struct DC* dc, uint32_t tcw, uint32_t tsp, unsigned level, uint32_t* out, unsigned pitch);
void dcTextureSpan(const struct DC* dc, uint32_t tcw, uint32_t tsp, uint32_t* first, uint32_t* end);
bool dcVramWrittenSince(const struct DC* dc, uint32_t first, uint32_t end, uint32_t render);
bool dcFramebufferWrittenSince(const struct DC* dc, uint32_t render);
// Frame skip: after each render to the screen that is drawn, up to most are left out (0: none), though they end
// when they would have, so the console runs the same. Their frame buffers keep an older picture:
// dcFrameLeftOut() says when the one the video output reads is such, for the picture before to stay. One that no
// other follows for a while is drawn then, so that a game that stops drawing doesn't stay a picture behind, and
// one the console is about to write over or read at once. Renders
// to textures are always drawn, and all are for a while when the console keeps reading
// them back from the GPU.
void dcSetFrameSkip(struct DC* dc, unsigned most);
bool dcFrameLeftOut(const struct DC* dc);
void dcPalette(const struct DC* dc, uint32_t* out);
// A render to the screen stays on the GPU, and video RAM has it only once something of the console's reads
// or writes there. dcDrawn() says where one is (32-bit path offsets, first and end). At the first such
// access fetch is called, to write each that dcDrawnHere() still has there with dcWriteDrawn(): its pixels
// as dcWriteRender()'s, and the DC_DRAWN_REGS registers from FB_W_CTRL on as they were at its STARTRENDER.
// The pages don't count as written since. dcDrawnOverSince() is dcVramWrittenSince() for such a render's
// own memory, by 32-bit path offsets and without the pages it shares. dcSetRenderer() forgets fetch.
enum { DC_DRAWN_REGS = 53 };
void dcSetRendererFetch(struct DC* dc, void (*fetch)(void* user, struct DC* dc));
void dcDrawn(struct DC* dc, uint32_t first, uint32_t end);
bool dcDrawnOverSince(const struct DC* dc, uint32_t first, uint32_t end, uint32_t render);
bool dcDrawnHere(const struct DC* dc, uint32_t first, uint32_t end);
void dcWriteDrawn(struct DC* dc, const uint32_t* pixels, unsigned width, unsigned height, const uint32_t* registers, uint32_t first, uint32_t end);
void dcWriteRender(struct DC* dc, const uint32_t* pixels, unsigned width, unsigned height);
// For the runner's trace: the instruction at a virtual address, and its name.
uint16_t dcPeek(struct DC* dc, uint32_t address);
const char* dcOpName(uint16_t op);
