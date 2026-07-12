// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// demod.h  --  mode selection and per-client demodulator state.
//
// TODO (loose parts, not yet filled in):
//   - AM: envelope detector (sqrt(i^2+q^2)) + DC block
//   - FM: quadrature discriminator + de-emphasis
//   - USB/LSB: filter-method SSB (Hilbert FIR, add/subtract sidebands)
//   - CW/CW-R: product detector against cw_bfo_hz, narrow audio FIR
// Until those land, demod_process() is a measurement passthrough (see
// demod.c) so the pipeline (NCO -> decimate -> demod -> AGC -> WS audio
// frame) can be exercised end to end before any single mode is correct.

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
// Per-client demod state. bw_hz is the requested filter bandwidth (control.h
// CTL bw= field), clamped to a sane per-mode range by demod_set_mode().
//

struct demod_state {
	enum ws_mode mode;
	uint32_t     bw_hz;
	double       cw_bfo_hz;	// CW/CW-R offset tone, default 700 Hz

	// TODO: Hilbert FIR state (USB/LSB), discriminator history (FM),
	// envelope/DC-block state (AM), narrow audio FIR (CW/CW-R)
};

void demod_init(struct demod_state *d, enum ws_mode mode, uint32_t bw_hz);
void demod_set_mode(struct demod_state *d, enum ws_mode mode, uint32_t bw_hz);

//
// Consumes n_in baseband complex samples (post-NCO, post-decimate) and
// writes up to n_in real audio samples to audio_out. Returns n_out.
//
// TODO: currently outputs |I,Q| magnitude regardless of mode (AM-only
// passthrough) -- placeholder so the pipeline produces audible-shaped data
// (silence/noise floor) rather than nothing while the real per-mode demod
// is implemented.
//

size_t demod_process(struct demod_state *d, const cf32_t *in, size_t n_in,
                      float *audio_out);

#endif // WEBSDR_DEMOD_H
