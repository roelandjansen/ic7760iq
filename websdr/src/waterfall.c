// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// waterfall.c  --  see waterfall.h TODO: the FFT/dB-scaling step is not yet
// implemented; the thread lifecycle and snapshot handoff to clients is.

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include "waterfall.h"

#define WATERFALL_BIN_FLOOR 0

// see main.c's sleep_us() for why nanosleep rather than usleep
static void sleep_us(unsigned us)
{
	struct timespec ts = { .tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000 };
	nanosleep(&ts, NULL);
}

void waterfall_init(struct waterfall_state *w)
{
	pthread_mutex_init(&w->lock, NULL);
	memset(w->bins, WATERFALL_BIN_FLOOR, sizeof(w->bins));
	w->n_bins = WATERFALL_N_BINS;
	w->generation = 0;
}

uint64_t waterfall_snapshot(struct waterfall_state *w, uint8_t *dst, uint32_t cap)
{
	pthread_mutex_lock(&w->lock);
	uint32_t n = (cap < w->n_bins) ? cap : w->n_bins;
	memcpy(dst, w->bins, n);
	uint64_t gen = w->generation;
	pthread_mutex_unlock(&w->lock);
	return gen;
}

void *waterfall_thread(void *arg)
{
	struct waterfall_thread_args *a = arg;
	int16_t *block = malloc((size_t)WATERFALL_FFT_SIZE * 2 * sizeof(int16_t));
	uint64_t pos;

	// Start at the current head so the first recompute waits one
	// interval's worth of fresh samples rather than draining backlog.
	{
		uint32_t sr, cf;
		iqbus_params(a->bus, &sr, &cf);
		(void)sr; (void)cf;
	}
	pos = a->bus->head;

	while (!*a->stop) {
		int overrun = 0;
		size_t got = iqbus_read(a->bus, &pos, block, WATERFALL_FFT_SIZE, &overrun);

		if (got < (size_t)WATERFALL_FFT_SIZE) {
			// Not enough for a full FFT block yet (or just resynced
			// after an overrun) -- wait for the next interval rather
			// than spin.
			sleep_us(a->interval_ms * 1000);
			continue;
		}

		// TODO: windowed radix-2 FFT over `block` (same shape as
		// tools/iqcheck.c's existing FFT), magnitude -> dB, scale into
		// a local uint8 bins[WATERFALL_N_BINS] array. Until that
		// lands, publish the floor so clients receive well-formed
		// (if uninformative) waterfall frames end to end.
		pthread_mutex_lock(&a->wf->lock);
		memset(a->wf->bins, WATERFALL_BIN_FLOOR, sizeof(a->wf->bins));
		a->wf->generation++;
		pthread_mutex_unlock(&a->wf->lock);

		sleep_us(a->interval_ms * 1000);
	}

	free(block);
	return NULL;
}
