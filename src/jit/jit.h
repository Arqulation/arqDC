/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARQDC_JIT_H
#define ARQDC_JIT_H

#include "dc.h"

// The SH-4 recompiler as the rest of the emulator sees it. It is laid out as arqGBA's is (its
// src/cpu/jit*.c and backends), with the SH-4 in place of the ARM7.

bool jitInit(struct DC*);
void jitDeinit(struct DC*);

// Runs a frame as dcRunFrame() does: compiled code, with the exact CPU around events.
void jitRunLoop(struct DC*);

// Called when guest memory changed under compiled code.
void jitInvalidate(struct DC*, uint32_t address, uint32_t size);
// Called after a write to RAM that the code map flags.
void jitCodeWritten(struct DC*, uint32_t address, int size);
bool jitCovers(struct DC*, uint32_t address);
// Brings the CPU's PC up to date when C code reached from compiled code needs it.
void jitSyncPc(struct DC*);
// The TLB, PTEH or MMUCR written: what compiled code keeps of the MMU's translations goes.
void jitTlbChanged(struct DC* dc);
void jitStateLoaded(struct DC*);  // after a state is loaded
void jitFlush(struct DC*);
// The code memory compiled code takes so far, and (size) all there is.
size_t jitCodeUsed(struct DC*, size_t* size);
// Forgets which code the game rewrites, and starts learning again.
void jitForgetRewrites(struct DC*);
// While dc->idleProbing, receives the exact CPU's data reads and writes, before a write lands.
void jitIdleRead(struct DC*, uint32_t address, int size, uint32_t value);
void jitIdleWrite(struct DC*, uint32_t address, uint32_t value, int size);
// While dc->idleProbing: an access that no idle loop may make (a register in P4, the operand cache's
// RAM).
void jitIdleOther(struct DC*);

#endif
