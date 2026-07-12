// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// agc.h  --  per-client audio AGC, applied after demod, before PCM encode.
//
// TODO (loose part, not yet filled in): agc_apply() body -- attack/decay
// envelope follower driving a smoothed gain toward target_level. Structure
// and coefficients (computed from sample rate) are set up in agc_init() so
// the shape of the state is fixed now; only the per-sample math is missing.

#ifndef WEBSDR_AGC_H
#define WEBSDR_AGC_H

#include <stddef.h>

struct agc_state {
	float gain;		// current applied gain, linear
	float attack_coeff;	// per-sample smoothing factor, gain falling (loud -> quiet)
	float decay_coeff;	// per-sample smoothing factor, gain rising (quiet -> loud)
	float target_level;	// desired output RMS, linear (e.g. 0.25)
	float max_gain;		// ceiling, prevents full-mute noise floor blowup
};

//
// attack_ms/decay_ms are conventional AGC time constants; audio_rate_hz is
// the client's post-demod audio sample rate (WS_CLIENT_AUDIO_RATE_HZ).
//

void agc_init(struct agc_state *a, float audio_rate_hz);

//
// In-place gain adjustment of n audio samples. TODO: body.
//

void agc_apply(struct agc_state *a, float *audio, size_t n);

#endif // WEBSDR_AGC_H
