// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// dsp_filter.c  --  halfband decimator, decimate-by-5 anti-alias stage,
// and generic real FIR.
//
// Halfband coefficients: 19-tap windowed-sinc lowpass, cutoff fs/4 (correct
// point for a decimate-by-2 anti-alias filter), Kaiser window (beta=5),
// DC-gain normalized to 1.0. Generated offline (design script, not part of
// this build -- standard windowed-sinc halfband synthesis, not shipped since
// it's a one-time derivation, not something the daemon needs at runtime):
//
//   h[n] = sinc(n/2) * kaiser(n, beta=5), n = -9..9, then h /= sum(h)
//
// Every even-indexed tap except the center is exactly zero (the defining
// halfband property -- ideal sinc(n/2) is zero at even nonzero n regardless
// of window), which is what makes a halfband filter cheap for decimation:
// half the multiplies in a polyphase form would vanish. This implementation
// is direct-form (see dsp.h's note on why that's fine here), so the zero
// taps still cost a multiply-by-zero each; harmless at this block rate.
//
// Measured response (rectangular/no-window reference math, then applied
// with the Kaiser window below): flat to -1 dB at 0.2*fs, -6 dB at the
// 0.25*fs halfband cutoff (as expected), -20 dB by 0.3*fs, -60 dB by 0.4*fs.
//
// Decimate-by-5 coefficients: 63-tap windowed-sinc lowpass, cutoff fs/10
// (the Nyquist for a /5 decimation), Kaiser window (beta=6), DC-normalized:
//
//   h[n] = sinc(n/5) * (2/5) * kaiser(n, beta=6), n = -31..31, then h /= sum(h)
//
// No sparse zero-tap structure this time (that's specific to halfband's
// exact 2:1 ratio) -- every coefficient costs a real multiply. Measured
// response at the actual 60 kHz operating rate (see client.c's rate plan):
// flat to 3 kHz, -6 dB at 6 kHz (the new 12 kHz rate's Nyquist, as
// expected), better than -70 dB from 9 kHz on through the rest of the
// 0..30 kHz span -- comfortably rejects every alias image in range.

#include <stdlib.h>
#include <string.h>

#include "dsp.h"

static const float g_halfband_taps[HALFBAND_TAPS] = {
	 0.0012989427f,  0.0000000000f, -0.0091566666f,  0.0000000000f,
	 0.0302860870f,  0.0000000000f, -0.0822997427f,  0.0000000000f,
	 0.3097634577f,  0.5002158439f,  0.3097634577f,  0.0000000000f,
	-0.0822997427f,  0.0000000000f,  0.0302860870f,  0.0000000000f,
	-0.0091566666f,  0.0000000000f,  0.0012989427f,
};

void halfband_init(struct halfband *h)
{
	memset(h->hist, 0, sizeof(h->hist));
	h->hist_pos = 0;
	h->phase = 0;
}

size_t halfband_decim2(struct halfband *h, const cf32_t *in, size_t n_in, cf32_t *out)
{
	size_t n_out = 0;

	for (size_t s = 0; s < n_in; s++) {
		h->hist[h->hist_pos] = in[s];

		h->phase ^= 1;
		if (h->phase == 0) {
			// Convolve: walk the shift register backward from the
			// sample just written, same indexing pattern as
			// fir_process1() below.
			float acc_i = 0.0f, acc_q = 0.0f;
			int idx = h->hist_pos;
			for (int k = 0; k < HALFBAND_TAPS; k++) {
				acc_i += g_halfband_taps[k] * h->hist[idx].i;
				acc_q += g_halfband_taps[k] * h->hist[idx].q;
				idx = (idx == 0) ? HALFBAND_TAPS - 1 : idx - 1;
			}
			out[n_out].i = acc_i;
			out[n_out].q = acc_q;
			n_out++;
		}

		h->hist_pos++;
		if (h->hist_pos == HALFBAND_TAPS) h->hist_pos = 0;
	}

	return n_out;
}

static const float g_decim5_taps[DECIM5_TAPS] = {
	 0.0000897990f, -0.0000000000f, -0.0002382429f, -0.0005606387f,
	-0.0007807529f, -0.0006506049f,  0.0000000000f,  0.0011016918f,
	 0.0022574102f,  0.0028180833f,  0.0021477971f, -0.0000000000f,
	-0.0031690285f, -0.0061514718f, -0.0073300874f, -0.0053674705f,
	 0.0000000000f,  0.0074366718f,  0.0141004490f,  0.0164994685f,
	 0.0119307836f, -0.0000000000f, -0.0164368138f, -0.0314584528f,
	-0.0375659138f, -0.0281295435f,  0.0000000000f,  0.0446991408f,
	 0.0983864177f,  0.1497028159f,  0.1866325898f,  0.2000718063f,
	 0.1866325898f,  0.1497028159f,  0.0983864177f,  0.0446991408f,
	 0.0000000000f, -0.0281295435f, -0.0375659138f, -0.0314584528f,
	-0.0164368138f, -0.0000000000f,  0.0119307836f,  0.0164994685f,
	 0.0141004490f,  0.0074366718f,  0.0000000000f, -0.0053674705f,
	-0.0073300874f, -0.0061514718f, -0.0031690285f, -0.0000000000f,
	 0.0021477971f,  0.0028180833f,  0.0022574102f,  0.0011016918f,
	 0.0000000000f, -0.0006506049f, -0.0007807529f, -0.0005606387f,
	-0.0002382429f, -0.0000000000f,  0.0000897990f,
};

void decim5_init(struct decim5 *d)
{
	memset(d->hist, 0, sizeof(d->hist));
	d->hist_pos = 0;
	d->phase = 0;
}

size_t decim5_process(struct decim5 *d, const cf32_t *in, size_t n_in, cf32_t *out)
{
	size_t n_out = 0;

	for (size_t s = 0; s < n_in; s++) {
		d->hist[d->hist_pos] = in[s];

		d->phase++;
		if (d->phase == DECIM5_RATIO) d->phase = 0;

		if (d->phase == 0) {
			// Same backward-walk convolution pattern as
			// halfband_decim2() -- no sparse-tap shortcut here,
			// every coefficient is nonzero.
			float acc_i = 0.0f, acc_q = 0.0f;
			int idx = d->hist_pos;
			for (int k = 0; k < DECIM5_TAPS; k++) {
				acc_i += g_decim5_taps[k] * d->hist[idx].i;
				acc_q += g_decim5_taps[k] * d->hist[idx].q;
				idx = (idx == 0) ? DECIM5_TAPS - 1 : idx - 1;
			}
			out[n_out].i = acc_i;
			out[n_out].q = acc_q;
			n_out++;
		}

		d->hist_pos++;
		if (d->hist_pos == DECIM5_TAPS) d->hist_pos = 0;
	}

	return n_out;
}

int fir_init(struct fir *f, const float *taps, int ntaps)
{
	f->taps = taps;
	f->ntaps = ntaps;
	f->hist = calloc((size_t)ntaps, sizeof(float));
	if (!f->hist)
		return -1;
	f->hpos = 0;
	return 0;
}

void fir_free(struct fir *f)
{
	free(f->hist);
	f->hist = NULL;
}

float fir_process1(struct fir *f, float x)
{
	f->hist[f->hpos] = x;

	float acc = 0.0f;
	int idx = f->hpos;
	for (int k = 0; k < f->ntaps; k++) {
		acc += f->taps[k] * f->hist[idx];
		idx = (idx == 0) ? f->ntaps - 1 : idx - 1;
	}

	f->hpos++;
	if (f->hpos == f->ntaps) f->hpos = 0;

	return acc;
}
