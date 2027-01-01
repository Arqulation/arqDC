/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// Memory mapped where the host can give it large pages (2 MB, on Linux when asked to), so that few
// entries of the processor's page tables cover the compiled code and the machine's memory.
#ifndef ARQDC_PAGES_H
#define ARQDC_PAGES_H

#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include "codemem.h"

#define LARGE_PAGE ((size_t) 2 << 20)

// Maps size bytes (a multiple of the host's page) of private memory, from a large page's boundary;
// NULL if it can't. PROT_NONE takes the addresses alone.
static inline uint8_t* mapAligned(size_t size, int prot) {
	int flags = MAP_PRIVATE | MAP_ANONYMOUS | (prot == PROT_NONE ? MAP_NORESERVE : 0);
	if (prot & PROT_EXEC) {
		flags = CODEMEM_FLAGS;
	}
	uint8_t* map = mmap(NULL, size + LARGE_PAGE, prot, flags, -1, 0);
	if (map == MAP_FAILED) {
		return NULL;
	}
	size_t before = (LARGE_PAGE - (uintptr_t) map % LARGE_PAGE) % LARGE_PAGE;
	if (before) {
		munmap(map, before);
	}
	munmap(map + before + size, LARGE_PAGE - before);
	return map + before;
}

// Asks for large pages, which the host may not have: then nothing changes.
static inline void askLargePages(void* map, size_t size) {
#ifdef MADV_HUGEPAGE
	madvise(map, size, MADV_HUGEPAGE);
#else
	(void) map;
	(void) size;
#endif
}

#endif
