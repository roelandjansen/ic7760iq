// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// ring.h  --  lock-free single-producer / single-consumer byte ring.
//
// The USB event thread is the sole producer (I/Q completion callbacks); the
// consumer thread is the sole reader. No locks: head/tail are atomics with
// acquire/release ordering. Capacity is a power of two; one slot is left empty
// to distinguish full from empty. Bytes, not samples -- the producer writes
// whole transfer payloads, the consumer drains arbitrary chunks.

#ifndef IC7760_RING_H
#define IC7760_RING_H

#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>

struct ring {
	uint8_t *buf;
	size_t   cap;			// power of two
	size_t   mask;			// cap - 1
	_Atomic size_t head;		// next write index (producer)
	_Atomic size_t tail;		// next read index (consumer)
	_Atomic uint64_t dropped;	// bytes the producer had to drop (overrun)
	size_t   skew;			// producer only: bytes still to drop, see ring_write
};

#define RING_SAMPLE_BYTES	4	// one I/Q sample: int16 I, int16 Q
#define RING_POW2_MIN		12	// 4 KiB
#define RING_POW2_MAX		30	// 1 GiB

static inline int ring_init(struct ring *r, size_t cap_pow2)
{
	if (cap_pow2 < 2 * RING_SAMPLE_BYTES) return -1;	// 0 would give a mask of all ones
	if (cap_pow2 & (cap_pow2 - 1)) return -1;	// must be power of two
	r->buf = malloc(cap_pow2);
	if (!r->buf) return -1;
	r->cap = cap_pow2;
	r->mask = cap_pow2 - 1;
	r->skew = 0;
	atomic_store_explicit(&r->head, 0, memory_order_relaxed);
	atomic_store_explicit(&r->tail, 0, memory_order_relaxed);
	atomic_store_explicit(&r->dropped, 0, memory_order_relaxed);
	return 0;
}

// "-r POW2" option text to a capacity; 0 when it is not a number in range.
static inline size_t ring_cap_parse(const char *s)
{
	char *end;
	long v = strtol(s, &end, 10);
	if (end == s || *end != '\0' || v < RING_POW2_MIN || v > RING_POW2_MAX) return 0;
	return (size_t)1 << v;
}

static inline void ring_free(struct ring *r)
{
	free(r->buf);
	r->buf = NULL;
}

static inline size_t ring_used(const struct ring *r)
{
	size_t h = atomic_load_explicit(&r->head, memory_order_acquire);
	size_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
	return (h - t) & r->mask;
}

static inline size_t ring_free_space(const struct ring *r)
{
	return r->mask - ring_used(r);	// one slot reserved
}

//
// Producer: write up to n bytes. Returns bytes written. If the ring would
// overflow, the excess is dropped and counted (overrun). Producer-only fields
// touched: head (release). Reads tail (acquire).
//
// Only whole samples are dropped: anything else would shift every later I and Q
// for the consumer. Where a write is too short for that, the rest is taken off the
// next one (skew).
//

static inline size_t ring_write(struct ring *r, const uint8_t *src, size_t n)
{
	size_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
	size_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
	size_t freeb = r->mask - ((h - t) & r->mask);

	if (r->skew > 0) {
		size_t s = (r->skew < n) ? r->skew : n;
		src += s;
		n -= s;
		r->skew -= s;
		atomic_fetch_add_explicit(&r->dropped, s, memory_order_relaxed);
	}

	size_t wr = n;
	if (n > freeb) {
		size_t drop = (n - freeb + RING_SAMPLE_BYTES - 1) / RING_SAMPLE_BYTES
			* RING_SAMPLE_BYTES;
		if (drop > n) {
			r->skew = drop - n;
			drop = n;
		}
		wr = n - drop;
		atomic_fetch_add_explicit(&r->dropped, drop, memory_order_relaxed);
	}

	size_t first = r->cap - (h & r->mask);
	if (first > wr) first = wr;
	memcpy(r->buf + (h & r->mask), src, first);
	if (wr > first)
		memcpy(r->buf, src + first, wr - first);

	atomic_store_explicit(&r->head, h + wr, memory_order_release);
	return wr;
}

//
// Consumer: read up to n bytes. Returns bytes read. Consumer-only fields
// touched: tail (release). Reads head (acquire).
//

static inline size_t ring_read(struct ring *r, uint8_t *dst, size_t n)
{
	size_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
	size_t h = atomic_load_explicit(&r->head, memory_order_acquire);
	size_t avail = (h - t) & r->mask;

	size_t rd = (n <= avail) ? n : avail;

	size_t first = r->cap - (t & r->mask);
	if (first > rd) first = rd;
	memcpy(dst, r->buf + (t & r->mask), first);
	if (rd > first)
		memcpy(dst + first, r->buf, rd - first);

	atomic_store_explicit(&r->tail, t + rd, memory_order_release);
	return rd;
}

static inline uint64_t ring_dropped(const struct ring *r)
{
	return atomic_load_explicit(&r->dropped, memory_order_relaxed);
}

#endif // IC7760_RING_H
