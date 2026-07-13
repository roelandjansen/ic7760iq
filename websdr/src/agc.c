// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// agc.c  --  attack/decay gain-based AGC.
//
// "Gain-based" rather than a classical analog-style envelope-follow-then-
// divide compressor: each sample computes the linear gain that would put
// |audio[k]| exactly at target_level, then smooths the *gain* toward that
// value with attack_coeff (moving down, i.e. signal got louder -- fast, so
// a strong signal doesn't clip/blast) or decay_coeff (moving up, i.e.
// signal got quieter or silent -- slow, so gain doesn't pump audibly
// between words or during CW gaps). This is the same shape used by most
// SDR AGCs (e.g. CuteSDR-derived implementations).

#include <math.h>

#include "agc.h"

#define AGC_ATTACK_MS  5.0f	// fast: clamp down quickly on a loud signal
#define AGC_DECAY_MS   500.0f	// slow: don't pump the noise floor up between words
#define AGC_TARGET     0.25f	// linear, headroom below full scale
#define AGC_MAX_GAIN   64.0f
#define AGC_NOISE_FLOOR 1e-6f	// below this, treat as silence -> gain drifts to max_gain

void agc_init(struct agc_state *a, float audio_rate_hz)
{
	a->gain = 1.0f;
	a->target_level = AGC_TARGET;
	a->max_gain = AGC_MAX_GAIN;

	// Standard one-pole smoothing coefficient from a millisecond time
	// constant: coeff = exp(-1 / (tau_s * rate)).
	a->attack_coeff = expf(-1.0f / (AGC_ATTACK_MS * 0.001f * audio_rate_hz));
	a->decay_coeff  = expf(-1.0f / (AGC_DECAY_MS  * 0.001f * audio_rate_hz));
}

void agc_apply(struct agc_state *a, float *audio, size_t n)
{
	for (size_t k = 0; k < n; k++) {
		float level = fabsf(audio[k]);

		float desired_gain = (level > AGC_NOISE_FLOOR)
		                    ? a->target_level / level
		                    : a->max_gain;
		if (desired_gain > a->max_gain) desired_gain = a->max_gain;

		float coeff = (desired_gain < a->gain) ? a->attack_coeff : a->decay_coeff;
		a->gain = coeff * a->gain + (1.0f - coeff) * desired_gain;

		float y = audio[k] * a->gain;
		if (y > 1.0f) y = 1.0f;
		if (y < -1.0f) y = -1.0f;
		audio[k] = y;
	}
}
