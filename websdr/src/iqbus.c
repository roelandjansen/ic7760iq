// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// iqbus.c  --  wideband I/Q broadcast ring implementation.

#define _POSIX_C_SOURCE 200809L

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "iqbus.h"

int iqbus_init(struct iqbus *b)
{
	memset(b, 0, sizeof(*b));
	b->iq = malloc((size_t)IQBUS_CAP_SAMPLES * 2 * sizeof(int16_t));
	if (!b->iq)
		return -1;
	if (pthread_mutex_init(&b->lock, NULL) != 0) {
		free(b->iq);
		return -1;
	}
	if (pthread_cond_init(&b->cond, NULL) != 0) {
		pthread_mutex_destroy(&b->lock);
		free(b->iq);
		return -1;
	}
	return 0;
}

void iqbus_free(struct iqbus *b)
{
	pthread_cond_destroy(&b->cond);
	pthread_mutex_destroy(&b->lock);
	free(b->iq);
	b->iq = NULL;
}

void iqbus_write(struct iqbus *b, const int16_t *iq, size_t n_samples,
                  uint32_t sample_rate, uint32_t center_freq)
{
	pthread_mutex_lock(&b->lock);

	//
	// Write, wrapping at IQBUS_CAP_SAMPLES. Split into at most two memcpy
	// calls, same wrap handling as ring.h's byte ring.
	//
	size_t pos_in_ring = b->head % IQBUS_CAP_SAMPLES;
	size_t first = IQBUS_CAP_SAMPLES - pos_in_ring;
	if (first > n_samples) first = n_samples;

	memcpy(b->iq + pos_in_ring * 2, iq, first * 2 * sizeof(int16_t));
	if (n_samples > first)
		memcpy(b->iq, iq + first * 2, (n_samples - first) * 2 * sizeof(int16_t));

	b->head += n_samples;
	b->sample_rate = sample_rate;
	b->center_freq = center_freq;

	pthread_cond_broadcast(&b->cond);
	pthread_mutex_unlock(&b->lock);
}

size_t iqbus_read(struct iqbus *b, uint64_t *pos, int16_t *dst,
                   size_t n_samples, int *overrun)
{
	if (overrun) *overrun = 0;

	pthread_mutex_lock(&b->lock);

	// Overrun: caller has fallen more than a full ring behind the
	// feeder. Resync to the midpoint rather than the very latest sample,
	// so the caller has a little headroom before the next overrun.
	if (b->head - *pos > IQBUS_CAP_SAMPLES) {
		*pos = b->head - IQBUS_CAP_SAMPLES / 2;
		if (overrun) *overrun = 1;
		pthread_mutex_unlock(&b->lock);
		return 0;
	}

	// Bounded: with the hub silent the caller still gets to look at its stop flag
	// and its socket.
	if (b->head == *pos) {
		struct timespec until;
		clock_gettime(CLOCK_REALTIME, &until);	// the condvar's clock
		until.tv_nsec += IQBUS_WAIT_MS * 1000000L;
		until.tv_sec += until.tv_nsec / 1000000000L;
		until.tv_nsec %= 1000000000L;
		int rc = 0;
		while (b->head == *pos && rc == 0)
			rc = pthread_cond_timedwait(&b->cond, &b->lock, &until);
		if (b->head == *pos) {
			pthread_mutex_unlock(&b->lock);
			return 0;
		}
	}

	size_t avail = (size_t)(b->head - *pos);
	size_t n = (n_samples < avail) ? n_samples : avail;

	size_t pos_in_ring = *pos % IQBUS_CAP_SAMPLES;
	size_t first = IQBUS_CAP_SAMPLES - pos_in_ring;
	if (first > n) first = n;

	memcpy(dst, b->iq + pos_in_ring * 2, first * 2 * sizeof(int16_t));
	if (n > first)
		memcpy(dst + first * 2, b->iq, (n - first) * 2 * sizeof(int16_t));

	*pos += n;

	pthread_mutex_unlock(&b->lock);
	return n;
}

void iqbus_params(struct iqbus *b, uint32_t *sample_rate, uint32_t *center_freq)
{
	pthread_mutex_lock(&b->lock);
	if (sample_rate) *sample_rate = b->sample_rate;
	if (center_freq) *center_freq = b->center_freq;
	pthread_mutex_unlock(&b->lock);
}
