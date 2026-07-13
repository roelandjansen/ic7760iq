// Standalone numeric check for halfband_decim2: feed a complex tone at
// several frequencies (as a fraction of the *input* sample rate to this
// stage), decimate by 2, measure output power. Not part of the build --
// throwaway verification, matches the spirit of tools/iqcheck.c.
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include "dsp.h"

static double measure(double freq_frac)
{
	struct halfband h;
	halfband_init(&h);

	int n_in = 20000;
	cf32_t *in = malloc(n_in * sizeof(cf32_t));
	cf32_t *out = malloc(n_in * sizeof(cf32_t));

	for (int k = 0; k < n_in; k++) {
		double ph = 2.0 * M_PI * freq_frac * k;
		in[k].i = (float)cos(ph);
		in[k].q = (float)sin(ph);
	}

	size_t n_out = halfband_decim2(&h, in, n_in, out);

	// skip the first 40 output samples (filter group delay / settling)
	double p = 0.0;
	int count = 0;
	for (size_t k = 40; k < n_out; k++) {
		p += out[k].i * out[k].i + out[k].q * out[k].q;
		count++;
	}
	p /= count;

	free(in); free(out);
	return p; // power relative to input power of 1.0 (unit circle tone)
}

int main(void)
{
	double freqs[] = {0.0, 0.05, 0.10, 0.15, 0.20, 0.24, 0.25, 0.30, 0.35, 0.40, 0.45, 0.49};
	printf("freq(fraction of input fs)   output power   dB\n");
	for (size_t i = 0; i < sizeof(freqs)/sizeof(freqs[0]); i++) {
		double p = measure(freqs[i]);
		double db = 10.0 * log10(p);
		printf("  %5.3f                       %8.5f    %7.2f dB\n", freqs[i], p, db);
	}
	return 0;
}
