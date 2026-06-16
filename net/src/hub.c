// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// hub.c  --  IC-7760 I/Q Hub: sole USB owner, fan-out to UDP subscribers.
//
// This is the network "owner" mode from the hub design: one process claims the
// rig over USB (exactly as the standalone driver does), drains the SPSC ring,
// reframes the raw int16 IIQQ byte stream into fixed 360-sample CS16 datagrams
// per the iq_wire.h format, and emits them.
//
// This first cut establishes the owner + reframer and two verification sinks;
// the subscriber table and control plane (SUBSCRIBE/KEEPALIVE) are the next
// step and are intentionally absent here.
//
//   count sink (-c, default)  reframe and account, no socket. Proves the hub
//                             can own the device and produce correct framing.
//   single-dest (-1 H:P)      send every frame to one hardcoded ip:port, so a
//                             throwaway reader can validate the wire format
//                             before the control plane exists.
//
// Lifecycle mirrors the standalone CLI: open -> iq_off -> iq_on(band) ->
// ring_init -> ftdev_start -> drain/reframe loop -> ftdev_stop -> iq_off ->
// close. No SoapySDR dependency: the hub is a plain daemon (sockets + the
// shared transport), buildable on a headless owner box.

// POSIX feature test: clock_gettime/nanosleep (time.h), getopt (unistd.h).
// Explicit so the unit builds identically under -std=c11 and the toolchain
// default; a strict ISO mode otherwise hides these declarations.
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "ftdev.h"
#include "civ.h"
#include "ring.h"

#include "iq_frame.h"

//
// Tunables mirrored from the proven standalone path.
//

#define HUB_RING_CAP_BYTES	(1u << 24)	// 16 MiB SPSC ring (~2.2 s of I/Q)
#define HUB_XFER_COUNT		8
#define HUB_DRAIN_CHUNK		(1u << 20)	// 1 MiB drain buffer

//
// Reframer: bytes per complete on-the-wire frame of payload.
//

#define HUB_FRAME_PAYLOAD	IQ_PAYLOAD_BYTES	// 1440 = 360 samples * 4 B

//
// Signal handling
//

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

//
// Output sink — count-only or single hardcoded destination.
//

//
// Sink state. In count mode `fd` is -1 and only the running tallies move; in
// single-dest mode `fd` is a connected UDP socket and every frame is sent.
//

struct sink {
	int               fd;        // -1 = count only
	struct sockaddr_in dst;      // single-dest target
	uint64_t          frames;    // frames emitted
	uint64_t          payload;   // sample bytes emitted
	uint64_t          send_err;  // sendto failures
	uint32_t          checksum;  // cheap rolling fold, count-mode integrity
};

static int sink_open_single(struct sink *sk, const char *hostport)
{
	char buf[64];
	char *colon;
	long port;

	memset(sk, 0, sizeof(*sk));
	sk->fd = -1;

	if (strlen(hostport) >= sizeof(buf)) {
		fprintf(stderr, "destination too long: %s\n", hostport);
		return -1;
	}
	strcpy(buf, hostport);

	colon = strrchr(buf, ':');
	if (!colon) {
		fprintf(stderr, "destination must be HOST:PORT: %s\n", hostport);
		return -1;
	}
	*colon = '\0';
	port = strtol(colon + 1, NULL, 10);
	if (port <= 0 || port > 65535) {
		fprintf(stderr, "bad port in %s\n", hostport);
		return -1;
	}

	memset(&sk->dst, 0, sizeof(sk->dst));
	sk->dst.sin_family = AF_INET;
	sk->dst.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, buf, &sk->dst.sin_addr) != 1) {
		fprintf(stderr, "bad IPv4 address: %s\n", buf);
		return -1;
	}

	sk->fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (sk->fd < 0) {
		perror("socket");
		return -1;
	}

	return 0;
}

static void sink_init_count(struct sink *sk)
{
	memset(sk, 0, sizeof(*sk));
	sk->fd = -1;
}

static void sink_close(struct sink *sk)
{
	if (sk->fd >= 0)
		close(sk->fd);
	sk->fd = -1;
}

//
// Emit one fully-built datagram (header + payload already contiguous in buf).
//

static void sink_emit(struct sink *sk, const uint8_t *buf, size_t len,
                      size_t payload_bytes)
{
	sk->frames++;
	sk->payload += payload_bytes;

	if (sk->fd < 0) {
		// Count mode: fold the payload into a rolling checksum so a soak run
		// can show the byte stream is being consumed, not silently dropped.
		uint32_t c = sk->checksum;
		for (size_t i = IQ_HEADER_BYTES; i < len; i++)
			c = (c << 1 | c >> 31) ^ buf[i];
		sk->checksum = c;
		return;
	}

	if (sendto(sk->fd, buf, len, 0,
	           (struct sockaddr *)&sk->dst, sizeof(sk->dst)) < 0)
		sk->send_err++;
}

//
// Reframer: accumulate ring bytes, emit complete 360-sample frames.
//
// The ring hands back an arbitrary byte count of interleaved int16 IIQQ. A
// datagram needs exactly HUB_FRAME_PAYLOAD bytes; a drain rarely lands on that
// boundary, so the tail remainder (always < one frame) is carried in `acc`
// across iterations. Sample alignment is preserved because every carried and
// appended chunk is a whole number of frame-payload bytes plus the same
// remainder, and the ring only ever holds whole samples (4 B) by construction.
//

struct reframer {
	uint8_t  acc[HUB_FRAME_PAYLOAD]; // partial-frame carry
	size_t   acc_len;                // bytes currently held in acc
	uint32_t seq;                    // per-datagram sequence
	uint32_t sample_rate;            // Hz, constant for the run
	uint32_t center_freq;            // Hz, sampled at start (v1: fixed band)
	uint8_t  band;                   // IQ_BAND_*
	uint8_t  flags_pending;          // OR'd into the next emitted frame
};

static void reframer_init(struct reframer *rf, uint32_t rate,
                          uint32_t center, uint8_t band)
{
	memset(rf, 0, sizeof(*rf));
	rf->sample_rate = rate;
	rf->center_freq = center;
	rf->band = band;
	rf->flags_pending = IQ_FLAG_STREAM_RESTART; // first frame marks stream start
}

//
// Build and emit one frame from exactly HUB_FRAME_PAYLOAD bytes at `payload`.
//

static void reframer_emit_one(struct reframer *rf, struct sink *sk,
                              const uint8_t *payload)
{
	uint8_t frame[IQ_FRAME_BYTES];
	iq_frame_hdr hdr;

	iq_hdr_fill(&hdr, rf->seq, rf->sample_rate, rf->center_freq,
	            rf->band, rf->flags_pending, IQ_SAMPLES_PER_FRAME);

	size_t n = iq_frame_pack(frame, sizeof(frame), &hdr,
	                         (const int16_t *)payload);
	if (n == 0)
		return; // never happens with fixed sizing; guard anyway

	sink_emit(sk, frame, n, HUB_FRAME_PAYLOAD);

	rf->seq++;
	rf->flags_pending = 0; // one-shot flags cleared after first emit
}

//
// Feed `len` freshly-drained bytes through the reframer.
//

static void reframer_push(struct reframer *rf, struct sink *sk,
                          const uint8_t *data, size_t len)
{
	size_t off = 0;

	// Top up a partial carry first, emitting it once complete.
	if (rf->acc_len > 0) {
		size_t need = HUB_FRAME_PAYLOAD - rf->acc_len;
		size_t take = len < need ? len : need;
		memcpy(rf->acc + rf->acc_len, data, take);
		rf->acc_len += take;
		off += take;
		if (rf->acc_len == HUB_FRAME_PAYLOAD) {
			reframer_emit_one(rf, sk, rf->acc);
			rf->acc_len = 0;
		}
	}

	// Emit whole frames straight from the input.
	while (len - off >= HUB_FRAME_PAYLOAD) {
		reframer_emit_one(rf, sk, data + off);
		off += HUB_FRAME_PAYLOAD;
	}

	// Carry the remainder (< one frame, sample-aligned).
	if (off < len) {
		size_t rem = len - off;
		memcpy(rf->acc, data + off, rem);
		rf->acc_len = rem;
	}
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-s] [-c | -1 HOST:PORT] [-n SECS] [-x N] [-r POW2]\n"
		"  -s          SUB band (default MAIN)\n"
		"  -c          count/checksum frames, no network (default)\n"
		"  -1 H:P      send every frame to one UDP HOST:PORT (wire test)\n"
		"  -n SECS     auto-stop after SECS (0 = until SIGINT)\n"
		"  -x N        transfers in flight (default 8)\n"
		"  -r POW2     ring capacity bytes, power of two (default 1<<24)\n", p);
}

int main(int argc, char **argv)
{
	int sub = 0, run_secs = 0, xfers = HUB_XFER_COUNT, opt;
	size_t ring_cap = HUB_RING_CAP_BYTES;
	const char *single_dest = NULL;
	struct sink sk;

	while ((opt = getopt(argc, argv, "sc1:n:x:r:h")) != -1) {
		switch (opt) {
		case 's': sub = 1; break;
		case 'c': single_dest = NULL; break;
		case '1': single_dest = optarg; break;
		case 'n': run_secs = atoi(optarg); break;
		case 'x': xfers = atoi(optarg); break;
		case 'r': ring_cap = (size_t)1 << atoi(optarg); break;
		default: usage(argv[0]); return 2;
		}
	}

	if (single_dest) {
		if (sink_open_single(&sk, single_dest) != 0)
			return 1;
	} else {
		sink_init_count(&sk);
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	int err = 0;
	struct ftdev *d = ftdev_open(&err);
	if (!d) {
		fprintf(stderr, "open failed: %s\n", libusb_error_name(err));
		sink_close(&sk);
		return 1;
	}

	// Known state, then activate the selected band.
	civ_iq_off(d);
	if ((sub ? civ_iq_on_sub(d) : civ_iq_on_main(d)) != 0) {
		fprintf(stderr, "I/Q activation not acked\n");
		ftdev_close(d);
		sink_close(&sk);
		return 1;
	}

	uint8_t band = sub ? IQ_BAND_SUB : IQ_BAND_MAIN;
	uint64_t f = civ_get_freq(d, sub ? 1 : 0);
	uint32_t center = f ? (uint32_t)f : 0;

	fprintf(stderr, "I/Q activated on %s band, center %u Hz, sink=%s\n",
		sub ? "SUB" : "MAIN", center,
		single_dest ? single_dest : "count");

	struct ring ring;
	if (ring_init(&ring, ring_cap) != 0) {
		fprintf(stderr, "ring alloc failed\n");
		ftdev_close(d);
		sink_close(&sk);
		return 1;
	}

	if (ftdev_start(d, &ring, xfers, 0) != 0) {
		fprintf(stderr, "engine start failed\n");
		ring_free(&ring);
		ftdev_close(d);
		sink_close(&sk);
		return 1;
	}

	struct reframer rf;
	reframer_init(&rf, (uint32_t)IQ_RATE_SPS, center, band);

	uint8_t *chunk = malloc(HUB_DRAIN_CHUNK);
	if (!chunk) {
		fprintf(stderr, "drain buffer alloc failed\n");
		ftdev_stop(d);
		civ_iq_off(d);
		ring_free(&ring);
		ftdev_close(d);
		sink_close(&sk);
		return 1;
	}

	double t0 = now_s(), tmark = t0;
	uint64_t fmark = 0;

	while (!g_stop) {
		size_t got = ring_read(&ring, chunk, HUB_DRAIN_CHUNK);
		if (got) {
			reframer_push(&rf, &sk, chunk, got);
		} else {
			struct timespec ts = { 0, 2 * 1000 * 1000 }; // 2 ms
			nanosleep(&ts, NULL);
		}

		if (ftdev_device_gone(d)) {
			fprintf(stderr, "\ndevice disconnected\n");
			break;
		}

		double t = now_s();
		if (t - tmark >= 1.0) {
			double fps = (double)(sk.frames - fmark) / (t - tmark);
			fprintf(stderr,
				"\r%.1fs  %.0f frame/s  total %llu  "
				"err %llu  drop %llu  ring %zu%%  send_err %llu   ",
				t - t0, fps,
				(unsigned long long)sk.frames,
				(unsigned long long)ftdev_errors(d),
				(unsigned long long)ring_dropped(&ring),
				(ring_used(&ring) * 100) / ring.cap,
				(unsigned long long)sk.send_err);
			fflush(stderr);
			tmark = t; fmark = sk.frames;
		}
		if (run_secs > 0 && (t - t0) >= run_secs)
			break;
	}
	fprintf(stderr, "\n");

	ftdev_stop(d);
	civ_iq_off(d);

	uint64_t errs  = ftdev_errors(d);
	uint64_t drops = ring_dropped(&ring);

	fprintf(stderr,
		"stopped. frames %llu, payload %llu B, usb_err %llu, drop %llu B"
		", send_err %llu",
		(unsigned long long)sk.frames,
		(unsigned long long)sk.payload,
		(unsigned long long)errs,
		(unsigned long long)drops,
		(unsigned long long)sk.send_err);
	if (sk.fd < 0)
		fprintf(stderr, ", checksum %08x", sk.checksum);
	fprintf(stderr, "\n");

	free(chunk);
	ring_free(&ring);
	ftdev_close(d);
	sink_close(&sk);
	return 0;
}
