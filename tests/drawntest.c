/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// drawntest: a render to the screen that is only on the GPU (dc.h's dcDrawn()) reaches video RAM when the
// console reads or writes there and not before, once, and again after a state from before it.

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dc.h"

static int failures, checks;

#define CHECK(what, got, want) \
	do { \
		++checks; \
		unsigned long long g_ = (unsigned long long) (got), w_ = (unsigned long long) (want); \
		if (g_ != w_) { \
			printf("FAIL %s: got %llX, want %llX\n", what, g_, w_); \
			++failures; \
		} \
	} while (0)

// The screen: 64 by 32, 32 bits a pixel, at FIRST by the 32-bit path (START by the 64-bit one)
enum { WIDTH = 64, HEIGHT = 32, FIRST = 0x100000, END = FIRST + WIDTH * HEIGHT * 4, START = 2 * FIRST, STOP = 2 * END };
static uint32_t registers[DC_DRAWN_REGS];
static uint32_t shade;
static unsigned render;
static int fetches;

static void set(struct DC* dc, uint32_t r, uint32_t v) {
	dc->holly.pvr[r >> 2] = v;
}

static bool draw(void* user, struct DC* dc) {
	(void) user;
	(void) dc;
	return true;
}

static void fetch(void* user, struct DC* dc) {
	(void) user;
	if (!dcDrawnHere(dc, FIRST, END) || dcDrawnOverSince(dc, FIRST, END, render)) {
		return;
	}
	static uint32_t pixels[WIDTH * HEIGHT];
	for (int i = 0; i < WIDTH * HEIGHT; ++i) {
		pixels[i] = shade + (uint32_t) i;
	}
	++fetches;
	dcWriteDrawn(dc, pixels, WIDTH, HEIGHT, registers, FIRST, END);
}

static void drawn(struct DC* dc, uint32_t s) {
	shade = s;
	render = ++dc->core.renders;
	dcDrawn(dc, FIRST, END);
}

static uint32_t word(struct DC* dc, uint32_t a) {
	return dcPeek(dc, a) | (uint32_t) dcPeek(dc, a + 2) << 16;
}

// The CPU stores v at a, then goes round a loop for a frame
static void store(struct DC* dc, uint32_t a, uint32_t v) {
	static const uint16_t code[] = { 0x2012, 0xAFFE, 0x0009 };  // mov.l r1,@r0; bra to itself; nop
	memcpy(dc->ram + 0x10000, code, sizeof(code));
	dc->cpu.regs.pc = 0x8C010000;
	dc->cpu.regs.r[0] = a;
	dc->cpu.regs.r[1] = v;
	dcRunFrame(dc);
}

int main(void) {
	struct DC* dc = dcCreate();
	void* state = dc ? malloc(dcStateSize(dc)) : NULL;
	if (!state) {
		printf("drawntest: no memory\n");
		return 1;
	}
	dcOwnBios(dc);
	dcNewFlash(dc);
	dcReset(dc);
	dcSetRenderer(dc, draw, NULL);
	dcSetRendererFetch(dc, fetch);
	set(dc, 0x048, 6);                    // FB_W_CTRL: 32 bits
	set(dc, 0x04C, WIDTH * 4 / 8);        // FB_W_LINESTRIDE
	set(dc, 0x060, FIRST);                // FB_W_SOF1
	set(dc, 0x068, (WIDTH - 1) << 16);    // FB_X_CLIP
	set(dc, 0x06C, (HEIGHT - 1) << 16);   // FB_Y_CLIP
	set(dc, 0x0F4, 0x400);                // SCALER_CTL
	memcpy(registers, &dc->holly.pvr[0x048 >> 2], sizeof(registers));
	set(dc, 0x060, 0x300000);             // (the next render's place by the time it's fetched)

	drawn(dc, 0x11000000);
	CHECK("not in video RAM at once", *(uint32_t*) (dc->holly.vram + START), 0);
	word(dc, 0xA5000000 + FIRST - 4);
	word(dc, 0xA5000000 + END);
	word(dc, 0xA4000000 + START + 4);
	CHECK("not for what is around it, nor the other bank", fetches, 0);
	CHECK("a read gets it", word(dc, 0xA5000000 + FIRST + 4 * 65), 0x11000000 + 65);
	CHECK("by the 64-bit path too", word(dc, 0xA4000000 + START + 8 * 65), 0x11000000 + 65);
	CHECK("once", fetches, 1);
	CHECK("the registers are as they were", dc->holly.pvr[0x060 >> 2], 0x300000);
	CHECK("its pages don't count as written", dcVramWrittenSince(dc, START, STOP, render), 0);

	drawn(dc, 0x22000000);
	store(dc, 0xA5000000 + FIRST + 4 * 10, 0x12345678);
	CHECK("a write has it there first", word(dc, 0xA5000000 + FIRST + 4 * 11), 0x22000000 + 11);
	CHECK("and is over it", word(dc, 0xA5000000 + FIRST + 4 * 10), 0x12345678);
	CHECK("once for the write", fetches, 2);
	CHECK("the write counts", dcVramWrittenSince(dc, START, STOP, render), 1);

	// as run-ahead: a state, then the console reads and writes over the render, and the state again
	drawn(dc, 0x33000000);
	dcStateSave(dc, state);
	store(dc, 0xA5000000 + FIRST + 4 * 10, 0x12345678);
	CHECK("fetched past the state", fetches, 3);
	CHECK("the state loads", dcStateLoad(dc, state, dcStateSize(dc)), 1);
	CHECK("the render is good again", dcDrawnOverSince(dc, FIRST, END, render), 0);
	CHECK("a texture from there isn't", dcVramWrittenSince(dc, START, STOP, render), 1);
	CHECK("and is fetched again", word(dc, 0xA5000000 + FIRST + 4 * 10), 0x33000000 + 10);
	CHECK("fetched twice", fetches, 4);

	// a state from after the console wrote over it: that is what stays
	store(dc, 0xA5000000 + FIRST + 4 * 10, 0x12345678);
	dcStateSave(dc, state);
	store(dc, 0xA5000000 + FIRST + 4 * 12, 0x9ABCDEF0);
	CHECK("the later state loads", dcStateLoad(dc, state, dcStateSize(dc)), 1);
	CHECK("what was written stays", word(dc, 0xA5000000 + FIRST + 4 * 10), 0x12345678);
	CHECK("what came after goes", word(dc, 0xA5000000 + FIRST + 4 * 12), 0x33000000 + 12);
	CHECK("with no fetch", fetches, 4);

	// a state from before the render was drawn: nothing of it is there
	dcRunFrame(dc);
	drawn(dc, 0x44000000);
	CHECK("the earlier state loads", dcStateLoad(dc, state, dcStateSize(dc)), 1);
	CHECK("the render isn't the state's", word(dc, 0xA5000000 + FIRST + 4 * 12), 0x33000000 + 12);

	// a state to be loaded later has the picture, and one drawn since isn't shown for it
	dcRunFrame(dc);
	drawn(dc, 0x55000000);
	dcStateSaveWhole(dc, state);
	CHECK("fetched for the state", fetches, 5);
	CHECK("but not there", *(uint32_t*) (dc->holly.vram + START + 8 * 12), 0x33000000 + 12);
	CHECK("the render stays", dcDrawnHere(dc, FIRST, END), 1);
	CHECK("and is good", dcDrawnOverSince(dc, FIRST, END, render), 0);
	dcStateSaveWhole(dc, state);
	CHECK("not fetched twice", fetches, 5);
	dcRunFrame(dc);
	CHECK("back to it", dcStateLoad(dc, state, dcStateSize(dc)), 1);
	CHECK("the render is still there", dcDrawnHere(dc, FIRST, END), 1);
	CHECK("and still good", dcDrawnOverSince(dc, FIRST, END, render), 0);
	CHECK("and video RAM without it", *(uint32_t*) (dc->holly.vram + START + 8 * 12), 0x33000000 + 12);
	dcRunFrame(dc);
	drawn(dc, 0x66000000);
	CHECK("the state with the picture loads", dcStateLoad(dc, state, dcStateSize(dc)), 1);
	CHECK("the one drawn since isn't shown", dcDrawnOverSince(dc, FIRST, END, render), 1);
	CHECK("the state's is there", word(dc, 0xA5000000 + FIRST + 4 * 12), 0x55000000 + 12);
	drawn(dc, 0x77000000);
	CHECK("the next one is", dcDrawnOverSince(dc, FIRST, END, render), 0);

	// two frame buffers, one in each bank, share their pages: going back again and again to a state from
	// between their renders, as run-ahead does, keeps the earlier one
	enum { OTHER = FIRST + 0x400000, OTHER_END = END + 0x400000 };
	unsigned other = ++dc->core.renders;
	dcDrawn(dc, OTHER, OTHER_END);
	dcRunFrame(dc);
	dcStateSave(dc, state);
	for (int i = 0; i < 3; ++i) {
		dcRunFrame(dc);
		drawn(dc, 0x88000000);
		CHECK("both are good", dcDrawnOverSince(dc, OTHER, OTHER_END, other) || dcDrawnOverSince(dc, FIRST, END, render), 0);
		CHECK("the state between them loads", dcStateLoad(dc, state, dcStateSize(dc)), 1);
		CHECK("the later one isn't the console's", dcDrawnHere(dc, FIRST, END), 0);
		CHECK("but shown for want of another", dcDrawnOverSince(dc, FIRST, END, render), 0);
		CHECK("the earlier one stays", dcDrawnOverSince(dc, OTHER, OTHER_END, other), 0);
	}
	// but not once the CPU has written there, nor by a load after that
	store(dc, 0xA5000000 + OTHER + 0x1000, 0x12345678);
	drawn(dc, 0x99000000);
	dcStateSave(dc, state);
	dcRunFrame(dc);
	CHECK("a state after a write loads", dcStateLoad(dc, state, dcStateSize(dc)), 1);
	CHECK("what was written over stays so", dcDrawnOverSince(dc, OTHER, OTHER_END, other), 1);
	CHECK("and the one drawn after it good", dcDrawnOverSince(dc, FIRST, END, render), 0);

	// a state of another layout (its video RAM's size isn't where it should be) is refused, and changes nothing
	uint32_t pc = dc->cpu.regs.pc, wrong = 0x12345;
	uint8_t* cpu = (uint8_t*) state + 8;
	memset(cpu, 0xA5, sizeof(dc->cpu));
	memcpy(cpu + sizeof(dc->cpu) + 32 + offsetof(struct Holly, vramMask), &wrong, sizeof(wrong));
	CHECK("another layout's state is refused", dcStateLoad(dc, state, dcStateSize(dc)), 0);
	CHECK("and the machine is as it was", dc->cpu.regs.pc, pc);

	printf("drawntest: %d checks, %d failed\n", checks, failures);
	free(state);
	dcDestroy(dc);
	return failures != 0;
}
