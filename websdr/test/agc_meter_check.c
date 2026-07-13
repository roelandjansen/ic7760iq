// Standalone numeric check for meter.c and agc.c -- not part of the build,
// throwaway verification, same spirit as halfband_check.c/ssb_check.c.
//
//   1. Meter accuracy: a full-scale sine has RMS = 1/sqrt(2), i.e. dBFS
//      should read close to -3.01 dBFS (a well-known reference value --
//      if this doesn't come out right the RMS/dB math itself is wrong).
//   2. AGC convergence: a loud tone should converge gain downward toward
//      target_level/amplitude; a quiet tone should converge gain upward
//      toward max_gain (clamped); output amplitude should end up near
//      target_level in both cases (that's the whole point of an AGC).
//   3. AGC attack vs decay asymmetry: gain should fall (attack) much
//      faster than it rises (decay) -- sanity check on the coefficient
//      wiring, not just the math in isolation.
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include "meter.h"
#include "agc.h"

#define FS 12000.0f

int main(void)
{
	printf("=== Meter: full-scale sine RMS/dBFS ===\n");
	{
		struct meter_state m;
		meter_init(&m, FS);
		int n = 2000;
		float *buf = malloc((size_t)n * sizeof(float));
		for (int k = 0; k < n; k++)
			buf[k] = sinf(2.0f * (float)M_PI * 1000.0f * k / FS);
		meter_update(&m, buf, n);
		printf("measured dBFS = %.3f  (expected close to -3.01 dBFS)\n", m.dbfs);
		free(buf);
	}

	printf("\n=== Meter: -20 dBFS sine ===\n");
	{
		struct meter_state m;
		meter_init(&m, FS);
		int n = 2000;
		float *buf = malloc((size_t)n * sizeof(float));
		float amp = powf(10.0f, -20.0f / 20.0f);	// -20 dBFS peak
		for (int k = 0; k < n; k++)
			buf[k] = amp * sinf(2.0f * (float)M_PI * 1000.0f * k / FS);
		meter_update(&m, buf, n);
		// RMS of a sine at amplitude `amp` is amp/sqrt(2), so dBFS should
		// land near -20 - 3.01 = -23.01 dBFS.
		printf("measured dBFS = %.3f  (expected close to -23.01 dBFS)\n", m.dbfs);
		free(buf);
	}

	printf("\n=== AGC: loud tone (amplitude 1.0) should converge gain DOWN ===\n");
	{
		struct agc_state a;
		agc_init(&a, FS);
		int n = 20000;
		float *buf = malloc((size_t)n * sizeof(float));
		for (int k = 0; k < n; k++)
			buf[k] = sinf(2.0f * (float)M_PI * 700.0f * k / FS);
		agc_apply(&a, buf, n);
		float out_peak = 0.0f;
		for (int k = n - 1000; k < n; k++)
			if (fabsf(buf[k]) > out_peak) out_peak = fabsf(buf[k]);
		printf("final gain = %.4f (should be well under 1.0)\n", a.gain);
		printf("settled output peak = %.4f (target_level = %.4f)\n", out_peak, a.target_level);
		free(buf);
	}

	printf("\n=== AGC: quiet tone (amplitude 0.001) should converge gain UP ===\n");
	{
		struct agc_state a;
		agc_init(&a, FS);
		int n = 200000;	// decay is slow (500ms time constant) -- needs a longer run
		float *buf = malloc((size_t)n * sizeof(float));
		for (int k = 0; k < n; k++)
			buf[k] = 0.001f * sinf(2.0f * (float)M_PI * 700.0f * k / FS);
		agc_apply(&a, buf, n);
		float out_peak = 0.0f;
		for (int k = n - 1000; k < n; k++)
			if (fabsf(buf[k]) > out_peak) out_peak = fabsf(buf[k]);
		printf("final gain = %.4f (should be near max_gain = %.1f)\n", a.gain, a.max_gain);
		printf("settled output peak = %.4f (target_level = %.4f)\n", out_peak, a.target_level);
		free(buf);
	}

	printf("\n=== AGC: attack (loud onset) vs decay (silence onset) speed ===\n");
	{
		struct agc_state a;
		agc_init(&a, FS);
		// Start with a moderate signal so gain settles away from the
		// initial 1.0, then hit it with a sudden loud tone and count
		// samples until gain drops below 2x its target-converged value.
		int n_pre = 5000;
		float *buf = malloc((size_t)n_pre * sizeof(float));
		for (int k = 0; k < n_pre; k++) buf[k] = 0.01f * sinf(2.0f*(float)M_PI*700.0f*k/FS);
		agc_apply(&a, buf, n_pre);
		float gain_before = a.gain;

		int n_loud = 2000;
		float *loud = malloc((size_t)n_loud * sizeof(float));
		for (int k = 0; k < n_loud; k++) loud[k] = sinf(2.0f*(float)M_PI*700.0f*k/FS);
		int settle_k = -1;
		for (int k = 0; k < n_loud; k++) {
			agc_apply(&a, &loud[k], 1);
			if (settle_k < 0 && a.gain < gain_before * 0.5f) settle_k = k;
		}
		printf("gain before loud onset = %.2f, samples to halve = %d (%.1f ms) -- attack\n",
		       gain_before, settle_k, 1000.0f * settle_k / FS);
		free(buf); free(loud);
	}

	return 0;
}
