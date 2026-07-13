// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// agc.h  --  per-client audio AGC, applied after demod, before PCM encode.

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
// In-place gain adjustment of n audio samples: per-sample envelope-follow
// toward a gain that would put |audio[k]| at target_level, smoothed by
// attack_coeff (gain falling, i.e. signal got louder) or decay_coeff (gain
// rising, i.e. signal got quieter or silent), clamped to max_gain.
//

void agc_apply(struct agc_state *a, float *audio, size_t n);

#endif // WEBSDR_AGC_H
