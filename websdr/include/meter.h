// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// meter.h  --  per-client signal meter, measured pre-AGC so gain riding
// doesn't hide the true signal level from the user.
//
// TODO (loose part, not yet filled in): meter_update() body -- RMS over the
// block, converted to dBFS. Reported to the browser via a DL_TYPE_METER
// downlink frame (downlink.h) on the same cadence as audio blocks.

#ifndef WEBSDR_METER_H
#define WEBSDR_METER_H

#include <stddef.h>

struct meter_state {
	float dbfs;		// current block level, dBFS (0 = full scale)
	float peak_hold;	// decaying peak, dBFS
};

void meter_init(struct meter_state *m);

//
// Measures n pre-AGC audio (or baseband magnitude) samples and updates
// dbfs/peak_hold. TODO: body.
//

void meter_update(struct meter_state *m, const float *samples, size_t n);

#endif // WEBSDR_METER_H
