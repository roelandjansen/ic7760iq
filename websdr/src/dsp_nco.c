// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// dsp_nco.c  --  digital downconverter: shift a requested offset to baseband.

#include <math.h>

#include "dsp.h"

#define WS_TWO_PI (2.0 * M_PI)

void nco_init(struct nco *n, double freq_offset_hz, double sample_rate_hz)
{
	n->phase = 0.0;
	nco_set_freq(n, freq_offset_hz, sample_rate_hz);
}

void nco_set_freq(struct nco *n, double freq_offset_hz, double sample_rate_hz)
{
	// Negative sign: mixing by e^{-j*2*pi*f*t} moves +f content down to
	// baseband (a client asking for +offset_hz wants the signal that
	// currently sits above center shifted down to 0).
	n->phase_inc = -WS_TWO_PI * freq_offset_hz / sample_rate_hz;
}

void nco_mix(struct nco *n, const int16_t *in_iq, cf32_t *out, size_t n_samples)
{
	double phase = n->phase;
	const double inc = n->phase_inc;

	for (size_t k = 0; k < n_samples; k++) {
		float i = (float)in_iq[2 * k + 0];
		float q = (float)in_iq[2 * k + 1];

		float c = (float)cos(phase);
		float s = (float)sin(phase);

		// (I + jQ) * (cos(phase) + j*sin(phase))
		out[k].i = i * c - q * s;
		out[k].q = i * s + q * c;

		phase += inc;
		if (phase > M_PI)  phase -= WS_TWO_PI;
		if (phase < -M_PI) phase += WS_TWO_PI;
	}

	n->phase = phase;
}

void nco_rotate1(struct nco *n, cf32_t in, cf32_t *out)
{
	float c = (float)cos(n->phase);
	float s = (float)sin(n->phase);

	out->i = in.i * c - in.q * s;
	out->q = in.i * s + in.q * c;

	n->phase += n->phase_inc;
	if (n->phase > M_PI)  n->phase -= WS_TWO_PI;
	if (n->phase < -M_PI) n->phase += WS_TWO_PI;
}
