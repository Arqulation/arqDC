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
// Up to DC_SOUND_JOBS events' work may be on its way, for the CPU's idle time passes at once and its
// events with it, sooner than the thread can do any of them.
//
// Two things go the other way. The interrupt to the main CPU comes when the work that raised it is waited
// for: at an access, the frame's end or the event DC_SOUND_JOBS later, always at the same clock, but late.
// So the thread isn't given anything while the main CPU has the timers', the DMA's or the samples' enabled
// (MCIEB). The one the ARM's program raises itself it may be late for: Sega's sound library enables it in
// every game that has it, and hardly uses it. And CD-DA is the drive's to play, whose state is the
// machine's: not on the thread while the drive plays (what it is given then is from before).

// The samples between two events while the thread has the work: each may wake it
#define DC_SOUND_SLICE 128u
#ifndef DC_SOUND_JOBS
#define DC_SOUND_JOBS 4u  // (a power of 2)
#endif

// An event's work: the ARM's clock to reach; then as it left them, the interrupt's line (-1: not touched) and
// whether the sound side may not be given more
struct DcSoundJob {
	uint64_t until;
	int mainInt;
	bool own;
};

struct DcSoundThread {
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t given, finished;
	// The machine's side: whether the thread was given work that hasn't been waited for (the thread reads
	// it too, but it changes only while the thread has nothing to do)
	bool busy;
	uint32_t taken;  // (how many the machine has waited for)
	struct DcSoundJob jobs[DC_SOUND_JOBS];  // the thread's from their being posted until they're done
	uint8_t apart0[64];
	uint32_t posted;
	uint8_t apart1[64];
	uint32_t done;
	uint32_t wanted;  // how many must be done for the machine to go on, while it sleeps (waiting)
	bool sleeping, waiting, quit;
};

// Whether the sound side must be the machine's own: something of it that the machine is to see at once
static bool soundOwn(const struct AICA* A) {
	return A->midi || (aicaReg(A, AICA_MCIEB) & AICA_INT_ALL & ~AICA_INT_CPU);
}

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
		struct DcSoundJob* J = &T->jobs[done % DC_SOUND_JOBS];
		aicaRunTo(&dc->aica, J->until);
		J->own = soundOwn(&dc->aica);
		__atomic_store_n(&T->done, ++done, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&T->waiting, __ATOMIC_SEQ_CST) && done == __atomic_load_n(&T->wanted, __ATOMIC_SEQ_CST)) {
			pthread_mutex_lock(&T->lock);
			pthread_cond_signal(&T->finished);
			pthread_mutex_unlock(&T->lock);
		}
	}
}

// The work given is done but for the last left of it, and its interrupts the machine's: whether the last
// taken says the sound side must be the machine's own
static bool soundTake(struct DC* dc, struct DcSoundThread* T, uint32_t left) {
	uint32_t upto = T->posted - left;
	bool own = false;
	if ((int32_t) (upto - T->taken) <= 0) {
		return own;
	}
	for (unsigned spin = 0; spin < 2048 && (int32_t) (__atomic_load_n(&T->done, __ATOMIC_ACQUIRE) - upto) < 0; ++spin) {
		taPause();
	}
	if ((int32_t) (__atomic_load_n(&T->done, __ATOMIC_ACQUIRE) - upto) < 0) {
		pthread_mutex_lock(&T->lock);
		__atomic_store_n(&T->wanted, upto, __ATOMIC_SEQ_CST);
		__atomic_store_n(&T->waiting, true, __ATOMIC_SEQ_CST);
		while ((int32_t) (__atomic_load_n(&T->done, __ATOMIC_SEQ_CST) - upto) < 0) {
			pthread_cond_wait(&T->finished, &T->lock);
		}
		__atomic_store_n(&T->waiting, false, __ATOMIC_SEQ_CST);
		pthread_mutex_unlock(&T->lock);
	}
	while (T->taken != upto) {
		const struct DcSoundJob* J = &T->jobs[T->taken++ % DC_SOUND_JOBS];
		own = J->own;
		if (J->mainInt >= 0) {
			hollyExternal(&dc->holly, HOLLY_INT_AICA, J->mainInt);
		}
	}
	return own;
}

// All of the work given is done, and the sound side the machine's
static void dcSoundSync(struct DC* dc) {
	struct DcSoundThread* T = dc->soundThread;
	if (T && T->busy) {
		soundTake(dc, T, 0);
		T->busy = false;
	}
}

// The sound side to reach the ARM's clock until: the samples to the next time when the thread has it to do,
// or 0
static unsigned dcSoundPost(struct DC* dc, uint64_t until) {
	struct DcSoundThread* T = dc->soundThread;
	if (!T) {
		return 0;
	}
	// (while it is the thread's, by the last work waited for: what is there now depends on how far it is)
	if (dc->gdrom.unit == GDROM_UNIT_PLAY || (T->busy ? soundTake(dc, T, DC_SOUND_JOBS - 1) : soundOwn(&dc->aica))) {
		dcSoundSync(dc);
		return 0;
	}
	T->jobs[T->posted % DC_SOUND_JOBS] = (struct DcSoundJob) { until, -1, false };
	if (!T->busy) {
		T->busy = true;
	}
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
		T->jobs[T->done % DC_SOUND_JOBS].mainInt = on;  // (the thread, at that one)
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
		pthread_cond_init(&T->finished, NULL);
		dc->soundThread = T;
		if (pthread_create(&T->thread, NULL, soundWork, dc) == 0) {
			return true;
		}
	}
	dc->soundThread = NULL;
	pthread_mutex_destroy(&T->lock);
	pthread_cond_destroy(&T->given);
	pthread_cond_destroy(&T->finished);
	free(T);
	return !on;
}
