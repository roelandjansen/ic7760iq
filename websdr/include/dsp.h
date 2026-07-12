// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// dsp.h  --  NCO / decimation / FIR building blocks shared by all demods.
//
// The per-client chain is: wideband CS16 -> NCO mix to baseband -> halfband
// decimate cascade -> mode demod (demod.h) -> audio FIR/AGC -> PCM16 out.
// This header is the reusable, mode-independent half of that chain.
//
// TODO (loose parts, not yet filled in):
//   - halfband filter taps (currently a placeholder passthrough in
//     dsp_filter.c -- no actual anti-alias filtering happens yet)
//   - pick cascade depth for 1.92 MSps -> ~12-48 kHz depending on mode

#ifndef WEBSDR_DSP_H
#define WEBSDR_DSP_H

#include <stddef.h>
#include <stdint.h>

//
// Baseband complex sample. float, not double: this runs per-sample per-
// client in real time: keep it cheap.
//

typedef struct {
	float i;
	float q;
} cf32_t;

//
// NCO (numerically controlled oscillator) -- the per-client digital
// downconverter. phase_inc is recomputed whenever the client changes its
// requested offset frequency (control.h CTL freq= field).
//

struct nco {
	double phase;		// radians, wraps at +/- 2*pi
	double phase_inc;	// radians/sample
};

void nco_init(struct nco *n, double freq_offset_hz, double sample_rate_hz);
void nco_set_freq(struct nco *n, double freq_offset_hz, double sample_rate_hz);

//
// Mix n_samples of wideband CS16 (interleaved I16 Q16) down to baseband,
// writing n_samples cf32_t to out. Pure rotation, no filtering/decimation --
// callers cascade halfband_decim2() afterward.
//

void nco_mix(struct nco *n, const int16_t *in_iq, cf32_t *out, size_t n_samples);

//
// Halfband decimate-by-2 stage. Cascade K of these for a 2^K decimation
// ratio (e.g. two stages: 1.92 MSps -> 480 kSps; pick enough stages to land
// near the target rate for each mode's bandwidth before mode-specific
// filtering narrows further).
//

#define HALFBAND_TAPS 15	// placeholder tap count; TODO: real coefficients

struct halfband {
	cf32_t hist[HALFBAND_TAPS];
	int    hist_pos;
};

void halfband_init(struct halfband *h);

//
// Consumes n_in samples from in, writes up to n_in/2 samples to out.
// Returns n_out. TODO: currently a naive pick-every-other-sample
// (no anti-alias filtering) -- correct behaviour needs HALFBAND_TAPS real
// coefficients convolved before the decimate-by-2 pick.
//

size_t halfband_decim2(struct halfband *h, const cf32_t *in, size_t n_in, cf32_t *out);

//
// Generic real-valued FIR, used post-demod for audio-band shaping (CW
// narrow filter, SSB audio bandpass, de-emphasis for FM, etc).
//

struct fir {
	const float *taps;
	int          ntaps;
	float       *hist;	// ring, ntaps long
	int          hpos;
};

int   fir_init(struct fir *f, const float *taps, int ntaps);
void  fir_free(struct fir *f);
float fir_process1(struct fir *f, float x);

#endif // WEBSDR_DSP_H
