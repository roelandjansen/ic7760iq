// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// iqnet.c  --  IC-7760 I/Q Hub verification listener (diagnostic).
//
// Subscribes to nothing yet (the control plane is not built): this is the
// throwaway consumer for the hub's single-dest (-1) mode. It binds a UDP port,
// receives I/Q datagrams, validates each against the iq_wire.h format, tracks
// per-stream sequence loss, and writes the header-stripped int16 IIQQ payload
// to a file (or stdout) so iqcheck can FFT it.
//
// The point is wire-format ground truth without a display: if iqcheck finds the
// same peak offset from a network-reassembled capture as from a direct
// `./ic7760iq -d cap.iq`, the hub framing is byte-correct against real signal.
//
// No libusb, no SoapySDR. Links only the shared framing helper (iq_frame.o).
//
// Usage:
//   iqnet [-p PORT] [-d FILE] [-n COUNT] [-q]
//     -p PORT   UDP port to listen on (default 9999)
//     -d FILE   write raw int16 IIQQ payload here ('-' = stdout, default none)
//     -n COUNT  stop after COUNT datagrams (0 = until SIGINT)
//     -q        quiet: suppress the periodic stderr line
//
// Pair with: ./hub -1 127.0.0.1:9999    (same host, loopback)

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "iq_frame.h"

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-p PORT] [-d FILE] [-n COUNT] [-q]\n"
		"  -p PORT   UDP port to listen on (default 9999)\n"
		"  -d FILE   write raw int16 IIQQ payload ('-' = stdout)\n"
		"  -n COUNT  stop after COUNT datagrams (0 = until SIGINT)\n"
		"  -q        quiet: no periodic stderr stats\n", p);
}

int main(int argc, char **argv)
{
	int port = 9999, quiet = 0, opt;
	uint64_t stop_after = 0;
	const char *dump_path = NULL;
	FILE *sink = NULL;

	while ((opt = getopt(argc, argv, "p:d:n:qh")) != -1) {
		switch (opt) {
		case 'p': port = atoi(optarg); break;
		case 'd': dump_path = optarg; break;
		case 'n': stop_after = strtoull(optarg, NULL, 10); break;
		case 'q': quiet = 1; break;
		default: usage(argv[0]); return 2;
		}
	}

	if (port <= 0 || port > 65535) {
		fprintf(stderr, "bad port %d\n", port);
		return 2;
	}

	if (dump_path) {
		sink = (strcmp(dump_path, "-") == 0) ? stdout : fopen(dump_path, "wb");
		if (!sink) { perror("fopen"); return 1; }
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) { perror("socket"); return 1; }

	struct sockaddr_in la;
	memset(&la, 0, sizeof(la));
	la.sin_family = AF_INET;
	la.sin_addr.s_addr = htonl(INADDR_ANY);
	la.sin_port = htons((uint16_t)port);
	if (bind(fd, (struct sockaddr *)&la, sizeof(la)) < 0) {
		perror("bind");
		close(fd);
		return 1;
	}

	fprintf(stderr, "listening on udp/%d%s%s\n", port,
		sink ? ", dumping to " : "",
		sink ? (sink == stdout ? "stdout" : dump_path) : "");

	//
	// Per-stream accounting.
	//

	uint64_t rx_frames = 0;   // valid I/Q datagrams accepted
	uint64_t rx_bytes  = 0;   // payload bytes written/seen
	uint64_t lost      = 0;   // datagrams the seq counter says we missed
	uint64_t bad       = 0;   // datagrams that failed validation
	uint64_t ctl_seen  = 0;   // stray control packets (none expected yet)
	uint32_t prev_seq  = 0;
	int      have_prev = 0;

	uint8_t pkt[IQ_FRAME_BYTES + 64]; // headroom for oversize/foreign packets

	double t0 = now_s(), tmark = t0;
	uint64_t fmark = 0;

	while (!g_stop) {
		ssize_t n = recv(fd, pkt, sizeof(pkt), 0);
		if (n < 0) {
			if (g_stop) break;
			continue;
		}

		// Route control vs I/Q by magic, mirroring the hub's shared-port demux.
		if (ctl_is_control(pkt, (size_t)n)) {
			ctl_seen++;
			continue;
		}

		iq_frame_hdr hdr;
		const int16_t *payload;
		iq_rx_result r = iq_frame_parse(pkt, (size_t)n, &hdr, &payload);
		if (r != IQ_RX_OK) {
			bad++;
			continue;
		}

		// Sequence-loss accounting (wrap-safe).
		uint32_t gap = iq_seq_gap(prev_seq, hdr.seq, have_prev);
		if (gap)
			lost += gap;
		prev_seq = hdr.seq;
		have_prev = 1;

		// Surface one-shot flags as they arrive.
		if (!quiet) {
			if (hdr.flags & IQ_FLAG_STREAM_RESTART)
				fprintf(stderr, "[seq %u] stream-restart\n", hdr.seq);
			if (hdr.flags & IQ_FLAG_BAND_CHANGED)
				fprintf(stderr, "[seq %u] band-changed -> %s\n",
					hdr.seq, hdr.band == IQ_BAND_SUB ? "SUB" : "MAIN");
		}

		size_t payload_bytes = (size_t)hdr.n_samples * IQ_BYTES_PER_SAMPLE;
		if (sink)
			fwrite(payload, 1, payload_bytes, sink);

		rx_frames++;
		rx_bytes += payload_bytes;

		double t = now_s();
		if (!quiet && t - tmark >= 1.0) {
			double fps = (double)(rx_frames - fmark) / (t - tmark);
			fprintf(stderr,
				"\r%.1fs  %.0f frame/s  rx %llu  lost %llu  bad %llu  "
				"rate %u Hz  center %u Hz  band %s   ",
				t - t0, fps,
				(unsigned long long)rx_frames,
				(unsigned long long)lost,
				(unsigned long long)bad,
				hdr.sample_rate, hdr.center_freq,
				hdr.band == IQ_BAND_SUB ? "SUB" : "MAIN");
			fflush(stderr);
			tmark = t; fmark = rx_frames;
		}

		if (stop_after && rx_frames >= stop_after)
			break;
	}

	if (!quiet)
		fprintf(stderr, "\n");

	if (sink && sink != stdout)
		fclose(sink);
	close(fd);

	fprintf(stderr,
		"stopped. rx %llu frames, %llu payload bytes, lost %llu, bad %llu",
		(unsigned long long)rx_frames,
		(unsigned long long)rx_bytes,
		(unsigned long long)lost,
		(unsigned long long)bad);
	if (ctl_seen)
		fprintf(stderr, ", ctl %llu", (unsigned long long)ctl_seen);
	fprintf(stderr, "\n");

	return 0;
}
