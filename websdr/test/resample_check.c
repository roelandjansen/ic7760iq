// Standalone numeric check for the full resample chain (5x halfband_decim2
// + decim5_process) -- not part of the build, same spirit as the other
// websdr/test/*.c checks. Verifies against the real compiled code:
//
//   1. Exact ratio: n_in samples in should yield exactly n_in/160 out.
//   2. Combined anti-alias response: a tone swept across the input band
//      should come through flat in the passband (below 6 kHz, the final
//      12 kSps rate's Nyquist) and rejected in the stopband, confirming
//      the 5 halfband stages + decim5 combine correctly rather than one
//      stage undoing another's work.
//
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include "dsp.h"

// Must match WS_CLIENT_DECIM_STAGES in websdr/include/client.h -- not
// included directly to avoid pulling in pthread/iqbus/etc for a test that
// only needs the DSP primitives.
#define WS_CLIENT_DECIM_STAGES_TEST 5

#define FS_IN 1920000.0

static double measure(double freq_hz, size_t *n_out_actual)
{
	struct halfband hb[WS_CLIENT_DECIM_STAGES_TEST];
	struct decim5 d5;
	for (int s = 0; s < WS_CLIENT_DECIM_STAGES_TEST; s++) halfband_init(&hb[s]);
	decim5_init(&d5);

	int n_in = 320000;	// enough for a settled measurement after group delay
	cf32_t *in = malloc((size_t)n_in * sizeof(cf32_t));
	cf32_t *a = malloc((size_t)n_in * sizeof(cf32_t));
	cf32_t *b = malloc((size_t)n_in * sizeof(cf32_t));
	cf32_t *out = malloc((size_t)n_in * sizeof(cf32_t));

	for (int k = 0; k < n_in; k++) {
		double ph = 2.0 * M_PI * freq_hz * k / FS_IN;
		in[k].i = (float)cos(ph);
		in[k].q = (float)sin(ph);
	}

	size_t n = (size_t)n_in;
	cf32_t *cur = in;
	for (int s = 0; s < WS_CLIENT_DECIM_STAGES_TEST; s++) {
		cf32_t *dst = (s % 2 == 0) ? a : b;
		n = halfband_decim2(&hb[s], cur, n, dst);
		cur = dst;
	}
	size_t n_final = decim5_process(&d5, cur, n, out);
	*n_out_actual = n_final;

	int skip = 200;
	double p = 0.0;
	int count = 0;
	for (size_t k = skip; k < n_final; k++) {
		p += out[k].i * out[k].i + out[k].q * out[k].q;
		count++;
	}
	p /= count;

	free(in); free(a); free(b); free(out);
	return p;
}

int main(void)
{
	printf("=== Exact ratio check ===\n");
	{
		size_t n_out;
		measure(0.0, &n_out);
		int n_in = 320000;
		printf("n_in=%d, n_out=%zu, ratio=%.3f (expected 160.0, n_out should be n_in/160=%d)\n",
		       n_in, n_out, (double)n_in / (double)n_out, n_in / 160);
	}

	printf("\n=== Combined chain response (input freq -> output power) ===\n");
	printf("freq(Hz)   power      dB\n");
	{
		double freqs[] = {0, 1000, 3000, 5000, 5800, 6000, 6200, 7000, 9000,
		                   15000, 30000, 60000, 100000, 250000, 500000, 900000};
		for (size_t i = 0; i < sizeof(freqs)/sizeof(freqs[0]); i++) {
			size_t n_out;
			double p = measure(freqs[i], &n_out);
			double db = 10.0 * log10(p + 1e-15);
			printf("  %8.0f  %9.5f  %7.2f dB\n", freqs[i], p, db);
		}
	}

	return 0;
}
