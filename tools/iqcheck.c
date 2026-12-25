// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// iqcheck.c  --  sideband / sanity check for an IC-7760 raw I/Q dump.
//
// Reads interleaved int16 little-endian I,Q samples (as written by
// ic7760iq -d FILE), runs a radix-2 FFT over a window, and reports:
//   - the peak bin as a frequency offset from centre (signed),
//   - whether that peak sits on the positive or negative side,
//   - total power in the positive vs negative half-spectrum.
//
// Use: tune the rig so a known carrier sits at a known offset from the I/Q
// centre (e.g. +10 kHz). Run this. If the reported peak offset has the WRONG
// SIGN (carrier known +10 kHz but reported near -10 kHz), I and Q are swapped
// (equivalently the spectrum is mirrored) -- swap I<->Q in the driver, or
// negate Q to conjugate. If the sign matches, orientation is correct.
//
// Sample rate is fixed at 1.92 Msps (IC-7760 I/Q native rate).
//
// Build:  cc -O2 -Wall -o iqcheck iqcheck.c -lm
// Usage:  ./iqcheck cap.iq [fft_size]      (fft_size power of 2, default 65536)

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

#define SAMPLE_RATE 1920000.0

//
// In-place iterative radix-2 FFT (Cooley-Tukey). re/im length n (power of 2).
//

static void fft(double *re, double *im, int n)
{
	// bit-reversal permutation
	for (int i = 1, j = 0; i < n; i++) {
		int bit = n >> 1;
		for (; j & bit; bit >>= 1)
			j ^= bit;
		j ^= bit;
		if (i < j) {
			double tr = re[i]; re[i] = re[j]; re[j] = tr;
			double ti = im[i]; im[i] = im[j]; im[j] = ti;
		}
	}
	for (int len = 2; len <= n; len <<= 1) {
		double ang = -2.0 * M_PI / len;
		double wr = cos(ang), wi = sin(ang);
		for (int i = 0; i < n; i += len) {
			double cr = 1.0, ci = 0.0;
			for (int k = 0; k < len / 2; k++) {
				int a = i + k, b = i + k + len / 2;
				double tr = cr * re[b] - ci * im[b];
				double ti = cr * im[b] + ci * re[b];
				re[b] = re[a] - tr; im[b] = im[a] - ti;
				re[a] += tr;        im[a] += ti;
				double ncr = cr * wr - ci * wi;
				ci = cr * wi + ci * wr;
				cr = ncr;
			}
		}
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s cap.iq [fft_size] [search_kHz]\n"
			"  search_kHz: if given, only look for the peak within\n"
			"              +/- that many kHz of centre (ignores DC bin)\n", argv[0]);
		return 2;
	}
	int n = (argc > 2) ? atoi(argv[2]) : 65536;
	double search_khz = (argc > 3) ? atof(argv[3]) : 0.0;	// 0 = whole span
	if (n < 2 || (n & (n - 1))) { fprintf(stderr, "fft_size must be power of 2, 2 or more\n"); return 2; }

	FILE *f = fopen(argv[1], "rb");
	if (!f) { perror("fopen"); return 1; }

	// Skip a little startup, then read n complex samples (4 bytes each).
	long skip_samples = 4096;
	fseek(f, skip_samples * 4, SEEK_SET);

	int16_t *raw = malloc((size_t)n * 2 * sizeof(int16_t));
	double *re = malloc((size_t)n * sizeof(double));
	double *im = malloc((size_t)n * sizeof(double));
	if (!raw || !re || !im) { fprintf(stderr, "alloc\n"); return 1; }

	size_t got = fread(raw, sizeof(int16_t) * 2, n, f);
	if (got < (size_t)n) {
		fprintf(stderr, "only %zu complex samples available (need %d); "
			"capture longer\n", got, n);
		if (got < 1024) return 1;
		n = 1;
		while ((n << 1) <= (int)got) n <<= 1;
		fprintf(stderr, "using n=%d\n", n);
	}

	// I = even, Q = odd. Apply a Hann window. (No swap here -- we are testing.)
	for (int i = 0; i < n; i++) {
		double w = 0.5 - 0.5 * cos(2.0 * M_PI * i / (n - 1));
		re[i] = (double)raw[2 * i]     * w;	// I
		im[i] = (double)raw[2 * i + 1] * w;	// Q
	}

	fft(re, im, n);

	// Find peak bin and accumulate half-spectrum power.
	// Bins 0..n/2-1 are positive offsets, n/2..n-1 are negative (wrap).
	// If search_khz > 0, restrict the peak search to +/- that window.
	double binhz = SAMPLE_RATE / n;
	int win_bins = (search_khz > 0.0) ? (int)(search_khz * 1000.0 / binhz) : 0;

	int peak = 0;
	double peakmag = -1.0, ppos = 0.0, pneg = 0.0;
	for (int k = 0; k < n; k++) {
		double mag = re[k] * re[k] + im[k] * im[k];
		if (k == 0) continue;	// skip DC
		if (k < n / 2) ppos += mag; else pneg += mag;

		if (win_bins > 0) {
			// signed bin distance from centre
			int off = (k < n / 2) ? k : (k - n);
			if (off < -win_bins || off > win_bins) continue;
		}
		if (mag > peakmag) { peakmag = mag; peak = k; }
	}

	// Signed frequency of the peak bin.
	double peak_off = (peak < n / 2) ? (peak * binhz)
					 : ((peak - n) * binhz);

	printf("file            : %s\n", argv[1]);
	printf("fft size        : %d  (bin = %.1f Hz)\n", n, binhz);
	printf("sample rate     : %.0f Hz\n", SAMPLE_RATE);
	if (win_bins > 0)
		printf("search window   : +/- %.1f kHz (%d bins)\n", search_khz, win_bins);
	printf("peak bin        : %d\n", peak);
	printf("peak offset     : %+.1f Hz  (%+.3f kHz from centre)\n",
		peak_off, peak_off / 1000.0);
	printf("peak side       : %s\n", (peak == 0) ? "DC"
		: (peak < n / 2) ? "POSITIVE (upper)" : "NEGATIVE (lower)");
	printf("half-spectrum   : +side power %.3e   -side power %.3e   ratio %.2f\n",
		ppos, pneg, ppos > pneg ? ppos / (pneg + 1e-9) : pneg / (ppos + 1e-9));
	printf("\n");
	printf("interpretation:\n");
	printf("  Tune a carrier to a KNOWN signed offset (e.g. +10 kHz) from the\n");
	printf("  I/Q centre. If 'peak offset' sign MATCHES the known sign, I/Q\n");
	printf("  orientation is correct. If it is MIRRORED (opposite sign), the\n");
	printf("  spectrum is flipped: swap I<->Q (or negate Q) in the driver.\n");

	free(raw); free(re); free(im); fclose(f);
	return 0;
}
