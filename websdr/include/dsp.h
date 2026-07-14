// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// dsp.h  --  NCO / decimation / FIR building blocks shared by all demods.
//
// The per-client chain is: wideband CS16 -> NCO mix to baseband -> halfband
// decimate cascade -> mode demod (demod.h) -> audio FIR/AGC -> PCM16 out.
// This header is the reusable, mode-independent half of that chain.
//
// TODO (loose parts, not yet filled in):
//   - none in this header. AGC (agc.c), meter (meter.c), waterfall FFT
//     (waterfall.c), halfband_decim2(), and decim5_process() are all real.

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
// Single-sample complex rotate, advancing phase by one step -- used for the
// CW/CW-R BFO shift in demod.c, which needs to rotate an already-baseband
// cf32_t stream (nco_mix's contract is fixed to raw CS16 input, hence a
// separate small entry point rather than overloading it).
//

void nco_rotate1(struct nco *n, cf32_t in, cf32_t *out);

//
// Halfband decimate-by-2 stage. Cascade K of these for a 2^K decimation
// ratio (e.g. two stages: 1.92 MSps -> 480 kSps; pick enough stages to land
// near the target rate for each mode's bandwidth before mode-specific
// filtering narrows further).
//
// 19-tap windowed-sinc halfband lowpass (Kaiser, beta=5), cutoff at fs/4 --
// see dsp_filter.c for the coefficient table and design notes. Direct-form
// convolution over a shift register, not polyphase: correct, and cheap
// enough at these block sizes/client counts (see iqbus.h's equivalent
// note on iqbus's mutex vs lock-free tradeoff) -- a polyphase form that
// skips the always-zero even-index taps would roughly halve the multiply
// count if profiling ever shows this stage matters.
//

#define HALFBAND_TAPS 19

struct halfband {
	cf32_t hist[HALFBAND_TAPS];	// shift register of raw (pre-decimate) input
	int    hist_pos;
	int    phase;			// 0/1, toggles per input sample; emit on 0
};

void halfband_init(struct halfband *h);

//
// Consumes n_in samples from in, writes up to n_in/2 samples to out
// (exactly n_in/2, rounding down if n_in is odd across calls -- phase
// carries over between calls via h->phase, so an odd n_in on one call
// does not desync the overall decimation). Returns n_out.
//

size_t halfband_decim2(struct halfband *h, const cf32_t *in, size_t n_in, cf32_t *out);

//
// Decimate-by-5 anti-alias stage -- the non-power-of-2 remainder of
// 1.92 MSps / 12 kHz = 160 = 2^5 * 5. Five halfband_decim2() stages handle
// the 2^5=32 part (1.92 MSps -> 60 kSps); this handles the final *5 down to
// exactly 12 kHz, with a real windowed-sinc lowpass rather than the old
// unfiltered stride pick.
//
// 63-tap windowed-sinc lowpass (Kaiser, beta=6), cutoff at fs/10 (the new
// Nyquist for a /5 decimation) -- see dsp_filter.c for the coefficient
// table and design notes. Same direct-form shift-register convolution
// shape as halfband_decim2(), just not restricted to a halfband's sparse
// tap pattern (decimate-by-5 has no equivalent "every other tap is zero"
// structure to exploit).
//

#define DECIM5_TAPS  63
#define DECIM5_RATIO 5

struct decim5 {
	cf32_t hist[DECIM5_TAPS];	// shift register of raw (pre-decimate) input
	int    hist_pos;
	int    phase;			// 0..DECIM5_RATIO-1, emit on 0
};

void decim5_init(struct decim5 *d);

//
// Consumes n_in samples from in, writes up to n_in/5 samples to out (phase
// carries over between calls, same contract as halfband_decim2()). Returns
// n_out.
//

size_t decim5_process(struct decim5 *d, const cf32_t *in, size_t n_in, cf32_t *out);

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
