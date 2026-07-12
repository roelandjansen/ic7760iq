// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// dsp_filter.c  --  halfband decimator (placeholder) + generic real FIR.

#include <stdlib.h>
#include <string.h>

#include "dsp.h"

void halfband_init(struct halfband *h)
{
	memset(h->hist, 0, sizeof(h->hist));
	h->hist_pos = 0;
}

size_t halfband_decim2(struct halfband *h, const cf32_t *in, size_t n_in, cf32_t *out)
{
	// TODO: this is a naive decimate-by-2 (every other sample, no
	// filtering) -- it will alias. Real halfband coefficients + a
	// convolution over h->hist need to land here before any mode's
	// audio is trustworthy. Kept as pick-every-other for now purely so
	// the pipeline has a defined sample rate at each stage while the
	// rest of the chain (WS framing, control, client lifecycle) is
	// brought up and tested.
	(void)h;

	size_t n_out = n_in / 2;
	for (size_t k = 0; k < n_out; k++)
		out[k] = in[2 * k];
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
