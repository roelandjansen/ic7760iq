// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// demod.h  --  mode selection and per-client demodulator state.
//
// demod_process() operates on baseband complex samples that have *already*
// been decimated down near WS_CLIENT_AUDIO_RATE_HZ (client.c now decimates
// before demod, not after -- see its rate-plan comment for why: the Hilbert
// FIR used for USB/LSB/CW/CW-R needs to run near audio rate to have a flat
// response across the voice/CW band with a reasonably small tap count; at
// the ~480 kHz intermediate rate the same filter's passband would barely
// reach a few kHz). Input and output sample counts are equal (1:1) -- no
// further rate change happens inside demod_process().
//
// AM/FM/USB/LSB/CW/CW-R are all implemented (see demod.c for the DSP and
// its design notes for the Hilbert FIR coefficients). Known limitations,
// not yet addressed:
//   - Hilbert FIR (USB/LSB/CW/CW-R) rolls off below ~400 Hz at the nominal
//     12 kHz operating rate -- fine for CW pitch and most voice content,
//     soft on the low end of a wide SSB passband.
//   - the generic post-demod audio filter (bw_hz-controlled) is a single
//     one-pole IIR: real, but a gentle 6 dB/octave rolloff, not a proper
//     narrow CW/SSB brick-wall. Adequate for "narrower/wider" as a control,
//     not yet a match for a real crystal filter.

#ifndef WEBSDR_DEMOD_H
#define WEBSDR_DEMOD_H

#include <stddef.h>
#include <stdint.h>
#include "dsp.h"

//
// Modes
//

enum ws_mode {
	WS_MODE_AM = 0,
	WS_MODE_FM,
	WS_MODE_CW,
	WS_MODE_CWR,
	WS_MODE_USB,
	WS_MODE_LSB,
	WS_MODE_COUNT
};

const char *ws_mode_name(enum ws_mode m);

//
// Parses a control.h mode= token (case-insensitive: "am","fm","cw","cwr",
// "usb","lsb"). Returns 0 and sets *out on match, -1 on unrecognised text.
//

int ws_mode_from_name(const char *s, enum ws_mode *out);

//
// Hilbert transformer length (USB/LSB/CW/CW-R shared SSB core). Odd,
// antisymmetric, every even-indexed tap zero (including the center) --
// see demod.c for the coefficient table and the frequency-response
// numbers this was verified against.
//

#define HILBERT_TAPS  31
#define HILBERT_DELAY ((HILBERT_TAPS - 1) / 2)	// matching group delay for the I-channel

struct demod_state {
	enum ws_mode mode;
	uint32_t     bw_hz;
	double       cw_bfo_hz;		// CW/CW-R pitch, default 700 Hz
	double       sample_rate_hz;	// rate demod_process operates at (post-decimate)

	// AM: envelope + one-pole DC block
	float am_dc_prev_x;
	float am_dc_prev_y;

	// FM: quadrature discriminator + one-pole de-emphasis (50 us, EU)
	cf32_t fm_prev;
	float  fm_deemph_state;
	float  fm_deemph_alpha;

	// USB/LSB/CW/CW-R shared SSB core: optional BFO pre-shift (CW/CW-R
	// only; phase_inc == 0 for USB/LSB), Hilbert transform of Q, and a
	// pure delay line on I to match the Hilbert FIR's group delay.
	struct nco  bfo;
	int         upper_sideband;	// 1: audio = I_delayed - Hilbert(Q) (USB/CW)
					// 0: audio = I_delayed + Hilbert(Q) (LSB/CW-R)
	float       hilbert_hist[HILBERT_TAPS];
	int         hilbert_hpos;
	float       idelay[HILBERT_DELAY];
	int         idelay_pos;

	// Generic post-demod audio shaping, all modes: one-pole LPF at bw_hz.
	float audio_lpf_state;
	float audio_lpf_alpha;
};

void demod_init(struct demod_state *d, enum ws_mode mode, uint32_t bw_hz,
                 double sample_rate_hz);
void demod_set_mode(struct demod_state *d, enum ws_mode mode, uint32_t bw_hz);

//
// Consumes n_in baseband complex samples (post-NCO, post-decimate, at
// d->sample_rate_hz) and writes n_in real audio samples to audio_out
// (always 1:1 -- see the file header). Returns n_in.
//

size_t demod_process(struct demod_state *d, const cf32_t *in, size_t n_in,
                      float *audio_out);

#endif // WEBSDR_DEMOD_H
