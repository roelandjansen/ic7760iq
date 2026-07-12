// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// agc.c  --  see agc.h TODO: agc_apply() body not yet implemented.

#include <math.h>

#include "agc.h"

#define AGC_ATTACK_MS  5.0f	// fast: clamp down quickly on a loud signal
#define AGC_DECAY_MS   500.0f	// slow: don't pump the noise floor up between words
#define AGC_TARGET     0.25f	// linear, headroom below full scale
#define AGC_MAX_GAIN   64.0f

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
	// TODO: envelope-follow |audio[k]|, compare to target_level, and
	// smooth a->gain toward the level needed to reach it -- attack_coeff
	// when the required gain is falling (signal got louder), decay_coeff
	// when rising (signal got quieter) -- then audio[k] *= a->gain,
	// clamped to max_gain. Passthrough (gain 1.0, untouched) until then.
	(void)a;
	(void)audio;
	(void)n;
}
