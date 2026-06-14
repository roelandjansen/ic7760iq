// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// ring_shim.c  --  C-compiled wrappers around the C11-atomic ring.
//
// ring.h is a header-only API built on <stdatomic.h> (_Atomic), which is C-only
// and does not compile inside a C++ translation unit. The SoapySDR module is
// C++, so it must not include ring.h's inline bodies directly. These wrappers
// are compiled as C and expose the two ring operations the module needs
// (used-count and read) plus drop stats, with plain-C linkage.

#include "ring.h"

size_t ic7760_ring_used(const struct ring *r)
{
	return ring_used(r);
}

size_t ic7760_ring_read(struct ring *r, uint8_t *dst, size_t n)
{
	return ring_read(r, dst, n);
}

uint64_t ic7760_ring_dropped(const struct ring *r)
{
	return ring_dropped(r);
}

//
// Lifecycle wrappers: allocate/init and free a ring as an opaque object, so
// the C++ side never needs the _Atomic-bearing struct definition or ring_init's
// inline atomic stores.
//

struct ring *ic7760_ring_new(size_t cap_pow2)
{
	struct ring *r = malloc(sizeof(*r));
	if (!r) return NULL;
	if (ring_init(r, cap_pow2) != 0) {
		free(r);
		return NULL;
	}
	return r;
}

void ic7760_ring_delete(struct ring *r)
{
	if (!r) return;
	ring_free(r);
	free(r);
}
