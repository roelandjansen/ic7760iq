// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// meter.h  --  per-client signal meter, measured pre-AGC so gain riding
// doesn't hide the true signal level from the user.

#ifndef WEBSDR_METER_H
#define WEBSDR_METER_H

#include <stddef.h>

struct meter_state {
	float dbfs;		// current block level, dBFS (0 = full scale)
	float peak_hold;	// decaying peak, dBFS
	float sample_rate_hz;	// for peak_hold's per-second decay rate
};

void meter_init(struct meter_state *m, float sample_rate_hz);

//
// Measures n pre-AGC audio samples (RMS -> dBFS) and updates dbfs. peak_hold
// rises instantly to a new higher dbfs and otherwise decays at a fixed
// dB/second rate (classic S-meter ballistics: fast attack, slow release),
// timed against sample_rate_hz so it's independent of the caller's block size.
//

void meter_update(struct meter_state *m, const float *samples, size_t n);

#endif // WEBSDR_METER_H
