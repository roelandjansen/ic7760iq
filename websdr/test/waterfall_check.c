// Standalone numeric check for waterfall_compute_snapshot() -- not part of
// the build, throwaway verification, same spirit as halfband_check.c /
// ssb_check.c / agc_meter_check.c.
//
//   1. Ceiling calibration: a full-scale int16 tone landing exactly on a
//      bin center should read near the top of the 0..255 output range.
//      WATERFALL_DB_CEIL in waterfall.h was picked from this, not guessed.
//   2. Bin mapping / sign: a tone at a known positive offset should light
//      up a bin to the RIGHT of center (n/2), a known negative offset to
//      the LEFT -- confirms the fftshift direction matches what app.js
//      expects (low-to-high frequency, left to right).
//   3. Noise floor: near-silent input should read near the bottom of the
//      range, not pinned to the ceiling (sanity check on the dB clamp).
//
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include "waterfall.h"

#define FS 1920000.0

static void run_tone(double freq_hz, int16_t amplitude, uint8_t *bins)
{
	int n = WATERFALL_FFT_SIZE;
	int16_t *block = malloc((size_t)n * 2 * sizeof(int16_t));
	for (int k = 0; k < n; k++) {
		double ph = 2.0 * M_PI * freq_hz * k / FS;
		block[2*k]   = (int16_t)(amplitude * cos(ph));
		block[2*k+1] = (int16_t)(amplitude * sin(ph));
	}
	waterfall_compute_snapshot(block, bins);
	free(block);
}

int main(void)
{
	uint8_t bins[WATERFALL_N_BINS];
	double bin_hz = FS / WATERFALL_FFT_SIZE;

	printf("bin width = %.1f Hz, %d bins, DC at bin %d\n",
	       bin_hz, WATERFALL_N_BINS, WATERFALL_N_BINS / 2);

	printf("\n=== Ceiling calibration: full-scale tone on a bin center ===\n");
	{
		// Pick a frequency landing exactly on a bin to avoid spectral
		// leakage softening the peak.
		double freq = 50.0 * bin_hz;
		run_tone(freq, 32767, bins);
		int expect_bin = WATERFALL_N_BINS / 2 + 50;
		printf("tone at +%.0f Hz (bin %d): value = %u / 255 (WATERFALL_DB_CEIL=%.0f dB)\n",
		       freq, expect_bin, bins[expect_bin], (double)WATERFALL_DB_CEIL);
	}

	printf("\n=== Bin mapping: positive offset should light a bin RIGHT of center ===\n");
	{
		double freq = 200.0 * bin_hz;	// +200 bins from center
		run_tone(freq, 32767, bins);
		int peak = 0; uint8_t peakval = 0;
		for (int k = 0; k < WATERFALL_N_BINS; k++)
			if (bins[k] > peakval) { peakval = bins[k]; peak = k; }
		int center = WATERFALL_N_BINS / 2;
		printf("tone at +%.0f Hz: peak bin = %d (center=%d, offset=%+d, expected +200)\n",
		       freq, peak, center, peak - center);
	}

	printf("\n=== Bin mapping: negative offset should light a bin LEFT of center ===\n");
	{
		double freq = -300.0 * bin_hz;	// -300 bins from center
		run_tone(freq, 32767, bins);
		int peak = 0; uint8_t peakval = 0;
		for (int k = 0; k < WATERFALL_N_BINS; k++)
			if (bins[k] > peakval) { peakval = bins[k]; peak = k; }
		int center = WATERFALL_N_BINS / 2;
		printf("tone at %.0f Hz: peak bin = %d (center=%d, offset=%+d, expected -300)\n",
		       freq, peak, center, peak - center);
	}

	printf("\n=== Noise floor: near-silent input ===\n");
	{
		int n = WATERFALL_FFT_SIZE;
		int16_t *block = malloc((size_t)n * 2 * sizeof(int16_t));
		unsigned seed = 12345;
		for (int k = 0; k < n; k++) {
			seed = seed * 1103515245u + 12345u;
			block[2*k] = (int16_t)((int)(seed % 7) - 3);	// tiny dither, -3..+3
			seed = seed * 1103515245u + 12345u;
			block[2*k+1] = (int16_t)((int)(seed % 7) - 3);
		}
		waterfall_compute_snapshot(block, bins);
		uint32_t sum = 0, maxv = 0;
		for (int k = 0; k < WATERFALL_N_BINS; k++) { sum += bins[k]; if (bins[k] > maxv) maxv = bins[k]; }
		printf("mean bin value = %.1f / 255, max = %u / 255 (should both be low)\n",
		       (double)sum / WATERFALL_N_BINS, maxv);
		free(block);
	}

	return 0;
}
