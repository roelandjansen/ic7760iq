// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// iqbus.h  --  wideband I/Q broadcast ring, one producer / many consumers.
//
// ring.h (src/ring.h) is SPSC: exactly one reader. websdr-server needs up to
// WS_MAX_CLIENTS independent readers of the *same* wideband stream, each at
// its own pace (a slow client must not stall the others, nor the feeder).
// So this is a different shape: one mutex+condvar-guarded circular buffer,
// one monotonic sample counter (head), and each consumer keeps its own
// position (bus_pos in struct ws_client) instead of the bus owning a tail.
//
// Deliberately NOT lock-free. Contention is one feeder thread (rxclient
// drain, ~5333 writes/sec) against <= 5 client threads reading a few times
// a second worth of samples each; a mutex is nowhere near the bottleneck at
// that rate. Revisit only if profiling says otherwise.
//
// Samples are stored as interleaved int16 I/Q (native CS16 from rxclient),
// indexed by *sample* number, not byte offset -- a consumer's position is a
// count of complex samples since the bus started, independent of the ring's
// physical capacity.

#ifndef WEBSDR_IQBUS_H
#define WEBSDR_IQBUS_H

#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

//
// Capacity. 1M complex samples at 1.92 MSps is ~0.55 s of wideband history --
// enough slack for a client thread to be descheduled briefly without an
// overrun, small enough to keep the memcpy on write cheap.
//

#define IQBUS_CAP_SAMPLES (1u << 20)

struct iqbus {
	int16_t *iq;		// IQBUS_CAP_SAMPLES * 2 int16 (I,Q interleaved)
	pthread_mutex_t lock;
	pthread_cond_t  cond;	// signalled after every write

	uint64_t head;		// next write position, monotonic sample count
	uint32_t sample_rate;	// Hz, from the most recent hub frame header
	uint32_t center_freq;	// Hz, from the most recent hub frame header
};

//
// Lifecycle
//

int  iqbus_init(struct iqbus *b);
void iqbus_free(struct iqbus *b);

//
// Producer (feeder thread only). Appends n_samples complex samples and
// records the stream parameters carried in that hub frame.
//

void iqbus_write(struct iqbus *b, const int16_t *iq, size_t n_samples,
                  uint32_t sample_rate, uint32_t center_freq);

//
// Consumer (one call site per client thread). Blocks until at least one
// sample is available past *pos, IQBUS_WAIT_MS at most, then copies up to
// n_samples into dst and advances *pos. Returns the number of samples copied,
// 0 when none came (the caller looks at its stop flag and calls again).
//
// If *pos has fallen more than IQBUS_CAP_SAMPLES behind head (the feeder
// has wrapped over it), the read is not serviced from stale data: *pos is
// snapped forward to (head - IQBUS_CAP_SAMPLES/2), *overrun is set to 1,
// and the function returns 0 so the caller can reset its DSP chain state
// (NCO phase is unaffected by a jump, but decimator/filter histories are
// stale and should be reinitialised) before the next call.
//

#define IQBUS_WAIT_MS	250

size_t iqbus_read(struct iqbus *b, uint64_t *pos, int16_t *dst,
                   size_t n_samples, int *overrun);

//
// Snapshot of the current stream parameters (sample_rate/center_freq),
// e.g. for a client to compute its NCO shift bounds on connect.
//

void iqbus_params(struct iqbus *b, uint32_t *sample_rate, uint32_t *center_freq);

#endif // WEBSDR_IQBUS_H
