/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "jit.h"

// Hosts the recompiler has no backend for: the interpreter runs everything, and these are what the
// machine calls.

bool jitInit(struct DC* dc) {
	(void) dc;
	return false;
}

void jitDeinit(struct DC* dc) {
	(void) dc;
}

void jitRunLoop(struct DC* dc) {
	(void) dc;
}

void jitInvalidate(struct DC* dc, uint32_t address, uint32_t size) {
	(void) dc, (void) address, (void) size;
}

void jitCodeWritten(struct DC* dc, uint32_t address, int size) {
	(void) dc, (void) address, (void) size;
}

bool jitCovers(struct DC* dc, uint32_t address) {
	(void) dc, (void) address;
	return false;
}

void jitSyncPc(struct DC* dc) {
	(void) dc;
}

void jitStateLoaded(struct DC* dc) {
	(void) dc;
}

uint32_t jitFaultKey(struct DC* dc) {
	(void) dc;
	return 0;
}

void jitTlbChanged(struct DC* dc) {
	(void) dc;
}

void jitFlush(struct DC* dc) {
	(void) dc;
}

size_t jitCodeUsed(struct DC* dc, size_t* size) {
	(void) dc;
	if (size) {
		*size = 0;
	}
	return 0;
}

void jitForgetRewrites(struct DC* dc) {
	(void) dc;
}

void jitIdleRead(struct DC* dc, uint32_t address, int size, uint32_t value) {
	(void) dc, (void) address, (void) size, (void) value;
}

void jitIdleWrite(struct DC* dc, uint32_t address, uint32_t value, int size) {
	(void) dc, (void) address, (void) value, (void) size;
}

void jitIdleOther(struct DC* dc) {
	(void) dc;
}
