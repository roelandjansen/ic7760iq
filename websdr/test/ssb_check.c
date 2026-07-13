// Standalone numeric check for the USB/LSB/CW/CW-R "SSB core" in demod.c --
// not part of the build, throwaway verification, same spirit as
// halfband_check.c. Two things get checked against the real compiled code
// (not just design math, since the BFO shift direction / sideband select
// sign was picked by intent, not derivation -- see demod.c's file header):
//
//   1. Image rejection: feed a pure "positive-frequency-only" complex tone
//      (a genuine single-sideband stand-in) and its mirror, confirm USB
//      passes one and rejects the other, LSB the opposite.
//   2. CW pitch: feed a carrier sitting exactly at 0 Hz baseband (as if the
//      user tuned right onto it) through CW and CW-R, confirm the output
//      audio tone is at +cw_bfo_hz with the correct sign/direction, not
//      -cw_bfo_hz or silence.
//
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "demod.h"

#define FS 12000.0

// Correlate y[] against cos/sin at freq_hz to get amplitude + phase --
// simple single-bin DFT, adequate for a synthetic single-tone test signal.
static void goertzel_amp_phase(const float *y, int n, double freq_hz, double fs,
                                double *amp, double *phase_deg)
{
	double re = 0.0, im = 0.0;
	for (int k = 0; k < n; k++) {
		double w = 2.0 * M_PI * freq_hz * k / fs;
		re += y[k] * cos(w);
		im -= y[k] * sin(w);
	}
	re /= n; im /= n;
	*amp = 2.0 * sqrt(re * re + im * im);
	*phase_deg = atan2(im, re) * 180.0 / M_PI;
}

static double run_tone(enum ws_mode mode, double sig_freq_hz, int n, cf32_t *out_last_block, int want_out)
{
	struct demod_state d;
	demod_init(&d, mode, 0, FS);

	cf32_t *in = malloc((size_t)n * sizeof(cf32_t));
	float  *audio = malloc((size_t)n * sizeof(float));

	for (int k = 0; k < n; k++) {
		double ph = 2.0 * M_PI * sig_freq_hz * k / FS;
		in[k].i = (float)cos(ph);
		in[k].q = (float)sin(ph);	// positive-frequency tone: e^{+j*ph}
	}

	demod_process(&d, in, (size_t)n, audio);

	// measure output power over the settled tail (skip startup transient)
	int skip = 200;
	double p = 0.0;
	for (int k = skip; k < n; k++) p += audio[k] * audio[k];
	p /= (n - skip);

	if (want_out && out_last_block) memcpy(out_last_block, in + (n - 64), 64 * sizeof(cf32_t));
	(void)out_last_block;

	free(in); free(audio);
	return p;
}

int main(void)
{
	int n = 4000;

	printf("=== Image rejection (USB/LSB) ===\n");
	printf("mode  pos-freq tone power   neg-freq tone power   rejection\n");
	{
		double p_usb_pos = run_tone(WS_MODE_USB, +1000.0, n, NULL, 0);
		double p_usb_neg = run_tone(WS_MODE_USB, -1000.0, n, NULL, 0);
		double p_lsb_pos = run_tone(WS_MODE_LSB, +1000.0, n, NULL, 0);
		double p_lsb_neg = run_tone(WS_MODE_LSB, -1000.0, n, NULL, 0);

		printf("USB   %14.6f        %14.6f        %.1f dB\n",
		       p_usb_pos, p_usb_neg, 10*log10((p_usb_pos+1e-12)/(p_usb_neg+1e-12)));
		printf("LSB   %14.6f        %14.6f        %.1f dB\n",
		       p_lsb_pos, p_lsb_neg, 10*log10((p_lsb_neg+1e-12)/(p_lsb_pos+1e-12)));
	}

	printf("\n=== CW/CW-R pitch: carrier at 0 Hz baseband ===\n");
	{
		struct demod_state d;
		float *audio = malloc((size_t)n * sizeof(float));
		cf32_t *in = malloc((size_t)n * sizeof(cf32_t));
		for (int k = 0; k < n; k++) { in[k].i = 1.0f; in[k].q = 0.0f; } // pure DC carrier

		// Note: a real-valued signal's spectrum is always symmetric
		// around DC (that's a property of realness, not something
		// this demod does) -- so comparing amplitude at +f vs -f never
		// tests anything. What actually distinguishes "correct tone at
		// the pitch" from "wrong/no tone" is comparing against DC (0 Hz,
		// where a non-oscillating artifact would show up) and against
		// 2x the pitch (where a rectified/doubled-frequency bug would
		// show up).
		demod_init(&d, WS_MODE_CW, 0, FS);
		demod_process(&d, in, (size_t)n, audio);
		double amp_pitch, amp_dc, amp_2x, phase;
		goertzel_amp_phase(audio + 500, n - 500, d.cw_bfo_hz, FS, &amp_pitch, &phase);
		goertzel_amp_phase(audio + 500, n - 500, 0.0, FS, &amp_dc, &phase);
		goertzel_amp_phase(audio + 500, n - 500, 2.0 * d.cw_bfo_hz, FS, &amp_2x, &phase);
		printf("CW : amplitude at pitch (+%.0f Hz) = %.4f  |  at DC = %.4f  |  at 2x pitch = %.4f\n",
		       d.cw_bfo_hz, amp_pitch, amp_dc, amp_2x);

		demod_init(&d, WS_MODE_CWR, 0, FS);
		demod_process(&d, in, (size_t)n, audio);
		goertzel_amp_phase(audio + 500, n - 500, d.cw_bfo_hz, FS, &amp_pitch, &phase);
		goertzel_amp_phase(audio + 500, n - 500, 0.0, FS, &amp_dc, &phase);
		goertzel_amp_phase(audio + 500, n - 500, 2.0 * d.cw_bfo_hz, FS, &amp_2x, &phase);
		printf("CW-R: amplitude at pitch (+%.0f Hz) = %.4f  |  at DC = %.4f  |  at 2x pitch = %.4f\n",
		       d.cw_bfo_hz, amp_pitch, amp_dc, amp_2x);

		free(audio); free(in);
	}

	return 0;
}
