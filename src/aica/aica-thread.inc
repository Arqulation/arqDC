/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The sound side on a thread of its own (dcSetSoundThread()): dc.c includes this after aica.inc.
//
// It runs behind the machine as it is (aica.inc): what the main CPU writes reaches it at the clock it is
// written at, because every access catches it up first. So at each of its events the clock it has to
// reach is given to the thread, and the CPU goes on; an access waits for the thread, then catches up the
// rest itself. The sound is the same, sample for sample, whatever the thread's speed.
//
// Two things go the other way. The interrupt to the main CPU comes when the thread's work is waited for:
// at an access, the next event or the frame's end, always at the same clock, but up to a slice late. So
// the thread isn't given anything while the main CPU has the timers', the DMA's or the samples' enabled
// (MCIEB). The one the ARM's program raises itself it may be late for: Sega's sound library enables it in
// every game that has it, and hardly uses it. And CD-DA is the drive's to play, whose state is the
// machine's: not on the thread while the drive plays (what it is given then is from before).

// The samples between two events while the thread has the work: each may wake it
#define DC_SOUND_SLICE 128u

struct DcSoundThread {
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t given, taken;
	// The machine's side: whether the thread was given work that hasn't been waited for (the thread reads
	// it too, but it changes only while the thread has nothing to do)
	bool busy;
	// The thread's: the interrupt's line as its work left it (-1: not touched)
	int mainInt;
	uint64_t until;
	uint8_t apart0[64];
	uint32_t posted;
	uint8_t apart1[64];
	uint32_t done;
	bool sleeping, waiting, quit;
};

static void* soundWork(void* user) {
	struct DC* dc = user;
	struct DcSoundThread* T = dc->soundThread;
	uint32_t done = 0;
	for (;;) {
		uint32_t posted = __atomic_load_n(&T->posted, __ATOMIC_ACQUIRE);
		for (unsigned spin = 0; posted == done && spin < 256; ++spin) {
			taPause();
			posted = __atomic_load_n(&T->posted, __ATOMIC_ACQUIRE);
		}
		if (posted == done) {
			pthread_mutex_lock(&T->lock);
			__atomic_store_n(&T->sleeping, true, __ATOMIC_SEQ_CST);
			while (__atomic_load_n(&T->posted, __ATOMIC_SEQ_CST) == done && !T->quit) {
				pthread_cond_wait(&T->given, &T->lock);
			}
			__atomic_store_n(&T->sleeping, false, __ATOMIC_SEQ_CST);
			bool quit = T->quit;
			pthread_mutex_unlock(&T->lock);
			if (quit) {
				return NULL;
			}
			continue;
		}
		aicaRunTo(&dc->aica, T->until);
		done = posted;
		__atomic_store_n(&T->done, done, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&T->waiting, __ATOMIC_SEQ_CST)) {
			pthread_mutex_lock(&T->lock);
			pthread_cond_signal(&T->taken);
			pthread_mutex_unlock(&T->lock);
		}
	}
}

// The work given is done, and its interrupt the machine's
static void dcSoundSync(struct DC* dc) {
	struct DcSoundThread* T = dc->soundThread;
	if (!T || !T->busy) {
		return;
	}
	for (unsigned spin = 0; spin < 2048 && __atomic_load_n(&T->done, __ATOMIC_ACQUIRE) != T->posted; ++spin) {
		taPause();
	}
	if (__atomic_load_n(&T->done, __ATOMIC_ACQUIRE) != T->posted) {
		pthread_mutex_lock(&T->lock);
		__atomic_store_n(&T->waiting, true, __ATOMIC_SEQ_CST);
		while (__atomic_load_n(&T->done, __ATOMIC_SEQ_CST) != T->posted) {
			pthread_cond_wait(&T->taken, &T->lock);
		}
		__atomic_store_n(&T->waiting, false, __ATOMIC_SEQ_CST);
		pthread_mutex_unlock(&T->lock);
	}
	T->busy = false;
	if (T->mainInt >= 0) {
		hollyExternal(&dc->holly, HOLLY_INT_AICA, T->mainInt);
	}
}

// The sound side to reach the ARM's clock until: the samples to the next time when the thread has it to do,
// or 0
static unsigned dcSoundPost(struct DC* dc, uint64_t until) {
	struct DcSoundThread* T = dc->soundThread;
	if (!T) {
		return 0;
	}
	dcSoundSync(dc);
	if (dc->aica.midi || dc->gdrom.unit == GDROM_UNIT_PLAY || (aicaReg(&dc->aica, AICA_MCIEB) & AICA_INT_ALL & ~AICA_INT_CPU)) {
		return 0;
	}
	T->until = until;
	T->mainInt = -1;
	T->busy = true;
	__atomic_store_n(&T->posted, T->posted + 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&T->sleeping, __ATOMIC_SEQ_CST)) {
		pthread_mutex_lock(&T->lock);
		pthread_cond_signal(&T->given);
		pthread_mutex_unlock(&T->lock);
	}
	return DC_SOUND_SLICE;
}

static void dcSoundInt(struct DC* dc, bool on) {
	struct DcSoundThread* T = dc->soundThread;
	if (T && T->busy) {
		T->mainInt = on;
	} else {
		hollyExternal(&dc->holly, HOLLY_INT_AICA, on);
	}
}

bool dcSetSoundThread(struct DC* dc, bool on) {
	struct DcSoundThread* T = dc->soundThread;
	if (on == (T != NULL)) {
		return true;
	}
	if (!on) {
		dcSoundSync(dc);
		pthread_mutex_lock(&T->lock);
		T->quit = true;
		pthread_cond_signal(&T->given);
		pthread_mutex_unlock(&T->lock);
		pthread_join(T->thread, NULL);
	} else {
		T = calloc(1, sizeof(*T));
		if (!T) {
			return false;
		}
		pthread_mutex_init(&T->lock, NULL);
		pthread_cond_init(&T->given, NULL);
		pthread_cond_init(&T->taken, NULL);
		dc->soundThread = T;
		if (pthread_create(&T->thread, NULL, soundWork, dc) == 0) {
			return true;
		}
	}
	dc->soundThread = NULL;
	pthread_mutex_destroy(&T->lock);
	pthread_cond_destroy(&T->given);
	pthread_cond_destroy(&T->taken);
	free(T);
	return !on;
}
