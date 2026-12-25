// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// waterfall.c  --  shared wideband spectrum snapshot: FFT + dB scaling.
//
// The FFT itself is the same iterative radix-2 Cooley-Tukey shape as
// tools/iqcheck.c's (same bit-reversal + butterfly structure) -- not
// reused via a shared header since iqcheck.c is a standalone diagnostic
// tool with its own build, but the algorithm is intentionally identical
// rather than reinvented.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "waterfall.h"

//
// In-place iterative radix-2 FFT. re/im length n (power of 2). Same
// algorithm as tools/iqcheck.c's fft().
//

static void fft(double *re, double *im, int n)
{
	for (int i = 1, j = 0; i < n; i++) {
		int bit = n >> 1;
		for (; j & bit; bit >>= 1)
			j ^= bit;
		j ^= bit;
		if (i < j) {
			double tr = re[i]; re[i] = re[j]; re[j] = tr;
			double ti = im[i]; im[i] = im[j]; im[j] = ti;
		}
	}
	for (int len = 2; len <= n; len <<= 1) {
		double ang = -2.0 * M_PI / len;
		double wr = cos(ang), wi = sin(ang);
		for (int i = 0; i < n; i += len) {
			double cr = 1.0, ci = 0.0;
			for (int k = 0; k < len / 2; k++) {
				int a = i + k, b = i + k + len / 2;
				double tr = cr * re[b] - ci * im[b];
				double ti = cr * im[b] + ci * re[b];
				re[b] = re[a] - tr; im[b] = im[a] - ti;
				re[a] += tr;        im[a] += ti;
				double ncr = cr * wr - ci * wi;
				ci = cr * wi + ci * wr;
				cr = ncr;
			}
		}
	}
}

void waterfall_init(struct waterfall_state *w)
{
	pthread_mutex_init(&w->lock, NULL);
	memset(w->bins, 0, sizeof(w->bins));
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

void waterfall_compute_snapshot(const int16_t *block, uint8_t *out_bins)
{
	const int n = WATERFALL_FFT_SIZE;
	double re[WATERFALL_FFT_SIZE], im[WATERFALL_FFT_SIZE];

	// Hann window, same formula as tools/iqcheck.c.
	for (int i = 0; i < n; i++) {
		double win = 0.5 - 0.5 * cos(2.0 * M_PI * i / (n - 1));
		re[i] = (double)block[2 * i]     * win;	// I
		im[i] = (double)block[2 * i + 1] * win;	// Q
	}

	fft(re, im, n);

	double range = WATERFALL_DB_CEIL - WATERFALL_DB_FLOOR;

	for (int k = 0; k < n; k++) {
		// Magnitude normalized by n (unnormalized FFT sum scales with
		// block length) and by int16 full scale, so 0 dBFS means a
		// full-scale tone landing exactly on this bin.
		double mag = sqrt(re[k] * re[k] + im[k] * im[k]) / n;
		double db = 20.0 * log10(mag / 32767.0 + 1e-12);

		if (db < WATERFALL_DB_FLOOR) db = WATERFALL_DB_FLOOR;
		if (db > WATERFALL_DB_CEIL)  db = WATERFALL_DB_CEIL;

		double norm = (db - WATERFALL_DB_FLOOR) / range;	// 0..1
		uint8_t val = (uint8_t)(norm * 255.0 + 0.5);

		// fftshift: bins 0..n/2-1 are positive frequency offsets,
		// n/2..n-1 are negative (same layout as tools/iqcheck.c) --
		// remap so the output reads low-to-high frequency left to
		// right, DC/center at n/2.
		int dst = (k + n / 2) % n;
		out_bins[dst] = val;
	}
}

// usleep() needs _DEFAULT_SOURCE under strict _POSIX_C_SOURCE; nanosleep is
// the portable POSIX.1-2008 primitive hub.c already uses for the same reason.
static void sleep_us(unsigned us)
{
	struct timespec ts = { .tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000 };
	nanosleep(&ts, NULL);
}

void *waterfall_thread(void *arg)
{
	struct waterfall_thread_args *a = arg;
	int16_t *block = malloc((size_t)WATERFALL_FFT_SIZE * 2 * sizeof(int16_t));
	uint8_t *scratch = malloc(WATERFALL_N_BINS);
	uint64_t pos;

	if (!block || !scratch) {
		fprintf(stderr, "waterfall: out of memory, no waterfall\n");
		free(block);
		free(scratch);
		return NULL;
	}

	pos = a->bus->head;	// start at "now", not backlog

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

		waterfall_compute_snapshot(block, scratch);

		pthread_mutex_lock(&a->wf->lock);
		memcpy(a->wf->bins, scratch, WATERFALL_N_BINS);
		a->wf->generation++;
		pthread_mutex_unlock(&a->wf->lock);

		sleep_us(a->interval_ms * 1000);
	}

	free(block);
	free(scratch);
	return NULL;
}
