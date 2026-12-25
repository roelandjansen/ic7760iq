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
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "iq_frame.h"
#include "netutil.h"

// SUBSCRIBE/KEEPALIVE cadence for active subscribe mode.
#define IQNET_KEEPALIVE_S 5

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
		"usage: %s [-p PORT | -S HUB:PORT -t TOKEN] [-d FILE] [-n COUNT] [-q]\n"
		"  passive (default):\n"
		"    -p PORT   bind and receive I/Q sent here (pairs with hub -1)\n"
		"  subscribe:\n"
		"    -S H:P    subscribe to a listen-mode hub (pairs with hub -l)\n"
		"    -t TOKEN  subscribe gate; 16 hex = raw 8 bytes, else hashed\n"
		"  common:\n"
		"    -d FILE   write raw int16 IIQQ payload ('-' = stdout)\n"
		"    -n COUNT  stop after COUNT datagrams (0 = until SIGINT)\n"
		"    -q        quiet: no periodic stderr stats\n", p);
}

//
// Parse HOST:PORT into a sockaddr_in. Returns 0 on success.
//

static int parse_hostport(const char *hp, struct sockaddr_in *out)
{
	char buf[64];
	char *colon;
	long port;

	if (strlen(hp) >= sizeof(buf))
		return -1;
	strcpy(buf, hp);
	colon = strrchr(buf, ':');
	if (!colon)
		return -1;
	*colon = '\0';
	port = strtol(colon + 1, NULL, 10);
	if (port <= 0 || port > 65535)
		return -1;

	memset(out, 0, sizeof(*out));
	out->sin_family = AF_INET;
	out->sin_port = htons((uint16_t)port);
	if (resolve_ipv4(buf, &out->sin_addr) != 0)
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	int port = 9999, quiet = 0, opt;
	uint64_t stop_after = 0;
	const char *dump_path = NULL;
	const char *sub_hub = NULL;   // -S HUB:PORT (subscribe mode)
	const char *token_str = NULL; // -t TOKEN
	FILE *sink = NULL;

	while ((opt = getopt(argc, argv, "p:S:t:d:n:qh")) != -1) {
		switch (opt) {
		case 'p': port = atoi(optarg); break;
		case 'S': sub_hub = optarg; break;
		case 't': token_str = optarg; break;
		case 'd': dump_path = optarg; break;
		case 'n': stop_after = strtoull(optarg, NULL, 10); break;
		case 'q': quiet = 1; break;
		default: usage(argv[0]); return 2;
		}
	}

	if (sub_hub && !token_str) {
		fprintf(stderr, "subscribe mode (-S) requires -t TOKEN\n");
		return 2;
	}
	if (!sub_hub && (port <= 0 || port > 65535)) {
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

	struct sockaddr_in hub_addr;
	uint64_t token = 0;
	double last_keepalive = 0;

	if (sub_hub) {
		// Subscribe mode: resolve the hub, send SUBSCRIBE, then keepalive.
		// The SUBSCRIBE punches the NAT mapping the hub streams back through,
		// so the same socket receives both control replies and I/Q.
		if (parse_hostport(sub_hub, &hub_addr) != 0) {
			fprintf(stderr, "bad hub address: %s\n", sub_hub);
			close(fd);
			return 1;
		}
		token = token_from_string(token_str);

		// Recv timeout so the keepalive timer keeps ticking on a quiet stream.
		struct timeval tv = { 1, 0 };
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

		uint8_t sub[sizeof(ctl_hdr)];
		size_t sn = ctl_frame_pack(sub, sizeof(sub), CTL_TYPE_SUBSCRIBE, 0, token);
		sendto(fd, sub, sn, 0, (struct sockaddr *)&hub_addr, sizeof(hub_addr));
		last_keepalive = now_s();

		fprintf(stderr, "subscribed to %s%s%s\n", sub_hub,
			sink ? ", dumping to " : "",
			sink ? (sink == stdout ? "stdout" : dump_path) : "");
	} else {
		// Passive mode: bind and receive whatever is sent here (hub -1).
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
	}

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
		// Subscribe mode: keep liveness up with periodic KEEPALIVE.
		if (sub_hub) {
			double t = now_s();
			if (t - last_keepalive >= IQNET_KEEPALIVE_S) {
				uint8_t ka[sizeof(ctl_hdr)];
				size_t kn = ctl_frame_pack(ka, sizeof(ka),
				                           CTL_TYPE_KEEPALIVE, 0, token);
				sendto(fd, ka, kn, 0,
				       (struct sockaddr *)&hub_addr, sizeof(hub_addr));
				last_keepalive = t;
			}
		}

		struct sockaddr_in from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(fd, pkt, sizeof(pkt), 0,
		                     (struct sockaddr *)&from, &fl);
		if (n < 0) {
			if (g_stop) break;
			continue; // timeout (subscribe mode) or interrupted: loop on
		}

		// Subscribe mode: the hub only, not whoever else finds the port.
		if (sub_hub && (from.sin_addr.s_addr != hub_addr.sin_addr.s_addr ||
		                from.sin_port != hub_addr.sin_port))
			continue;

		// Route control vs I/Q by magic, mirroring the hub's shared-port demux.
		if (ctl_is_control(pkt, (size_t)n)) {
			ctl_seen++;
			if (sub_hub) {
				ctl_hdr ch; const ctl_suback_payload *ack;
				if (ctl_frame_parse(pkt, (size_t)n, &ch, &ack) == CTL_RX_OK) {
					if (ch.type == CTL_TYPE_SUBACK && !quiet) {
						fprintf(stderr, "SUBACK%s\n",
							ack ? "" : " (no payload)");
					} else if (ch.type == CTL_TYPE_SUBNAK) {
						const char *why =
						  ch.reason == CTL_REASON_BAD_TOKEN ? "bad-token" :
						  ch.reason == CTL_REASON_FULL ? "full" :
						  ch.reason == CTL_REASON_DUP_IP ? "dup-ip" :
						  ch.reason == CTL_REASON_BAD_VERSION ? "bad-version" :
						  ch.reason == CTL_REASON_UNKNOWN_RESUBSCRIBE ?
						      "unknown-resubscribe" : "?";
						fprintf(stderr, "SUBNAK: %s\n", why);
						// hub restarted -> re-subscribe immediately
						if (ch.reason == CTL_REASON_UNKNOWN_RESUBSCRIBE) {
							uint8_t s[sizeof(ctl_hdr)];
							size_t sn = ctl_frame_pack(s, sizeof(s),
							    CTL_TYPE_SUBSCRIBE, 0, token);
							sendto(fd, s, sn, 0,
							    (struct sockaddr *)&hub_addr, sizeof(hub_addr));
						}
						// non-retryable rejects: stop trying
						if (ch.reason == CTL_REASON_BAD_TOKEN ||
						    ch.reason == CTL_REASON_BAD_VERSION) {
							fprintf(stderr, "non-retryable; exiting\n");
							break;
						}
					}
				}
			}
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

	// Subscribe mode: graceful leave so the hub frees the slot immediately
	// rather than waiting for the keepalive timeout.
	if (sub_hub) {
		uint8_t un[sizeof(ctl_hdr)];
		size_t un_n = ctl_frame_pack(un, sizeof(un),
		                             CTL_TYPE_UNSUBSCRIBE, 0, token);
		sendto(fd, un, un_n, 0,
		       (struct sockaddr *)&hub_addr, sizeof(hub_addr));
	}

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
