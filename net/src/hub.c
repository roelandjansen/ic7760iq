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
#include <fcntl.h>
#include <time.h>
#include <errno.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "ftdev.h"
#include "civ.h"
#include "ring.h"

#include "iq_frame.h"
#include "subs.h"
#include "netutil.h"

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
// Output sink — three modes:
//   count       fd<0, no socket; reframe and checksum (owner/framing soak).
//   single      one fixed destination; simple wire test, no control plane.
//   listen      bound UDP socket; receives control, fans I/Q out to all
//               registered subscribers. This is the real hub mode.
//

enum sink_mode { SINK_COUNT, SINK_SINGLE, SINK_LISTEN };

struct sink {
	enum sink_mode    mode;
	int               fd;        // <0 in count mode, else UDP socket
	struct sockaddr_in dst;      // SINK_SINGLE target
	uint64_t          token;     // SINK_LISTEN gate
	sub_table         subs;      // SINK_LISTEN fan-out set
	uint8_t           band;      // current stream band, for SUBACK
	uint32_t          rate;      // current stream rate, for SUBACK
	uint32_t          center;    // current stream center, for SUBACK
	uint64_t          frames;    // frames produced (one per reframed frame)
	uint64_t          payload;   // sample bytes produced
	uint64_t          sends;     // datagrams actually sent (sum over subs)
	uint64_t          send_err;  // sendto failures
	uint32_t          checksum;  // count-mode integrity fold
};

static void sink_init_count(struct sink *sk)
{
	memset(sk, 0, sizeof(*sk));
	sk->mode = SINK_COUNT;
	sk->fd = -1;
}

static int sink_open_single(struct sink *sk, const char *hostport)
{
	char buf[64];
	char *colon;
	long port;

	memset(sk, 0, sizeof(*sk));
	sk->mode = SINK_SINGLE;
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
	if (resolve_ipv4(buf, &sk->dst.sin_addr) != 0) {
		fprintf(stderr, "cannot resolve host: %s\n", buf);
		return -1;
	}

	sk->fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (sk->fd < 0) {
		perror("socket");
		return -1;
	}

	return 0;
}

//
// Open the listen/fan-out sink: bind one UDP port for both control and I/Q
// return path, non-blocking so the drain loop is never stalled by recv.
//

static int sink_open_listen(struct sink *sk, int port, uint64_t token,
                            uint8_t band, uint32_t rate, uint32_t center)
{
	memset(sk, 0, sizeof(*sk));
	sk->mode = SINK_LISTEN;
	sk->token = token;
	sk->band = band;
	sk->rate = rate;
	sk->center = center;
	subs_init(&sk->subs);

	sk->fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (sk->fd < 0) {
		perror("socket");
		return -1;
	}

	struct sockaddr_in la;
	memset(&la, 0, sizeof(la));
	la.sin_family = AF_INET;
	la.sin_addr.s_addr = htonl(INADDR_ANY);
	la.sin_port = htons((uint16_t)port);
	if (bind(sk->fd, (struct sockaddr *)&la, sizeof(la)) < 0) {
		perror("bind");
		close(sk->fd);
		sk->fd = -1;
		return -1;
	}

	int fl = fcntl(sk->fd, F_GETFL, 0);
	if (fl < 0 || fcntl(sk->fd, F_SETFL, fl | O_NONBLOCK) < 0) {
		perror("fcntl O_NONBLOCK");
		close(sk->fd);
		sk->fd = -1;
		return -1;
	}

	return 0;
}

static void sink_close(struct sink *sk)
{
	if (sk->fd >= 0)
		close(sk->fd);
	sk->fd = -1;
}

//
// Reply with a single control header (SUBACK uses sink_reply_suback instead).
//

static void sink_reply_ctl(struct sink *sk, const struct sockaddr_in *to,
                           uint8_t type, uint16_t reason)
{
	uint8_t pkt[sizeof(ctl_hdr)];
	size_t n = ctl_frame_pack(pkt, sizeof(pkt), type, reason, 0);
	if (n)
		sendto(sk->fd, pkt, n, 0, (const struct sockaddr *)to, sizeof(*to));
}

static void sink_reply_suback(struct sink *sk, const struct sockaddr_in *to)
{
	uint8_t pkt[sizeof(ctl_hdr) + sizeof(ctl_suback_payload)];
	size_t n = ctl_suback_pack(pkt, sizeof(pkt), sk->band, sk->rate, sk->center);
	if (n)
		sendto(sk->fd, pkt, n, 0, (const struct sockaddr *)to, sizeof(*to));
}

//
// Map a subscribe outcome to its wire reason and reply.
//

static void sink_handle_subscribe(struct sink *sk, const struct sockaddr_in *from)
{
	subs_add_result r = subs_add(&sk->subs, from, now_s());
	switch (r) {
	case SUBS_ADDED:
	case SUBS_RENEWED:
		sink_reply_suback(sk, from);
		break;
	case SUBS_REJECT_FULL:
		sink_reply_ctl(sk, from, CTL_TYPE_SUBNAK, CTL_REASON_FULL);
		break;
	case SUBS_REJECT_DUP_IP:
		sink_reply_ctl(sk, from, CTL_TYPE_SUBNAK, CTL_REASON_DUP_IP);
		break;
	}
}

//
// Process one received control datagram from `from`.
//

static void sink_handle_control(struct sink *sk, const uint8_t *buf, size_t len,
                                const struct sockaddr_in *from)
{
	ctl_hdr hdr;
	ctl_rx_result r = ctl_frame_parse(buf, len, &hdr, NULL);
	if (r == CTL_RX_BAD_VERSION) {
		sink_reply_ctl(sk, from, CTL_TYPE_SUBNAK, CTL_REASON_BAD_VERSION);
		return;
	}
	if (r != CTL_RX_OK)
		return; // short / bad magic / bad type: ignore

	switch (hdr.type) {
	case CTL_TYPE_SUBSCRIBE:
		if (hdr.token != sk->token) {
			sink_reply_ctl(sk, from, CTL_TYPE_SUBNAK, CTL_REASON_BAD_TOKEN);
			return;
		}
		sink_handle_subscribe(sk, from);
		break;

	case CTL_TYPE_KEEPALIVE:
		if (hdr.token != sk->token) {
			sink_reply_ctl(sk, from, CTL_TYPE_SUBNAK, CTL_REASON_BAD_TOKEN);
			return;
		}
		// Refresh if known; if unknown (hub restarted), ask them to re-subscribe.
		if (!subs_refresh(&sk->subs, from, now_s()))
			sink_reply_ctl(sk, from, CTL_TYPE_SUBNAK,
			               CTL_REASON_UNKNOWN_RESUBSCRIBE);
		break;

	case CTL_TYPE_UNSUBSCRIBE:
		if (hdr.token != sk->token)
			return;	// a forged sender address must not end someone's stream
		subs_remove(&sk->subs, from);
		break;

	default:
		break; // SUBACK/SUBNAK are hub->client; ignore if received
	}
}

//
// Drain the control socket: handle every pending datagram without blocking.
//

#define CTL_PER_PASS	64	// control datagrams handled per drain pass

static void sink_service_control(struct sink *sk)
{
	if (sk->mode != SINK_LISTEN)
		return;

	// Bounded: a flood on the port must not keep the loop from the I/Q ring.
	for (int i = 0; i < CTL_PER_PASS; i++) {
		uint8_t pkt[600]; // control packets are tiny; cap well above ctl_hdr
		struct sockaddr_in from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(sk->fd, pkt, sizeof(pkt), 0,
		                     (struct sockaddr *)&from, &fl);
		if (n < 0)
			break; // EAGAIN/EWOULDBLOCK: nothing more pending
		if (!ctl_is_control(pkt, (size_t)n))
			continue; // stray/foreign datagram on the port
		sink_handle_control(sk, pkt, (size_t)n, &from);
	}
}

//
// Periodic keepalive sweep; returns slots reclaimed.
//

static int sink_sweep(struct sink *sk)
{
	if (sk->mode != SINK_LISTEN)
		return 0;
	return subs_sweep(&sk->subs, now_s());
}

static int sink_subscriber_count(const struct sink *sk)
{
	return sk->mode == SINK_LISTEN ? sk->subs.count : 0;
}

//
// Emit one fully-built datagram (header + payload already contiguous in buf).
//

static void sink_emit(struct sink *sk, const uint8_t *buf, size_t len,
                      size_t payload_bytes)
{
	sk->frames++;
	sk->payload += payload_bytes;

	switch (sk->mode) {
	case SINK_COUNT: {
		// Fold payload so a soak run proves bytes are consumed, not dropped.
		uint32_t c = sk->checksum;
		for (size_t i = IQ_HEADER_BYTES; i < len; i++)
			c = (c << 1 | c >> 31) ^ buf[i];
		sk->checksum = c;
		break;
	}
	case SINK_SINGLE:
		if (sendto(sk->fd, buf, len, 0,
		           (struct sockaddr *)&sk->dst, sizeof(sk->dst)) < 0)
			sk->send_err++;
		else
			sk->sends++;
		break;

	case SINK_LISTEN:
		// Fan out to every live subscriber; per-client seq is shared here
		// (one stream, many sinks) which is fine for loss detection since
		// each client sees a monotonic seq.
		for (int i = 0; i < SUBS_MAX_EXTERNAL; i++) {
			if (!sk->subs.slots[i].in_use)
				continue;
			if (sendto(sk->fd, buf, len, 0,
			           (struct sockaddr *)&sk->subs.slots[i].addr,
			           sizeof(sk->subs.slots[i].addr)) < 0)
				sk->send_err++;
			else
				sk->sends++;
		}
		break;
	}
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
		"usage: %s [-s] [-c | -1 HOST:PORT | -l PORT] [-t TOKEN]\n"
		"          [-n SECS] [-x N] [-r POW2]\n"
		"  -s          SUB band (default MAIN)\n"
		"  -c          count/checksum frames, no network (default)\n"
		"  -1 H:P      send every frame to one UDP HOST:PORT (wire test)\n"
		"  -l PORT     listen: control + fan-out to subscribers (hub mode)\n"
		"  -t TOKEN    subscribe gate; 16 hex = raw 8 bytes, else hashed\n"
		"  -n SECS     auto-stop after SECS (0 = until SIGINT)\n"
		"  -x N        transfers in flight (default 8)\n"
		"  -r POW2     ring capacity bytes, power of two (default 1<<24)\n", p);
}

int main(int argc, char **argv)
{
	int sub = 0, run_secs = 0, xfers = HUB_XFER_COUNT, opt;
	size_t ring_cap = HUB_RING_CAP_BYTES;
	const char *single_dest = NULL;
	const char *token_str = NULL;
	int listen_port = 0;
	enum sink_mode want = SINK_COUNT;
	struct sink sk;

	while ((opt = getopt(argc, argv, "sc1:l:t:n:x:r:h")) != -1) {
		switch (opt) {
		case 's': sub = 1; break;
		case 'c': want = SINK_COUNT; break;
		case '1': want = SINK_SINGLE; single_dest = optarg; break;
		case 'l': want = SINK_LISTEN; listen_port = atoi(optarg); break;
		case 't': token_str = optarg; break;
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

	if (want == SINK_LISTEN && (listen_port <= 0 || listen_port > 65535)) {
		fprintf(stderr, "listen port out of range\n");
		return 2;
	}
	if (want == SINK_LISTEN && !token_str) {
		fprintf(stderr, "listen mode requires -t TOKEN (the subscribe gate)\n");
		return 2;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	int err = 0;
	struct ftdev *d = ftdev_open(&err);
	if (!d) {
		fprintf(stderr, "open failed: %s\n", libusb_error_name(err));
		return 1;
	}

	// Known state, then activate the selected band.
	civ_iq_off(d);
	if ((sub ? civ_iq_on_sub(d) : civ_iq_on_main(d)) != 0) {
		fprintf(stderr, "I/Q activation not acked\n");
		ftdev_close(d);
		return 1;
	}

	uint8_t band = sub ? IQ_BAND_SUB : IQ_BAND_MAIN;
	uint64_t f = civ_get_freq(d, sub ? 1 : 0);
	uint32_t center = f ? (uint32_t)f : 0;
	uint32_t rate = (uint32_t)IQ_RATE_SPS;

	// Bring up the chosen sink now that band/center are known.
	int sink_ok = 0;
	switch (want) {
	case SINK_COUNT:
		sink_init_count(&sk);
		sink_ok = 1;
		break;
	case SINK_SINGLE:
		sink_ok = (sink_open_single(&sk, single_dest) == 0);
		break;
	case SINK_LISTEN: {
		uint64_t tok = token_from_string(token_str);
		sink_ok = (sink_open_listen(&sk, listen_port, tok,
		                            band, rate, center) == 0);
		if (sink_ok)
			fprintf(stderr, "listening udp/%d, token set, %d slots max\n",
				listen_port, SUBS_MAX_EXTERNAL);
		break;
	}
	}
	if (!sink_ok) {
		ftdev_close(d);
		return 1;
	}

	fprintf(stderr, "I/Q activated on %s band, center %u Hz, mode=%s\n",
		sub ? "SUB" : "MAIN", center,
		want == SINK_COUNT ? "count" :
		want == SINK_SINGLE ? "single" : "listen");

	struct ring ring;
	if (ring_init(&ring, ring_cap) != 0) {
		fprintf(stderr, "ring alloc failed\n");
		sink_close(&sk);
		ftdev_close(d);
		return 1;
	}

	if (ftdev_start(d, &ring, xfers, 0) != 0) {
		fprintf(stderr, "engine start failed\n");
		ring_free(&ring);
		sink_close(&sk);
		ftdev_close(d);
		return 1;
	}

	struct reframer rf;
	reframer_init(&rf, rate, center, band);

	uint8_t *chunk = malloc(HUB_DRAIN_CHUNK);
	if (!chunk) {
		fprintf(stderr, "drain buffer alloc failed\n");
		ftdev_stop(d);
		civ_iq_off(d);
		ring_free(&ring);
		sink_close(&sk);
		ftdev_close(d);
		return 1;
	}

	double t0 = now_s(), tmark = t0, smark = t0;
	uint64_t fmark = 0;

	while (!g_stop) {
		// Service control first so new subscribers are registered before the
		// next batch of frames is fanned out.
		sink_service_control(&sk);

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

		// Keepalive sweep once per second.
		if (t - smark >= 1.0) {
			int reclaimed = sink_sweep(&sk);
			if (reclaimed)
				fprintf(stderr, "\nswept %d dead subscriber(s)\n", reclaimed);
			smark = t;
		}

		if (t - tmark >= 1.0) {
			double fps = (double)(sk.frames - fmark) / (t - tmark);
			fprintf(stderr,
				"\r%.1fs  %.0f frame/s  total %llu  subs %d  "
				"sent %llu  err %llu  drop %llu  ring %zu%%   ",
				t - t0, fps,
				(unsigned long long)sk.frames,
				sink_subscriber_count(&sk),
				(unsigned long long)sk.sends,
				(unsigned long long)sk.send_err,
				(unsigned long long)ring_dropped(&ring),
				(ring_used(&ring) * 100) / ring.cap);
			fflush(stderr);
			tmark = t; fmark = sk.frames;
		}
		if (run_secs > 0 && (t - t0) >= run_secs)
			break;
	}
	fprintf(stderr, "\n");

	ftdev_stop(d);
	civ_iq_off(d);

	fprintf(stderr,
		"stopped. frames %llu, payload %llu B, sent %llu, usb_err %llu"
		", drop %llu B, send_err %llu",
		(unsigned long long)sk.frames,
		(unsigned long long)sk.payload,
		(unsigned long long)sk.sends,
		(unsigned long long)ftdev_errors(d),
		(unsigned long long)ring_dropped(&ring),
		(unsigned long long)sk.send_err);
	if (sk.mode == SINK_COUNT)
		fprintf(stderr, ", checksum %08x", sk.checksum);
	fprintf(stderr, "\n");

	free(chunk);
	ring_free(&ring);
	sink_close(&sk);
	ftdev_close(d);
	return 0;
}
