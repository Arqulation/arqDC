/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The tile accelerator's input (part of holly.inc): the lists of parameters written to its FIFO at
// H'10000000, 32 bytes at a time, by the CPU or the ch2 DMA. For now it follows the lists far enough to
// know where each parameter starts and to raise each list's end-of-list interrupt; the object lists and
// the polygons' parameters it builds in video RAM for the renderer come with the renderer.
//
// The parameters' layout is KallistiOS's (dc/pvr.h: pvr_poly_hdr_t, pvr_poly_ic_hdr_t,
// pvr_poly_mod_hdr_t, pvr_sprite_hdr_t, pvr_mod_hdr_t, and the vertices pvr_vertex_t,
// pvr_vertex_pcm_t, pvr_vertex_tpcm_t, pvr_sprite_txr_t, pvr_modifier_vol_t) and the community's
// notes on which take 64 bytes; Flycast's ta_vtx.cpp is the place to look.
//
// A parameter's first word, the parameter control word: bits 29-31 its type (0 end of list, 1 user
// tile clip, 2 object list set, 4 polygon or modifier volume, 5 sprite, 7 vertex), bit 28 the end of a
// strip, bits 24-26 the list (0 opaque, 1 opaque modifier volumes, 2 translucent, 3 translucent modifier
// volumes, 4 punch-through), and in a polygon's: bit 6 two volumes, bits 4-5 the colour's type (0
// packed, 1 floating, 2 intensity with the face colour, 3 intensity with the previous face colour), bit
// 3 textured, bit 2 offset colour, bit 1 Gouraud, bit 0 16-bit UVs.

enum { TA_LIST_OPAQUE, TA_LIST_OPAQUE_MODIFIER, TA_LIST_TRANSLUCENT, TA_LIST_TRANSLUCENT_MODIFIER, TA_LIST_PUNCH_THROUGH, TA_LIST_NONE = 7 };

static void hollyTaReset(struct Holly* H) {
	H->taList = TA_LIST_NONE;
	H->taSkip = 0;
	H->taVertex64 = false;
	H->taFill = 0;
}

// TA_LIST_INIT starts a scene's lists over (the object list's and the parameters' pointers from their
// bases); TA_LIST_CONT carries on after a list ended, with the pointers where they are.
static void hollyTaInit(struct Holly* H, bool carryOn) {
	H->taList = TA_LIST_NONE;
	H->taSkip = 0;
	if (!carryOn) {
		HOLLY_PVR(H, PVR_TA_NEXT_OPB) = HOLLY_PVR(H, PVR_TA_NEXT_OPB_INIT);
		HOLLY_PVR(H, PVR_TA_ITP_CURRENT) = HOLLY_PVR(H, PVR_TA_ISP_BASE);
	}
}

static void hollyTaParameter(struct Holly* H, const uint32_t* p) {
	static const uint16_t listEnd[5] = { HOLLY_INT_OPAQUE, HOLLY_INT_OPAQUE_MODIFIER, HOLLY_INT_TRANSLUCENT, HOLLY_INT_TRANSLUCENT_MODIFIER, HOLLY_INT_PUNCH_THROUGH };
	if (H->taSkip) {
		--H->taSkip;  // a 64-byte parameter's second half
		return;
	}
	uint32_t pcw = p[0];
	unsigned type = pcw >> 29;
	switch (type) {
	case 0:  // end of list
		if (H->taList < 5) {
			hollyRaise(H, listEnd[H->taList]);
		}
		H->taList = TA_LIST_NONE;
		return;
	case 1:  // user tile clip
	case 2:  // object list set
		return;
	case 4:  // polygon, or a modifier volume in a modifier volume list
	case 5:  // sprite
		if (H->taList == TA_LIST_NONE) {
			H->taList = (pcw >> 24) & 7;
		}
		if (type == 5 || H->taList == TA_LIST_OPAQUE_MODIFIER || H->taList == TA_LIST_TRANSLUCENT_MODIFIER) {
			H->taVertex64 = true;  // a sprite's four corners, a modifier volume's triangle
			return;
		}
		{
			bool volumes = pcw & 0x40, textured = pcw & 8, offset = pcw & 4;
			unsigned colour = (pcw >> 4) & 3;
			// 64 bytes for intensity with the face colour and either a face offset colour (textured with
			// offset) or two volumes; the vertices 64 when textured with floating colour or two volumes
			if (colour == 2 && (volumes || (textured && offset))) {
				H->taSkip = 1;
			}
			H->taVertex64 = textured && (colour == 1 || volumes);
		}
		return;
	case 7:  // vertex
		if (H->taVertex64) {
			H->taSkip = 1;
		}
		return;
	}
	// 3 and 6 aren't parameters: the TA's illegal parameter error (SB_ISTERR bit 4)
	hollyRaise(H, 0x200 | 4);
}

// 32 bytes for the tile accelerator's area at address a: its FIFO (H'10000000-H'107FFFFF, and the copy
// at H'12000000), the YUV converter (H'10800000, not here yet), or the direct paths to texture memory
// (H'11000000 and H'13000000: SB_LMMODE0 and SB_LMMODE1 pick the 64-bit path or the 32-bit one).
static void hollyTaInput(struct Holly* H, uint32_t a, const uint32_t* block) {
	if (a & 0x01000000) {
		bool path32 = HOLLY_SB(H, (a & 0x02000000) ? SB_LMMODE1 : SB_LMMODE0) & 1;
		for (unsigned i = 0; i < 8; ++i) {
			uint32_t offset = (a + 4 * i) & (HOLLY_VRAM_SIZE - 1);
			memcpy(H->vram + (path32 ? hollyVram32(offset) : offset), &block[i], 4);
		}
	} else if (!(a & 0x00800000)) {
		hollyTaParameter(H, block);
	}
}

// The CPU writing the area a word at a time: the FIFO and the YUV converter take 32 bytes together.
static void hollyTaWrite(struct Holly* H, uint32_t a, unsigned size, uint32_t v) {
	if (a & 0x01000000) {
		bool path32 = HOLLY_SB(H, (a & 0x02000000) ? SB_LMMODE1 : SB_LMMODE0) & 1;
		uint32_t offset = a & (HOLLY_VRAM_SIZE - 1);
		memcpy(H->vram + (path32 ? hollyVram32(offset) : offset), &v, size);
		return;
	}
	H->taBlock[H->taFill++] = v;
	if (H->taFill == 8) {
		H->taFill = 0;
		hollyTaInput(H, a & ~31u, H->taBlock);
	}
}
