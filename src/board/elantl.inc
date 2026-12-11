/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The Elan's transform and lighting: what its commands set, and its polygons (ICH lists) made into the
// tile accelerator's. Not here yet: the state is kept, the polygons dropped.

static void elanTlReset(struct DC* dc) {
	struct Elan* E = &dc->board.elan;
	E->instance = E->gmp = E->lightModel = ELAN_NONE;
	for (unsigned i = 0; i < 16; ++i) {
		E->lights[i] = ELAN_NONE;
	}
}

static void elanTlProjection(struct DC* dc, uint32_t at, const uint32_t* w) {
	struct Elan* E = &dc->board.elan;
	memcpy(E->projection, &w[2], sizeof(E->projection));
	(void) at;
}

static void elanTlInstance(struct DC* dc, uint32_t at) {
	dc->board.elan.instance = at;
}

static void elanTlLight(struct DC* dc, uint32_t at, const uint32_t* w) {
	struct Elan* E = &dc->board.elan;
	if (at == HOLLY_TA_NONE) {
		return;
	}
	if (w[1] & 0x10) {
		E->lightModel = at;
	} else {
		E->lights[w[1] & 15] = at;
	}
}

static void elanTlGmp(struct DC* dc, uint32_t at) {
	dc->board.elan.gmp = at;
}

static void elanTlModel(struct DC* dc, const uint32_t* w, bool begin) {
	struct Elan* E = &dc->board.elan;
	E->inModel = begin;
	E->modelPcw = begin ? w[0] : 0;
	E->modelParam = begin ? w[1] : 0;
	E->modelTsp = begin ? w[2] : 0;
}

static void elanTlPolygon(struct DC* dc, uint32_t at, const uint32_t* w, unsigned size, uint32_t count) {
	(void) dc, (void) at, (void) w, (void) size, (void) count;
}
