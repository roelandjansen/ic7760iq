// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// ring_shim.h  --  C++-safe interface to the C11-atomic ring.
//
// The C++ SoapySDR module includes this instead of ring.h. struct ring stays
// opaque here, so no <stdatomic.h> / _Atomic ever reaches the C++ compiler.

#ifndef IC7760_RING_SHIM_H
#define IC7760_RING_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ring;	// opaque

struct ring *ic7760_ring_new(size_t cap_pow2);
void         ic7760_ring_delete(struct ring *r);
size_t       ic7760_ring_used(const struct ring *r);
size_t       ic7760_ring_read(struct ring *r, uint8_t *dst, size_t n);
uint64_t     ic7760_ring_dropped(const struct ring *r);

#ifdef __cplusplus
}
#endif

#endif // IC7760_RING_SHIM_H
