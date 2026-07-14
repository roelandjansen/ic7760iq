// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// waterfall.h  --  shared wideband spectrum snapshot.
//
// One FFT over the full IQ span, computed once per update regardless of how
// many clients are connected, since it describes the fixed dial span rather
// than any one client's tuned offset (matches the "move within the IQ"
// requirement -- the waterfall is what the user picks a new freq= from).
// Each client thread forwards the latest snapshot out over its own
// WebSocket at its own cadence, tracking `generation` to avoid resending an
// unchanged snapshot.
//
// Radix-2 FFT (same shape as tools/iqcheck.c's), Hann-windowed, magnitude
// converted to dB relative to int16 full scale and clamped/scaled into
// WATERFALL_DB_FLOOR..WATERFALL_DB_CEIL -> 0..255. Bins are fftshifted so
// bins[] reads low-to-high frequency left to right (bin 0 = most negative
// offset from the hub's center_freq, bin N-1 = most positive, DC/center at
// N/2) -- matches app.js's direct index-to-pixel mapping.

#ifndef WEBSDR_WATERFALL_H
#define WEBSDR_WATERFALL_H

#include <stdint.h>
#include <pthread.h>
#include <signal.h>
#include "iqbus.h"

//
// Bin count == FFT size (complex input -> full, not half, spectrum is
// meaningful since the input is I/Q, not real-only audio).
//

#define WATERFALL_FFT_SIZE 2048
#define WATERFALL_N_BINS   WATERFALL_FFT_SIZE

//
// Display dynamic range. Calibrated empirically against the real compiled
// FFT+windowing (see websdr/test/waterfall_check.c), not guessed: a
// full-scale int16 tone landing exactly on a bin center measures -6.025 dB
// after the Hann window -- that's the textbook Hann coherent-gain loss
// (0.5 linear = -6.02 dB), not a coincidence, and confirms the window/FFT/
// normalization chain is doing what it should before picking a ceiling.
//

#define WATERFALL_DB_FLOOR -90.0
#define WATERFALL_DB_CEIL   -6.0

struct waterfall_state {
	pthread_mutex_t lock;
	uint8_t         bins[WATERFALL_N_BINS];	// scaled 0 (floor) .. 255 (ceiling)
	uint32_t        n_bins;
	uint64_t        generation;			// bumped on every recompute
};

void waterfall_init(struct waterfall_state *w);

//
// Snapshot copy for a client thread to forward downstream. Returns the
// generation copied, so the caller can skip the send if unchanged since its
// last forward.
//

uint64_t waterfall_snapshot(struct waterfall_state *w, uint8_t *dst, uint32_t cap);

//
// Windows, FFTs, and dB-scales one WATERFALL_FFT_SIZE block of interleaved
// int16 I/Q into out_bins (WATERFALL_N_BINS uint8, already fftshifted).
// Exposed separately from waterfall_thread() so it's testable without a
// running iqbus/thread -- see waterfall_check.c.
//

void waterfall_compute_snapshot(const int16_t *block, uint8_t *out_bins);

//
// Background recompute thread. arg is a struct waterfall_thread_args*.
//

struct waterfall_thread_args {
	struct iqbus            *bus;
	struct waterfall_state  *wf;
	volatile sig_atomic_t   *stop;
	unsigned                 interval_ms;	// recompute cadence, e.g. 200
};

void *waterfall_thread(void *arg);

#endif // WEBSDR_WATERFALL_H
