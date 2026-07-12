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
// TODO (loose part, not yet filled in): waterfall_thread() body -- pull a
// block from the iqbus, run an FFT (radix-2, same shape as tools/iqcheck.c's
// existing FFT), magnitude -> dB, scale into bins[] as uint8. The struct and
// thread lifecycle are fixed now; only the FFT + scaling math is missing.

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

struct waterfall_state {
	pthread_mutex_t lock;
	uint8_t         bins[WATERFALL_N_BINS];	// dB-mapped 0..255, bin 0 = band edge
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
