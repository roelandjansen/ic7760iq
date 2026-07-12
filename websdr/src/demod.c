// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// demod.c  --  mode name table + passthrough demod (see demod.h TODOs).

#include <math.h>
#include <strings.h>	// strcasecmp

#include "demod.h"

static const char *g_mode_names[WS_MODE_COUNT] = {
	[WS_MODE_AM]  = "am",
	[WS_MODE_FM]  = "fm",
	[WS_MODE_CW]  = "cw",
	[WS_MODE_CWR] = "cwr",
	[WS_MODE_USB] = "usb",
	[WS_MODE_LSB] = "lsb",
};

//
// Sane default filter bandwidths per mode (Hz), used when demod_set_mode()
// is called with bw_hz == 0 (i.e. the browser only sent mode=, not bw=).
//

static uint32_t default_bw_hz(enum ws_mode m)
{
	switch (m) {
	case WS_MODE_AM:  return 6000;
	case WS_MODE_FM:  return 12000;
	case WS_MODE_CW:  return 300;
	case WS_MODE_CWR: return 300;
	case WS_MODE_USB: return 2400;
	case WS_MODE_LSB: return 2400;
	default:          return 2400;
	}
}

const char *ws_mode_name(enum ws_mode m)
{
	if (m < 0 || m >= WS_MODE_COUNT) return "?";
	return g_mode_names[m];
}

int ws_mode_from_name(const char *s, enum ws_mode *out)
{
	for (int m = 0; m < WS_MODE_COUNT; m++) {
		if (strcasecmp(s, g_mode_names[m]) == 0) {
			*out = (enum ws_mode)m;
			return 0;
		}
	}
	return -1;
}

void demod_init(struct demod_state *d, enum ws_mode mode, uint32_t bw_hz)
{
	d->cw_bfo_hz = 700.0;
	demod_set_mode(d, mode, bw_hz);
}

void demod_set_mode(struct demod_state *d, enum ws_mode mode, uint32_t bw_hz)
{
	d->mode = mode;
	d->bw_hz = bw_hz ? bw_hz : default_bw_hz(mode);
	// TODO: (re)initialise per-mode filter state here once it exists
	// (Hilbert FIR for USB/LSB, discriminator history for FM, DC-block
	// state for AM, narrow audio FIR for CW/CW-R) -- a mode switch
	// mid-session must not carry over stale state from the previous mode.
}

size_t demod_process(struct demod_state *d, const cf32_t *in, size_t n_in,
                      float *audio_out)
{
	// TODO: dispatch on d->mode to the real per-mode demod. Placeholder:
	// AM-style envelope magnitude for every mode, so downstream AGC/
	// meter/WS framing can be exercised before any mode is correct.
	// This is intentionally audible-but-wrong, not silence, so a
	// pipeline bug (wrong sample count, framing offset, etc) doesn't
	// hide behind "well it's silent because demod isn't done yet".
	(void)d;
	for (size_t k = 0; k < n_in; k++)
		audio_out[k] = sqrtf(in[k].i * in[k].i + in[k].q * in[k].q);
	return n_in;
}
