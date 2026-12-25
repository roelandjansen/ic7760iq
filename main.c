// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// main.c  --  IC-7760 I/Q CLI (M3).
//
// Starts the ftdev async engine feeding an SPSC ring, drains the ring on the
// main thread to a sink (counter, file, or stdout), and reports throughput plus
// overrun/error health. Clean activation and teardown on every exit path.
//
// Consumer interface is deliberately minimal (M3 defers a real consumer to M4's
// SoapySDR module); this proves long-run stability and the ring decoupling.
//
// Build: see Makefile.   Usage:
//   ic7760iq                 count throughput
//   ic7760iq -s              SUB band
//   ic7760iq -d FILE         dump raw int16 IIQQ
//   ic7760iq -d -            stream raw to stdout
//   ic7760iq -n SECS         auto-stop after SECS
//   ic7760iq -x N            transfers in flight (default 8)
//   ic7760iq -r BYTES_POW2   ring capacity (default 16 MiB)

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include "src/ftdev.h"
#include "src/civ.h"
#include "src/ring.h"

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s){ (void)s; g_stop = 1; }

static double now_s(void)
{
	struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-s] [-d FILE] [-n SECS] [-x N] [-r POW2]\n"
		"  -s        SUB band (default MAIN)\n"
		"  -d FILE   dump raw int16 IIQQ ('-' = stdout)\n"
		"  -n SECS   auto-stop after SECS (0 = until SIGINT)\n"
		"  -x N      transfers in flight (default 8)\n"
		"  -r POW2   ring capacity bytes, power of two (default 1<<24)\n", p);
}

int main(int argc, char **argv)
{
	int sub = 0, run_secs = 0, xfers = 8, opt;
	size_t ring_cap = (size_t)1 << 24;	// 16 MiB
	const char *dump_path = NULL;
	FILE *sink = NULL;

	while ((opt = getopt(argc, argv, "sd:n:x:r:h")) != -1) {
		switch (opt) {
		case 's': sub = 1; break;
		case 'd': dump_path = optarg; break;
		case 'n': run_secs = atoi(optarg); break;
		case 'x': xfers = atoi(optarg); break;
		case 'r':
			ring_cap = ring_cap_parse(optarg);
			if (ring_cap == 0) {
				fprintf(stderr, "-r: %d..%d\n", RING_POW2_MIN, RING_POW2_MAX);
				return 2;
			}
			break;
		default: usage(argv[0]); return 2;
		}
	}
	if (dump_path) {
		sink = (strcmp(dump_path, "-") == 0) ? stdout : fopen(dump_path, "wb");
		if (!sink) { perror("fopen"); return 1; }
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	int err = 0;
	struct ftdev *d = ftdev_open(&err);
	if (!d) {
		fprintf(stderr, "open failed: %s\n", libusb_error_name(err));
		return 1;
	}

	// Known state, then activate.
	civ_iq_off(d);
	if ((sub ? civ_iq_on_sub(d) : civ_iq_on_main(d)) != 0) {
		fprintf(stderr, "I/Q activation not acked\n");
		ftdev_close(d);
		return 1;
	}
	fprintf(stderr, "I/Q activated on %s band%s\n",
		sub ? "SUB" : "MAIN", sink ? " (dumping)" : " (counting)");

	struct ring ring;
	if (ring_init(&ring, ring_cap) != 0) {
		fprintf(stderr, "ring alloc failed\n");
		ftdev_close(d);
		return 1;
	}

	if (ftdev_start(d, &ring, xfers, 0) != 0) {
		fprintf(stderr, "engine start failed\n");
		ring_free(&ring);
		ftdev_close(d);
		return 1;
	}

	uint8_t *chunk = malloc(1 << 20);	// 1 MiB drain buffer
	if (!chunk) {
		fprintf(stderr, "out of memory\n");
		g_stop = 1;	// the regular way out: radio and device closed
	}
	double t0 = now_s(), tmark = t0;
	uint64_t bmark = 0;

	while (!g_stop) {
		size_t got = ring_read(&ring, chunk, 1 << 20);
		if (got) {
			if (sink) fwrite(chunk, 1, got, sink);
		} else {
			struct timespec ts = { 0, 2 * 1000 * 1000 };	// 2 ms
			nanosleep(&ts, NULL);
		}

		if (ftdev_device_gone(d)) {
			fprintf(stderr, "\ndevice disconnected\n");
			break;
		}

		double t = now_s();
		if (!sink && t - tmark >= 1.0) {
			uint64_t b = ftdev_bytes(d);
			double mbps = (double)(b - bmark) / (t - tmark) / 1e6;
			fprintf(stderr,
				"\r%.1fs  %.2f MB/s  %.3f MS/s  total %.1f MB  "
				"err %llu  drop %llu  ring %zu%%   ",
				t - t0, mbps, mbps / IQ_BYTES_PER_SAMPLE,
				(double)b / 1e6,
				(unsigned long long)ftdev_errors(d),
				(unsigned long long)ring_dropped(&ring),
				(ring_used(&ring) * 100) / ring.cap);
			fflush(stderr);
			tmark = t; bmark = b;
		}
		if (run_secs > 0 && (t - t0) >= run_secs) break;
	}
	fprintf(stderr, "\n");

	// Drain whatever remains if dumping.
	if (sink && chunk) {
		size_t got;
		while ((got = ring_read(&ring, chunk, 1 << 20)) > 0)
			fwrite(chunk, 1, got, sink);
	}

	ftdev_stop(d);
	civ_iq_off(d);

	// Capture stats before freeing the device.
	uint64_t total = ftdev_bytes(d);
	uint64_t errs  = ftdev_errors(d);
	uint64_t drops = ring_dropped(&ring);

	free(chunk);
	ring_free(&ring);
	ftdev_close(d);
	if (sink && sink != stdout) fclose(sink);

	fprintf(stderr, "stopped. total %.1f MB, errors %llu, dropped %llu bytes\n",
		(double)total / 1e6,
		(unsigned long long)errs, (unsigned long long)drops);
	return 0;
}
