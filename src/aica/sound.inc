/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The AICA's sound (aica.h), a sample at a time at 44.1 kHz: the 64 slots (their pitch, their data:
// 16- and 8-bit PCM, ADPCM or noise, their loop, their AEG, FEG and filter, their LFO), the DSP, and the
// mixer. aica.inc includes this; AICA_CDDA(A, clock, lr) is the machine's, giving the drive's CD-DA
// sample at that clock (left and right; 0 when it isn't playing).
//
// From Sega's AICA manual (Ver. 1.00): the registers and what they do, the tables of rates and their
// times, the LFO's frequencies and depths, the levels, the ADPCM coding and the DSP's block diagram.
// What the manual's copy doesn't give (the attack's curve, the filter's form, the LFO's waves, where the
// DSP's fields sit in its 64 bits, the sound memory's floating format) docs/OPEN.md 23 says, with how
// arqDC takes each.

// A slot's registers, at H'80 a slot (the manual's names; the bits as the map gives them, but for TL,
// ISEL and IMXL: docs/OPEN.md 23)
enum {
	AICA_SLOT_PLAY = 0x00,   // KYONEX 15, KYONB 14, SSCTL 10, LPCTL 9, PCMS 7-8, SA's bits 16-22 in 0-6
	AICA_SLOT_SA = 0x04,     // SA's bits 0-15
	AICA_SLOT_LSA = 0x08,
	AICA_SLOT_LEA = 0x0C,
	AICA_SLOT_RATES = 0x10,  // D2R 11-15, D1R 6-10, AR 0-4
	AICA_SLOT_LEVEL = 0x14,  // LPSLNK 14, KRS 10-13, DL 5-9, RR 0-4
	AICA_SLOT_PITCH = 0x18,  // OCT 11-14, FNS 0-9
	AICA_SLOT_LFO = 0x1C,    // LFORE 15, LFOF 10-14, PLFOWS 8-9, PLFOS 5-7, ALFOWS 3-4, ALFOS 0-2
	AICA_SLOT_SEND = 0x20,   // IMXL 4-7, ISEL 0-3
	AICA_SLOT_DIRECT = 0x24, // DISDL 8-11, DIPAN 0-4
	AICA_SLOT_TL = 0x28,     // TL 8-15, VOFF 6, LPOFF 5, Q 0-4
	AICA_SLOT_FLV = 0x2C,    // FLV0-FLV4, a word each
	AICA_SLOT_FRATES1 = 0x40, // FAR 8-12, FD1R 0-4
	AICA_SLOT_FRATES2 = 0x44, // FD2R 8-12, FRR 0-4
};
// H'28's two switches, which the manual's map leaves out (docs/OPEN.md 23): LPOFF takes the filter
// out of the slot's path, VOFF its attenuation (the AEG, TL and the ALFO)
enum { AICA_TL_LPOFF = 0x20, AICA_TL_VOFF = 0x40 };

// The common registers the sound reads
enum {
	AICA_EFFECT = 0x2000,   // 18 words: EFSDL 8-11, EFPAN 0-4, for EFREG 0-15 and EXTS 0-1
	AICA_MASTER = 0x2800,   // MONO 15, MVOL 0-3
	AICA_RING = 0x2804,     // RBL 13-14, RBP (its address's bits 11-22) 0-11
	AICA_MONITOR = 0x280C,  // AFSET 14, MSLC 8-13
	AICA_STATUS = 0x2810,   // read: LP 15, SGC 13-14, EG 0-12, of the slot MSLC picks
	AICA_POSITION = 0x2814, // read: CA, the slot's sample
	AICA_COEF = 0x3000,     // 128 words, COEF in bits 3-15
	AICA_MADRS = 0x3200,    // 64 words
	AICA_MPRO = 0x3400,     // 128 steps of four words, bits 48-63 first
	AICA_TEMP = 0x4000,     // 128 of two words: bits 0-7, then 8-23
	AICA_MEMS = 0x4400,     // 32 of two words
	AICA_MIXS = 0x4500,     // 16 of two words: bits 0-3, then 4-19
	AICA_EFREG = 0x4580,    // 16 words
	AICA_EXTS = 0x45C0,     // 2 words
	AICA_DSP_END = 0x45C8,
};

enum { AICA_ATTACK, AICA_DECAY1, AICA_DECAY2, AICA_RELEASE };

// The AEG's silence, with its fraction; an attenuation that silences
#define AICA_EG_MAX (0x3FFu << 20)
#define AICA_MUTE 0x400u

// ---- The tables

// The manual's AEG transition times by effective rate: attack from -96 dB to 0 dB in 1/100 ms, decay
// and release from 0 dB to -96 dB in 1/10 ms (the FEG's rates take the second). 0 and 1 never move; an
// attack at 62 and 63 is at once.
static const uint32_t aicaAttackTime[64] = {
	0, 0, 810000, 690000, 600000, 480000, 400000, 340000, 300000, 240000, 200000, 170000, 150000, 120000,
	100000, 86000, 76000, 60000, 50000, 43000, 38000, 30000, 25000, 22000, 19000, 15000, 13000, 11000,
	9500, 7600, 6300, 5500, 4700, 3800, 3100, 2700, 2400, 1900, 1500, 1300, 1200, 940, 790, 680, 600,
	470, 380, 340, 300, 240, 200, 180, 160, 130, 110, 93, 85, 65, 53, 44, 40, 35, 0, 0,
};
static const uint32_t aicaDecayTime[64] = {
	0, 0, 1182000, 1013000, 886000, 709000, 591000, 507000, 443000, 355000, 296000, 253000, 222000,
	177000, 148000, 127000, 111000, 89000, 74000, 63000, 55000, 44000, 37000, 32000, 28000, 22000, 18000,
	16000, 14000, 11000, 9200, 7900, 6900, 5500, 4600, 3900, 3400, 2700, 2300, 2000, 1700, 1400, 1100,
	980, 850, 680, 570, 490, 430, 340, 280, 250, 220, 180, 140, 120, 110, 85, 71, 61, 54, 43, 36, 31,
};
// The LFO's frequencies by LFOF, in 1/100 Hz
static const uint32_t aicaLfoHz[32] = {
	17, 19, 23, 27, 34, 39, 45, 55, 68, 78, 92, 110, 139, 160, 187, 227,
	287, 331, 392, 479, 615, 718, 860, 1080, 1440, 1720, 2150, 2870, 4310, 5740, 8610, 17230,
};
// ADPCM: the quantized width's change by the code's lower three bits, in 1/256 (the manual's Table 2)
static const uint16_t aicaAdpcmScale[8] = { 230, 230, 230, 230, 307, 409, 512, 614 };

// From those, a sample's steps: the AEG's decay (its 10 bits with 20 of fraction), the attack's factor
// (in 1/2^32, docs/OPEN.md 23), the FEG's (its 13 bits with 16 of fraction), the LFO's phase; and a
// level's gain, 2^(-n/64) in 1/65536 (an attenuation step being 3/32 dB, 64 of them 6 dB).
static uint32_t aicaDecayStep[64], aicaAttackStep[64], aicaFegStep[64], aicaLfoStep[32];
static uint32_t aicaGain[64];
// The filter's feedback by Q: its gain (0.75 Q - 3 dB) as 1 - 1/gain, in 1/4096 (0 at Q 4)
static int32_t aicaFeedback[32];
static bool aicaTablesMade;

static void aicaMakeTables(void) {
	if (aicaTablesMade) {
		return;
	}
	for (unsigned r = 0; r < 64; ++r) {
		double decay = aicaDecayTime[r] * 4.41;  // samples: 1/10 ms at 44.1 kHz
		aicaDecayStep[r] = decay > 0 ? (uint32_t) (1023.0 * (1 << 20) / decay + 0.5) : 0;
		aicaFegStep[r] = decay > 0 ? (uint32_t) (8191.0 * (1 << 16) / decay + 0.5) : 0;
		double attack = aicaAttackTime[r] * 0.441;  // 1/100 ms
		double k = attack > 0 ? log(1024.0) / attack : 0;
		aicaAttackStep[r] = k >= 1 ? 0xFFFFFFFFu : (uint32_t) (k * 4294967296.0);
	}
	for (unsigned f = 0; f < 32; ++f) {
		aicaLfoStep[f] = (uint32_t) (aicaLfoHz[f] / 4410000.0 * 4294967296.0 + 0.5);
	}
	for (unsigned i = 0; i < 64; ++i) {
		aicaGain[i] = (uint32_t) (65536.0 * pow(2.0, -(double) i / 64) + 0.5);
	}
	for (unsigned q = 0; q < 32; ++q) {
		double gain = pow(10.0, (0.75 * q - 3) / 20);
		aicaFeedback[q] = (int32_t) lround((1 - 1 / gain) * 4096);
	}
	aicaTablesMade = true;
}

// The gain of an attenuation (in AEG steps): 65536 for none, 0 for silence
static inline uint32_t aicaGainOf(uint32_t att) {
	return att >= 0x3FF ? 0 : aicaGain[att & 63] >> (att >> 6);
}

// A send level (DISDL, IMXL, EFSDL, MVOL) as an attenuation: 0 silences, then -42 dB up to 0 dB at
// H'F, 3 dB a step
static inline uint32_t aicaLevelAtt(unsigned level) {
	return level ? 32 * (15 - level) : AICA_MUTE;
}

// A pan (DIPAN, EFPAN) as the attenuation of each side: H'0-H'F take 3 dB a step from the left
// (H'F silencing it), H'10-H'1F from the right
static inline void aicaPanAtt(unsigned pan, bool mono, uint32_t* left, uint32_t* right) {
	unsigned n = pan & 15;
	uint32_t att = mono ? 0 : n == 15 ? AICA_MUTE : 32 * n;
	*left = pan & 0x10 ? 0 : att;
	*right = pan & 0x10 ? att : 0;
}

static inline int32_t aicaClamp(int32_t v, int32_t low, int32_t high) {
	return v < low ? low : v > high ? high : v;
}

// A value of bits bits, sign extended
static inline int32_t aicaSigned(uint32_t v, unsigned bits) {
	return (int32_t) (v << (32 - bits)) >> (32 - bits);
}

static inline uint32_t aicaRandom(struct AICA* A) {
	uint32_t x = A->noise;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	return A->noise = x;
}

static inline unsigned aicaSlotReg(const struct AICA* A, unsigned s, unsigned r) {
	return aicaReg(A, s * 0x80 + r) & 0xFFFF;
}

// ---- Keys

// A rate register's effective rate: (KRS + OCT) x 2 + FNS's bit 9 + rate x 2, from 0 to 63; KRS H'F
// scales nothing, and a rate of 0 stays 0 (docs/OPEN.md 23).
static unsigned aicaRate(const struct AICA* A, unsigned s, unsigned rate) {
	if (!rate) {
		return 0;
	}
	unsigned krs = aicaSlotReg(A, s, AICA_SLOT_LEVEL) >> 10 & 15, pitch = aicaSlotReg(A, s, AICA_SLOT_PITCH);
	int r = 2 * (int) rate;
	if (krs != 15) {
		r += 2 * ((int) krs + aicaSigned(pitch >> 11, 4)) + (int) (pitch >> 9 & 1);
	}
	return (unsigned) aicaClamp(r, 0, 63);
}

static void aicaKeyOn(struct AICA* A, unsigned s) {
	struct AicaSlot* S = &A->slot[s];
	++A->keyOns;
	S->keyed = S->sounding = true;
	S->looped = false;
	S->position = S->fraction = 0;
	S->decoded = UINT32_MAX;
	S->adpcm = S->adpcmPrevious = 0;
	S->adpcmStep = 127;
	S->filter[0] = S->filter[1] = 0;
	S->aegPhase = S->fegPhase = AICA_ATTACK;
	S->aeg = AICA_EG_MAX;
	S->feg = (aicaSlotReg(A, s, AICA_SLOT_FLV) & 0x1FFF) << 16;
}

static void aicaKeyOff(struct AICA* A, unsigned s) {
	struct AicaSlot* S = &A->slot[s];
	S->keyed = false;
	S->aegPhase = S->fegPhase = AICA_RELEASE;
}

// KYONEX written as 1: every slot keyed on whose KYONB is set and isn't on, keyed off whose isn't and is
static void aicaKeys(struct AICA* A) {
	for (unsigned s = 0; s < AICA_SLOTS; ++s) {
		bool kyonb = aicaSlotReg(A, s, AICA_SLOT_PLAY) >> 14 & 1;
		if (kyonb && !A->slot[s].keyed) {
			aicaKeyOn(A, s);
		} else if (!kyonb && A->slot[s].keyed) {
			aicaKeyOff(A, s);
		}
	}
}

// ---- A slot's sample

// ADPCM decoded on to the sample target: each 4-bit code (the lower nibble of a byte first) moves the
// sample by (1 - 2 L4) (L3 + L2/2 + L1/4 + 1/8) times the quantized width, which then changes by Table
// 2's factor and stays within 127 and 24576.
static void aicaAdpcmTo(struct AICA* A, struct AicaSlot* S, uint32_t sa, uint32_t target) {
	while (S->decoded == UINT32_MAX || S->decoded < target) {
		uint32_t k = ++S->decoded;
		uint8_t byte = A->ram[(sa + (k >> 1)) & A->ramMask];
		unsigned code = k & 1 ? byte >> 4 : byte & 15;
		int32_t move = (int32_t) ((2 * (code & 7) + 1) * (uint32_t) S->adpcmStep) >> 3;
		S->adpcmPrevious = S->adpcm;
		S->adpcm = aicaClamp(S->adpcm + (code & 8 ? -move : move), -32768, 32767);
		S->adpcmStep = aicaClamp(S->adpcmStep * aicaAdpcmScale[code & 7] >> 8, 127, 24576);
	}
}

// A PCM sample: 16 bits at SA + 2i, or 8 at SA + i (as 16)
static inline int32_t aicaPcm(const struct AICA* A, uint32_t sa, unsigned pcms, uint32_t i) {
	if (pcms == 0) {
		uint32_t a = (sa & ~1u) + 2 * i;
		return (int16_t) (A->ram[a & A->ramMask] | A->ram[(a + 1) & A->ramMask] << 8);
	}
	return (int8_t) A->ram[(sa + i) & A->ramMask] * 256;
}

// The LFO's waves at step p (0-255): ALFO from 0 (0 dB) to 255 (its depth), PLFO from -128 to 127.
// The manual's figures of their shapes aren't in its copy: saw, square, triangle and noise
// (docs/OPEN.md 23).
static inline unsigned aicaAlfo(unsigned wave, unsigned p, uint8_t noise) {
	switch (wave) {
	case 0: return p;
	case 1: return p < 128 ? 0 : 255;
	case 2: return p < 128 ? 2 * p : 2 * (255 - p) + 1;
	}
	return noise;
}

static inline int aicaPlfo(unsigned wave, unsigned p, uint8_t noise) {
	switch (wave) {
	case 0: return (int8_t) p;
	case 1: return p < 128 ? 127 : -128;
	case 2: return p < 64 ? 2 * (int) p : p < 192 ? 255 - 2 * (int) p : 2 * (int) p - 512;
	}
	return (int8_t) noise;
}

// The AEG a sample on: the attack toward 0 dB (on to decay 1 there, or with LPSLNK where the data
// passes the loop's start), decay 1 to DL, decay 2 to silence, the release to silence and the slot's end
static void aicaAeg(struct AICA* A, unsigned s, struct AicaSlot* S) {
	unsigned rates = aicaSlotReg(A, s, AICA_SLOT_RATES), level = aicaSlotReg(A, s, AICA_SLOT_LEVEL);
	switch (S->aegPhase) {
	case AICA_ATTACK: {
		unsigned r = aicaRate(A, s, rates & 31);
		if (r >= 62) {
			S->aeg = 0;
		} else if (r >= 2) {
			uint32_t fall = (uint32_t) (((uint64_t) S->aeg + (1u << 20)) * aicaAttackStep[r] >> 32);
			S->aeg = fall >= S->aeg ? 0 : S->aeg - fall;
		}
		bool link = level >> 14 & 1;
		if (link ? S->position >= aicaSlotReg(A, s, AICA_SLOT_LSA) : S->aeg == 0) {
			S->aegPhase = AICA_DECAY1;
		}
		break;
	}
	case AICA_DECAY1:
		S->aeg += aicaDecayStep[aicaRate(A, s, rates >> 6 & 31)];
		if (S->aeg >= AICA_EG_MAX) {
			S->aeg = AICA_EG_MAX;
		}
		if (S->aeg >> 20 >= (level >> 5 & 31) << 5) {
			S->aegPhase = AICA_DECAY2;
		}
		break;
	case AICA_DECAY2:
		S->aeg += aicaDecayStep[aicaRate(A, s, rates >> 11 & 31)];
		if (S->aeg >= AICA_EG_MAX) {
			S->aeg = AICA_EG_MAX;
		}
		break;
	default:
		S->aeg += aicaDecayStep[aicaRate(A, s, level & 31)];
		if (S->aeg >= AICA_EG_MAX) {
			S->aeg = AICA_EG_MAX;
			S->sounding = false;
		}
		break;
	}
}

// The FEG a sample on: from FLV0 to FLV1 at FAR, to FLV2 at FD1R, to FLV3 at FD2R, and from key off to
// FLV4 at FRR, a phase moving on when it gets there; a rate's time is the whole range's
// (docs/OPEN.md 23).
static void aicaFeg(struct AICA* A, unsigned s, struct AicaSlot* S) {
	unsigned r1 = aicaSlotReg(A, s, AICA_SLOT_FRATES1), r2 = aicaSlotReg(A, s, AICA_SLOT_FRATES2);
	static const uint8_t targetOf[4] = { 1, 2, 3, 4 };
	unsigned rate = S->fegPhase == AICA_ATTACK ? r1 >> 8 : S->fegPhase == AICA_DECAY1 ? r1 : S->fegPhase == AICA_DECAY2 ? r2 >> 8 : r2;
	uint32_t target = (aicaSlotReg(A, s, AICA_SLOT_FLV + 4 * targetOf[S->fegPhase]) & 0x1FFF) << 16;
	uint32_t step = aicaFegStep[aicaRate(A, s, rate & 31)];
	if (S->feg < target) {
		S->feg = target - S->feg <= step ? target : S->feg + step;
	} else if (S->feg > target) {
		S->feg = S->feg - target <= step ? target : S->feg - step;
	}
	if (S->feg == target && S->fegPhase < AICA_DECAY2) {
		++S->fegPhase;
	}
}

// The filter: two stages of a low pass, the first fed back by Q's resonance; through (the output
// the input) at a cutoff of H'1FFF and a Q of 4 (0 dB). The form is arqDC's (docs/OPEN.md 23).
static int32_t aicaFilter(struct AicaSlot* S, int32_t x, unsigned q) {
	int32_t f = (int32_t) (S->feg >> 16) + 1;  // 1 to 8192: the cutoff, in 1/8192
	int32_t r = aicaFeedback[q], a = S->filter[0], b = S->filter[1];
	a += (int32_t) (((int64_t) (x - a) * 4096 + (int64_t) (a - b) * r) * f >> 25);
	b += (int32_t) ((int64_t) (a - b) * f >> 13);
	S->filter[0] = aicaClamp(a, -0x200000, 0x1FFFFF);
	S->filter[1] = aicaClamp(b, -0x200000, 0x1FFFFF);
	return aicaClamp(S->filter[1], -32768, 32767);
}

// A slot's sample: its data at the place it has got to (the next sample's share by the fraction
// between them), filtered, at its level; sent to the mix (left, right) and to the DSP's MIXS. Then the
// slot moves on a sample: its place by the pitch, its LFO and its envelopes.
static void aicaSlotSample(struct AICA* A, unsigned s, int32_t* left, int32_t* right, bool mono) {
	struct AicaSlot* S = &A->slot[s];
	unsigned play = aicaSlotReg(A, s, AICA_SLOT_PLAY), pcms = play >> 7 & 3, lfo = aicaSlotReg(A, s, AICA_SLOT_LFO);
	uint32_t sa = ((play & 0x7F) << 16 | aicaSlotReg(A, s, AICA_SLOT_SA)) & A->ramMask;
	uint32_t lsa = aicaSlotReg(A, s, AICA_SLOT_LSA), lea = aicaSlotReg(A, s, AICA_SLOT_LEA);

	// the LFO: its phase (held at 0 while LFORE is set), a new noise value at each step
	unsigned before = S->lfo >> 24;
	S->lfo = lfo >> 15 ? 0 : S->lfo + aicaLfoStep[lfo >> 10 & 31];
	if (S->lfo >> 24 != before) {
		S->lfoNoise = (uint8_t) (aicaRandom(A) >> 24);
	}
	unsigned p = S->lfo >> 24;

	// the data
	int32_t x;
	if (play >> 10 & 1) {
		x = (int16_t) (aicaRandom(A) >> 16);
	} else if (pcms >= 2) {
		// ADPCM; PCMS 3, the manual's "use prohibited", is what the BIOS streams its boot sound with,
		// played the same way (docs/OPEN.md 23)
		aicaAdpcmTo(A, S, sa, S->position + 1);
		x = S->adpcmPrevious + (int32_t) ((int64_t) (S->adpcm - S->adpcmPrevious) * (S->fraction >> 4) >> 14);
	} else {
		int32_t a = aicaPcm(A, sa, pcms, S->position), b = aicaPcm(A, sa, pcms, S->position + 1);
		x = a + (int32_t) ((int64_t) (b - a) * (S->fraction >> 4) >> 14);
	}

	// filtered, unless LPOFF turns the filter off or it lets everything through (its stages then
	// holding the input)
	unsigned tl = aicaSlotReg(A, s, AICA_SLOT_TL), q = tl & 31;
	if (!(tl & AICA_TL_LPOFF) && (q != 4 || S->feg < (0x1FFFu << 16))) {
		x = aicaFilter(S, x, q);
	} else {
		S->filter[0] = S->filter[1] = x;
	}

	// the level: the AEG, TL (3/8 dB a step) and the ALFO, none of them with VOFF; then each send's
	uint32_t att = 0;
	unsigned alfos = lfo & 7;
	if (!(tl & AICA_TL_VOFF)) {
		att = (S->aeg >> 20) + 4 * (tl >> 8);
		if (alfos) {
			att += (aicaAlfo(lfo >> 3 & 3, p, S->lfoNoise) << alfos) >> 7;
		}
	}
	if (att < 0x3FF) {
		unsigned direct = aicaSlotReg(A, s, AICA_SLOT_DIRECT), send = aicaSlotReg(A, s, AICA_SLOT_SEND);
		uint32_t level = att + aicaLevelAtt(direct >> 8 & 15), panLeft, panRight;
		aicaPanAtt(direct & 31, mono, &panLeft, &panRight);
		*left += x * (int32_t) aicaGainOf(level + panLeft) >> 16;
		*right += x * (int32_t) aicaGainOf(level + panRight) >> 16;
		uint32_t mix = att + aicaLevelAtt(send >> 4 & 15);
		if (mix < 0x3FF) {
			A->dsp.mixsNext[send & 15] += x * (int32_t) aicaGainOf(mix) >> 12;
		}
	}

	// on: the pitch, 2^OCT (1024 + FNS) / 1024 samples a sample (ADPCM's OCT no more than 1), with the
	// PLFO's share
	unsigned pitch = aicaSlotReg(A, s, AICA_SLOT_PITCH);
	int oct = aicaSigned(pitch >> 11, 4);
	if (pcms >= 2 && oct > 1) {
		oct = 1;
	}
	uint64_t step = (uint64_t) (1024 + (pitch & 0x3FF)) << (oct + 8);
	unsigned plfos = lfo >> 5 & 7;
	if (plfos) {
		// at most 1/8 either way at PLFOS 7, half that a step down (the manual's -231 to +202 cents)
		step = (uint64_t) ((int64_t) step + ((int64_t) step * aicaPlfo(lfo >> 8 & 3, p, S->lfoNoise) >> (17 - plfos)));
	}
	uint64_t moved = S->fraction + step;
	S->fraction = (uint32_t) moved & 0x3FFFF;
	uint32_t position = S->position + (uint32_t) (moved >> 18);
	if (position >= lea) {
		// the loop's end: with the loop on, back by its length (LEA's sample is LSA's, so the ADPCM
		// decoder goes on from it as if from LSA's); with it off, the slot's end
		S->looped = true;
		if (!(play >> 9 & 1) || lea <= lsa) {
			S->sounding = false;
			S->position = lea;
			return;
		}
		if (pcms >= 2) {
			aicaAdpcmTo(A, S, sa, lea);
			S->decoded = lsa;
		}
		position = lsa + (position - lea) % (lea - lsa);
	}
	S->position = position;
	aicaAeg(A, s, S);
	aicaFeg(A, s, S);
}

// ---- The DSP

// Its program's 64 bits, four words of 16 (bits 48-63 first), as arqDC takes them (docs/OPEN.md 23):
//   48-63: TRA 56-62, TWT 55, TWA 48-54
//   32-47: XSEL 47, YSEL 45-46, IRA 39-44, IWT 38, IWA 33-37
//   16-31: TABLE 31, MWT 30, MRD 29, EWT 28, EWA 24-27, ADRL 23, FRCL 22, SHFT 20-21, YRL 19, NEGB 18,
//          ZERO 17, BSEL 16
//    0-15: NOFL 15, MASA 9-14, ADREB 8, NXADR 7
static void aicaDspDecode(struct AICA* A) {
	struct AicaDsp* D = &A->dsp;
	D->steps = 0;
	for (unsigned i = 0; i < AICA_DSP_STEPS; ++i) {
		uint32_t base = AICA_MPRO + 16 * i;
		unsigned w0 = aicaReg(A, base) & 0xFFFF, w1 = aicaReg(A, base + 4) & 0xFFFF;
		unsigned w2 = aicaReg(A, base + 8) & 0xFFFF, w3 = aicaReg(A, base + 12) & 0xFFFF;
		struct AicaDspStep* p = &D->step[i];
		p->tra = w0 >> 8 & 0x7F;
		p->twt = w0 >> 7 & 1;
		p->twa = w0 & 0x7F;
		p->xsel = w1 >> 15 & 1;
		p->ysel = w1 >> 13 & 3;
		p->ira = w1 >> 7 & 0x3F;
		p->iwt = w1 >> 6 & 1;
		p->iwa = w1 >> 1 & 0x1F;
		p->table = w2 >> 15 & 1;
		p->mwt = w2 >> 14 & 1;
		p->mrd = w2 >> 13 & 1;
		p->ewt = w2 >> 12 & 1;
		p->ewa = w2 >> 8 & 15;
		p->adrl = w2 >> 7 & 1;
		p->frcl = w2 >> 6 & 1;
		p->shift = w2 >> 4 & 3;
		p->yrl = w2 >> 3 & 1;
		p->negb = w2 >> 2 & 1;
		p->zero = w2 >> 1 & 1;
		p->bsel = w2 & 1;
		p->nofl = w3 >> 15 & 1;
		p->masa = w3 >> 9 & 0x3F;
		p->adreb = w3 >> 8 & 1;
		p->nxadr = w3 >> 7 & 1;
		if (w0 | w1 | w2 | w3) {
			D->steps = (uint8_t) (i + 1);
		}
	}
	D->changed = false;
	AICA_DSP_DECODED(A);
}

// The sound memory's 16-bit floating format, to and from 24 bits: a sign, a 4-bit exponent (the bits
// after the sign that repeat it, up to 12) and the 11 bits after the first that doesn't (or, at 12, the
// lowest 11). docs/OPEN.md 23.
static uint16_t aicaDspPack(int32_t v) {
	uint32_t u = (uint32_t) v & 0xFFFFFF, sign = u >> 23;
	unsigned e = 0;
	while (e < 12 && (u >> (22 - e) & 1) == sign) {
		++e;
	}
	uint32_t m = e < 12 ? (u << e) >> 11 & 0x7FF : u & 0x7FF;
	return (uint16_t) (sign << 15 | e << 11 | m);
}

static int32_t aicaDspUnpack(uint16_t f) {
	uint32_t sign = f >> 15, e = f >> 11 & 15, m = f & 0x7FF;
	if (e >= 12) {
		return aicaSigned((sign ? 0xFFF800u : 0) | m, 24);
	}
	return aicaSigned(sign << 23 | (sign ^ 1) << 22 | m << 11, 24) >> e;
}

// The shifter, on the accumulator of the step before: x1 or x2, held to 24 bits (SHFT 0 and 1) or not
// (2 and 3)
static inline int32_t aicaDspShift(int32_t acc, unsigned shift) {
	int32_t v = shift == 1 || shift == 2 ? acc * 2 : acc;
	return shift < 2 ? aicaClamp(v, -0x800000, 0x7FFFFF) : aicaSigned((uint32_t) v, 24);
}

// The program run for a sample: each step reads INPUTS (MEMS, MIXS or EXTS), TEMP and the coefficient,
// multiplies X by Y (24 by 13 bits, the product's upper part) and adds B for the next step; the shifter
// gives the step before's result to TEMP, EFREG, FRC_REG and the sound memory. Memory steps are the odd
// ones; a read reaches MEMS through IWT two steps on. Steps after the last that does anything are one
// step's work: none of them writes, and only the last's accumulator is left for the next sample.
static void aicaDspRun(struct AICA* A) {
	struct AicaDsp* D = &A->dsp;
	if (AICA_NO_EFFECTS(A)) {
		memset(D->efreg, 0, sizeof(D->efreg));
		return;
	}
	if (D->changed) {
		aicaDspDecode(A);
	}
	if (!D->steps) {
		return;
	}
	uint32_t ring = aicaReg(A, AICA_RING), ringMask = (0x2000u << (ring >> 13 & 3)) - 1, base = (ring & 0xFFF) << 11;
	for (unsigned i = AICA_DSP_RUN(A, ringMask, base) ? D->steps : 0; i < D->steps; ++i) {
		const struct AicaDspStep* p = &D->step[i];
		if (i >= D->readAt) {
			D->readData = D->readNext;
			D->readAt = 0xFF;
		}
		int32_t inputs = p->ira < 0x20 ? D->mems[p->ira] : p->ira < 0x30 ? aicaSigned((uint32_t) D->mixs[p->ira - 0x20], 20) * 16
			: p->ira < 0x32 ? D->exts[p->ira - 0x30] * 256 : 0;
		if (p->iwt) {
			D->mems[p->iwa] = D->readData;
		}
		int32_t temp = D->temp[(p->tra + D->mdec) & 0x7F];
		int32_t b = p->zero ? 0 : p->bsel ? D->acc : temp;
		if (p->negb) {
			b = -b;
		}
		int32_t x = p->xsel ? inputs : temp, y;
		switch (p->ysel) {
		case 0: y = aicaSigned(D->frcReg, 13); break;
		case 1: y = (int16_t) aicaReg(A, AICA_COEF + 4 * i) >> 3; break;
		case 2: y = D->yReg >> 11; break;
		default: y = D->yReg >> 4 & 0xFFF; break;
		}
		if (p->yrl) {
			D->yReg = inputs;
		}
		int32_t shifted = aicaDspShift(D->acc, p->shift);
		int32_t next = aicaSigned((uint32_t) ((int32_t) ((int64_t) x * y >> 12) + b), 26);
		if (p->twt) {
			D->temp[(p->twa + D->mdec) & 0x7F] = shifted;
		}
		if (p->frcl) {
			D->frcReg = (uint16_t) (p->shift == 3 ? shifted & 0xFFF : shifted >> 11 & 0x1FFF);
		}
		if ((i & 1) && (p->mrd || p->mwt)) {
			uint32_t address = (aicaReg(A, AICA_MADRS + 4 * p->masa) & 0xFFFF) + (p->adreb ? D->adrsReg : 0) + p->nxadr;
			address = p->table ? address & 0xFFFF : (address + D->mdec) & ringMask;
			uint32_t at = (base + 2 * address) & (A->ramMask & ~1u);
			if (p->mrd) {
				uint16_t v = (uint16_t) (A->ram[at] | A->ram[at + 1] << 8);
				D->readNext = p->nofl ? (int16_t) v * 256 : aicaDspUnpack(v);
				D->readAt = (uint8_t) (i + 2);
			}
			if (p->mwt) {
				uint16_t v = p->nofl ? (uint16_t) (shifted >> 8) : aicaDspPack(shifted);
				AICA_RAM_WRITTEN(A, at, 2);
				A->ram[at] = (uint8_t) v;
				A->ram[at + 1] = (uint8_t) (v >> 8);
			}
		}
		if (p->adrl) {
			D->adrsReg = (uint16_t) (p->shift == 3 ? shifted >> 12 & 0xFFF : inputs >> 16 & 0xFFF);
		}
		if (p->ewt) {
			D->efreg[p->ewa] = (int16_t) (shifted >> 8);
		}
		D->acc = next;
	}
	if (D->steps < AICA_DSP_STEPS) {
		int32_t temp = D->temp[D->mdec & 0x7F];
		D->acc = aicaSigned((uint32_t) ((int32_t) ((int64_t) temp * D->frcReg >> 12) + temp), 26);
	}
	if (D->readAt != 0xFF) {
		D->readData = D->readNext;
		D->readAt = 0xFF;
	}
}

// ---- The sample

// A sample made: the slots sounding, the DSP (on MIXS as the slots left it the sample before), EFREG
// and EXTS at their levels, the master volume; kept for the frontend.
static void aicaSound(struct AICA* A, uint64_t clock) {
	struct AicaDsp* D = &A->dsp;
	uint32_t master = aicaReg(A, AICA_MASTER);
	bool mono = master >> 15 & 1;
	int32_t left = 0, right = 0;
	for (unsigned s = 0; s < AICA_SLOTS; ++s) {
		if (A->slot[s].sounding) {
			aicaSlotSample(A, s, &left, &right, mono);
		}
	}
	int16_t external[2];
	AICA_CDDA(A, clock, external);
	D->exts[0] = external[0];
	D->exts[1] = external[1];
	aicaDspRun(A);
	for (unsigned i = 0; i < 18; ++i) {
		uint32_t effect = aicaReg(A, AICA_EFFECT + 4 * i), level = aicaLevelAtt(effect >> 8 & 15);
		int32_t x = i < 16 ? D->efreg[i] : D->exts[i - 16];
		if (level < 0x3FF && x) {
			uint32_t panLeft, panRight;
			aicaPanAtt(effect & 31, mono, &panLeft, &panRight);
			left += x * (int32_t) aicaGainOf(level + panLeft) >> 16;
			right += x * (int32_t) aicaGainOf(level + panRight) >> 16;
		}
	}
	for (unsigned i = 0; i < 16; ++i) {
		D->mixs[i] = aicaSigned((uint32_t) D->mixsNext[i], 20);
		D->mixsNext[i] = 0;
	}
	--D->mdec;
	uint32_t gain = aicaGainOf(aicaLevelAtt(master & 15));
	if (A->outCount < AICA_OUT_MAX) {
		A->out[A->outCount][0] = (int16_t) aicaClamp((int32_t) ((int64_t) left * gain >> 16), -32768, 32767);
		A->out[A->outCount][1] = (int16_t) aicaClamp((int32_t) ((int64_t) right * gain >> 16), -32768, 32767);
		++A->outCount;
	}
}

// ---- The registers the sound answers for

// The monitor (MSLC's slot): LP (cleared by the read), SGC and EG (AFSET: the AEG's 10 bits as 13, or
// the FEG's); CA, its sample
static uint32_t aicaMonitor(struct AICA* A, uint32_t r) {
	uint32_t monitor = aicaReg(A, AICA_MONITOR);
	struct AicaSlot* S = &A->slot[monitor >> 8 & 63];
	if (r == AICA_POSITION) {
		return S->position & 0xFFFF;
	}
	bool feg = monitor >> 14 & 1;
	uint32_t v = (uint32_t) S->looped << 15 | (uint32_t) (feg ? S->fegPhase : S->aegPhase) << 13 | (feg ? S->feg >> 16 : (S->aeg >> 20) << 3);
	S->looped = false;
	return v;
}

// The DSP's buffers, H'4000-H'45C7: what a word reads
static uint32_t aicaDspRead(const struct AICA* A, uint32_t r) {
	const struct AicaDsp* D = &A->dsp;
	if (r < AICA_MEMS) {
		int32_t v = D->temp[(r - AICA_TEMP) >> 3];
		return r & 4 ? (uint32_t) v >> 8 & 0xFFFF : (uint32_t) v & 0xFF;
	}
	if (r < AICA_MIXS) {
		if (r >= AICA_MEMS + 32 * 8) {
			return 0;
		}
		int32_t v = D->mems[(r - AICA_MEMS) >> 3];
		return r & 4 ? (uint32_t) v >> 8 & 0xFFFF : (uint32_t) v & 0xFF;
	}
	if (r < AICA_EFREG) {
		int32_t v = D->mixs[(r - AICA_MIXS) >> 3];
		return r & 4 ? (uint32_t) v >> 4 & 0xFFFF : (uint32_t) v & 15;
	}
	if (r < AICA_EXTS) {
		return (uint16_t) D->efreg[(r - AICA_EFREG) >> 2];
	}
	return (uint16_t) D->exts[(r - AICA_EXTS) >> 2 & 1];
}

// A write there: TEMP's and MEMS's lower byte taken with the upper half's write; MIXS can't be written
// (the manual: it is for the chip's tests); EFREG can.
static void aicaDspWrite(struct AICA* A, uint32_t r, uint32_t word) {
	struct AicaDsp* D = &A->dsp;
	int32_t* v = r < AICA_MEMS ? &D->temp[(r - AICA_TEMP) >> 3] : r < AICA_MEMS + 32 * 8 ? &D->mems[(r - AICA_MEMS) >> 3] : NULL;
	if (v) {
		if (r & 4) {
			*v = aicaSigned((word & 0xFFFF) << 8 | D->lowByte, 24);
		} else {
			D->lowByte = (uint8_t) word;
		}
	} else if (r >= AICA_EFREG && r < AICA_EXTS) {
		D->efreg[(r - AICA_EFREG) >> 2] = (int16_t) word;
	}
}

static void aicaSoundReset(struct AICA* A) {
	aicaMakeTables();
	memset(A->slot, 0, sizeof(A->slot));
	for (unsigned s = 0; s < AICA_SLOTS; ++s) {
		A->slot[s].aeg = AICA_EG_MAX;
		A->slot[s].aegPhase = A->slot[s].fegPhase = AICA_RELEASE;
		A->slot[s].decoded = UINT32_MAX;
		A->slot[s].adpcmStep = 127;
	}
	memset(&A->dsp, 0, sizeof(A->dsp));
	A->dsp.readAt = 0xFF;
	A->noise = 0x12345678;
	A->outCount = 0;
}
