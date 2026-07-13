// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// demod.c  --  mode name table + per-mode demodulators.
//
// USB/LSB/CW/CW-R share one "SSB core": a 31-tap Hilbert transformer on Q,
// a matching pure-delay line on I, and audio = I_delayed -+ Hilbert(Q). CW
// and CW-R additionally pre-rotate the baseband by +-cw_bfo_hz with a small
// BFO NCO before the same select, so a carrier the user has tuned exactly
// onto (0 Hz baseband) comes out as an audible cw_bfo_hz tone rather than
// silence. Sign convention (which rotation direction + which sideband
// select produces +cw_bfo_hz, not -cw_bfo_hz) was picked empirically
// against websdr/test/ssb_check.c, not derived by hand -- see that file
// for the verification a change here should be re-run against.
//
// Hilbert FIR: 31 taps, ideal antisymmetric coefficients h[n] = 2/(pi*n)
// for odd n (0 for even n including the center), Kaiser window (beta=5).
// Verified response at the ~12 kHz nominal operating rate (see dsp_filter.c
// for the equivalent halfband verification methodology): |H|=0.99..1.00
// and phase=-90 deg from 600 Hz to beyond 5 kHz, softening to 0.71 at
// 300 Hz and 0.39 at 150 Hz -- flat across CW pitch and most of the SSB
// voice band, soft on the low end of a wide SSB passband (documented as a
// known limitation in demod.h).

#include <math.h>
#include <string.h>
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

// h[n] = 2/(pi*n) for odd n, n = -15..15, windowed (Kaiser beta=5) and
// laid out taps[k] = h[k - HILBERT_TAPS/2] -- same indexing convention as
// dsp_filter.c's halfband table, so the same backward-walk convolution
// pattern applies (see hilbert_push() below).
static const float g_hilbert_taps[HILBERT_TAPS] = {
	-0.0015580587f,  0.0000000000f, -0.0058892407f,  0.0000000000f,
	-0.0144073145f,  0.0000000000f, -0.0293484289f,  0.0000000000f,
	-0.0545040978f,  0.0000000000f, -0.0987170763f,  0.0000000000f,
	-0.1939170318f,  0.0000000000f, -0.6303255787f,  0.0000000000f,
	 0.6303255787f,  0.0000000000f,  0.1939170318f,  0.0000000000f,
	 0.0987170763f,  0.0000000000f,  0.0545040978f,  0.0000000000f,
	 0.0293484289f,  0.0000000000f,  0.0144073145f,  0.0000000000f,
	 0.0058892407f,  0.0000000000f,  0.0015580587f,
};

//
// Sane default filter bandwidths per mode (Hz). For AM/FM this is a
// post-demod audio lowpass cutoff (not the RF channel width); for
// USB/LSB/CW/CW-R it's the SSB-core lowpass applied after sideband select.
//

static uint32_t default_bw_hz(enum ws_mode m)
{
	switch (m) {
	case WS_MODE_AM:  return 3000;
	case WS_MODE_FM:  return 5000;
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

//
// One-pole coefficient from a cutoff frequency: y[n] += alpha*(x[n]-y[n-1]).
// Valid for fc well below fs/2, which every use here satisfies.
//

static float onepole_alpha(double fc_hz, double fs_hz)
{
	return (float)(1.0 - exp(-2.0 * M_PI * fc_hz / fs_hz));
}

static float audio_lpf_apply(struct demod_state *d, float x)
{
	d->audio_lpf_state += d->audio_lpf_alpha * (x - d->audio_lpf_state);
	return d->audio_lpf_state;
}

//
// Hilbert transform of one Q sample; same backward-walk convolution shape
// as dsp_filter.c's halfband_decim2(), just not decimating.
//

static float hilbert_push(struct demod_state *d, float q_in)
{
	d->hilbert_hist[d->hilbert_hpos] = q_in;

	float acc = 0.0f;
	int idx = d->hilbert_hpos;
	for (int k = 0; k < HILBERT_TAPS; k++) {
		acc += g_hilbert_taps[k] * d->hilbert_hist[idx];
		idx = (idx == 0) ? HILBERT_TAPS - 1 : idx - 1;
	}

	d->hilbert_hpos++;
	if (d->hilbert_hpos == HILBERT_TAPS) d->hilbert_hpos = 0;
	return acc;
}

//
// Pure delay of HILBERT_DELAY samples on I, to match the Hilbert FIR's
// group delay so I and Hilbert(Q) line up before combining.
//

static float idelay_push(struct demod_state *d, float i_in)
{
	float oldest = d->idelay[d->idelay_pos];
	d->idelay[d->idelay_pos] = i_in;
	d->idelay_pos++;
	if (d->idelay_pos == HILBERT_DELAY) d->idelay_pos = 0;
	return oldest;
}

//
// (Re)initialise the state specific to the *new* mode. Called from
// demod_set_mode() only when the mode actually changes, so switching
// bandwidth mid-session doesn't reset a filter that's mid-flight.
//

static void reset_mode_state(struct demod_state *d)
{
	d->am_dc_prev_x = 0.0f;
	d->am_dc_prev_y = 0.0f;

	d->fm_prev.i = 1.0f;	// unit magnitude placeholder; avoids a div-by-zero-ish
	d->fm_prev.q = 0.0f;	// glitch on the very first discriminator sample
	d->fm_deemph_state = 0.0f;

	memset(d->hilbert_hist, 0, sizeof(d->hilbert_hist));
	d->hilbert_hpos = 0;
	memset(d->idelay, 0, sizeof(d->idelay));
	d->idelay_pos = 0;

	double bfo_freq = 0.0;
	switch (d->mode) {
	case WS_MODE_USB: d->upper_sideband = 1; bfo_freq = 0.0;           break;
	case WS_MODE_LSB: d->upper_sideband = 0; bfo_freq = 0.0;           break;
	// nco_rotate1 uses the same downshift convention as the main tuning
	// NCO (positive freq shifts content DOWN -- see nco_set_freq). To
	// move a carrier sitting at 0 Hz baseband UP to +cw_bfo_hz (so the
	// upper-sideband select passes it instead of rejecting it), the BFO
	// freq must be *negative* cw_bfo_hz, not positive -- verified
	// against websdr/test/ssb_check.c, not just reasoned by hand (this
	// exact sign was wrong on the first pass).
	case WS_MODE_CW:  d->upper_sideband = 1; bfo_freq = -d->cw_bfo_hz; break;
	case WS_MODE_CWR: d->upper_sideband = 0; bfo_freq = d->cw_bfo_hz;  break;
	default: break;	// AM/FM don't use the SSB core
	}
	nco_init(&d->bfo, bfo_freq, d->sample_rate_hz);

	d->audio_lpf_state = 0.0f;
}

void demod_init(struct demod_state *d, enum ws_mode mode, uint32_t bw_hz,
                 double sample_rate_hz)
{
	memset(d, 0, sizeof(*d));
	d->cw_bfo_hz = 700.0;
	d->sample_rate_hz = sample_rate_hz;
	d->mode = mode;	// so reset_mode_state()'s switch below sees the real mode
	d->bw_hz = bw_hz ? bw_hz : default_bw_hz(mode);
	d->fm_deemph_alpha = onepole_alpha(1.0 / (2.0 * M_PI * 50e-6), sample_rate_hz);
	d->audio_lpf_alpha = onepole_alpha(d->bw_hz, sample_rate_hz);
	reset_mode_state(d);
}

void demod_set_mode(struct demod_state *d, enum ws_mode mode, uint32_t bw_hz)
{
	int mode_changed = (mode != d->mode);

	d->mode = mode;
	d->bw_hz = bw_hz ? bw_hz : default_bw_hz(mode);
	d->audio_lpf_alpha = onepole_alpha(d->bw_hz, d->sample_rate_hz);

	if (mode_changed)
		reset_mode_state(d);
}

size_t demod_process(struct demod_state *d, const cf32_t *in, size_t n_in,
                      float *audio_out)
{
	switch (d->mode) {

	case WS_MODE_AM:
		for (size_t k = 0; k < n_in; k++) {
			float mag = sqrtf(in[k].i * in[k].i + in[k].q * in[k].q);
			// one-pole DC block: y = x - x_prev + R*y_prev
			float y = mag - d->am_dc_prev_x + 0.995f * d->am_dc_prev_y;
			d->am_dc_prev_x = mag;
			d->am_dc_prev_y = y;
			audio_out[k] = audio_lpf_apply(d, y);
		}
		break;

	case WS_MODE_FM:
		for (size_t k = 0; k < n_in; k++) {
			// Quadrature discriminator: angle of x[n]*conj(x[n-1]).
			float pr = in[k].i * d->fm_prev.i + in[k].q * d->fm_prev.q;
			float pi = in[k].q * d->fm_prev.i - in[k].i * d->fm_prev.q;
			d->fm_prev = in[k];

			float disc = atan2f(pi, pr);	// radians, -pi..pi
			// TODO: this normalizes purely by range (-1..1), not by
			// an actual deviation constant -- adequate to prove the
			// pipeline, not calibrated against a real deviation spec.
			float raw = disc / (float)M_PI;

			d->fm_deemph_state += d->fm_deemph_alpha * (raw - d->fm_deemph_state);
			audio_out[k] = audio_lpf_apply(d, d->fm_deemph_state);
		}
		break;

	case WS_MODE_USB:
	case WS_MODE_LSB:
	case WS_MODE_CW:
	case WS_MODE_CWR:
		for (size_t k = 0; k < n_in; k++) {
			cf32_t x = in[k];
			if (d->bfo.phase_inc != 0.0)
				nco_rotate1(&d->bfo, x, &x);

			float i_del = idelay_push(d, x.i);
			float hq    = hilbert_push(d, x.q);

			float sel = d->upper_sideband ? (i_del - hq) : (i_del + hq);
			audio_out[k] = audio_lpf_apply(d, sel);
		}
		break;

	default:
		memset(audio_out, 0, n_in * sizeof(float));
		break;
	}

	return n_in;
}
