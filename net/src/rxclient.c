// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// rxclient.c  --  IC-7760 hub client: UDP subscribe + background rx into a ring.
//
// See rxclient.h. The background thread owns the socket: it sends SUBSCRIBE,
// then loops receiving datagrams (I/Q -> ring, control -> handshake state),
// firing a KEEPALIVE every 5 s and re-subscribing if the hub reports it has
// forgotten us. readStream on the C++ side is a pure ring consumer.

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>

#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "ring.h"
#include "iq_frame.h"
#include "netutil.h"
#include "rxclient.h"

#define RXC_KEEPALIVE_S 5

struct rxclient {
	int                fd;
	struct sockaddr_in hub;
	uint64_t           token;

	struct ring        ring;       // C11-atomic SPSC; written here, read by C++
	pthread_t          thread;
	int                thread_ok;  // 1 if pthread_create succeeded
	volatile int       stop;       // request thread exit

	// Latest stream params (single-writer = rx thread; word-sized reads on the
	// consumer side are atomic enough for display/labelling purposes).
	volatile uint32_t  center;
	volatile uint32_t  rate;
	volatile uint8_t   band;
	volatile int       connected;

	volatile uint64_t  lost;       // per-datagram seq gaps
	uint32_t           prev_seq;
	int                have_prev;
};

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void send_ctl(struct rxclient *c, uint8_t type)
{
	uint8_t pkt[sizeof(ctl_hdr)];
	size_t n = ctl_frame_pack(pkt, sizeof(pkt), type, 0, c->token);
	if (n)
		sendto(c->fd, pkt, n, 0,
		       (struct sockaddr *)&c->hub, sizeof(c->hub));
}

//
// Background receive loop.
//

static void *rx_thread(void *arg)
{
	struct rxclient *c = arg;
	uint8_t pkt[IQ_FRAME_BYTES + 64];

	send_ctl(c, CTL_TYPE_SUBSCRIBE);
	double last_ka = now_s();
	int foreign_said = 0;

	while (!c->stop) {
		double t = now_s();
		if (t - last_ka >= RXC_KEEPALIVE_S) {
			send_ctl(c, CTL_TYPE_KEEPALIVE);
			last_ka = t;
		}

		struct sockaddr_in from;
		socklen_t fl = sizeof(from);
		ssize_t n = recvfrom(c->fd, pkt, sizeof(pkt), 0,
		                     (struct sockaddr *)&from, &fl);
		if (n < 0)
			continue; // recv timeout (set below) or interrupt: loop, keepalive

		// Only the hub feeds this stream: anyone who can reach the port could
		// put samples in otherwise.
		if (from.sin_addr.s_addr != c->hub.sin_addr.s_addr ||
		    from.sin_port != c->hub.sin_port) {
			if (!foreign_said) {
				char ip[INET_ADDRSTRLEN] = "?";
				inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
				fprintf(stderr, "rxclient: ignoring datagrams from %s:%u, not the hub\n",
					ip, (unsigned)ntohs(from.sin_port));
				foreign_said = 1;
			}
			continue;
		}

		if (ctl_is_control(pkt, (size_t)n)) {
			ctl_hdr h;
			const ctl_suback_payload *ack;
			if (ctl_frame_parse(pkt, (size_t)n, &h, &ack) != CTL_RX_OK)
				continue;
			if (h.type == CTL_TYPE_SUBNAK &&
			    h.reason == CTL_REASON_UNKNOWN_RESUBSCRIBE) {
				send_ctl(c, CTL_TYPE_SUBSCRIBE); // hub restarted
			}
			// SUBACK/other: nothing to do; params come from I/Q headers.
			continue;
		}

		iq_frame_hdr hdr;
		const int16_t *payload;
		if (iq_frame_parse(pkt, (size_t)n, &hdr, &payload) != IQ_RX_OK)
			continue;

		// Loss accounting from sequence gaps.
		uint32_t gap = iq_seq_gap(c->prev_seq, hdr.seq, c->have_prev);
		if (gap)
			c->lost += gap;
		c->prev_seq = hdr.seq;
		c->have_prev = 1;

		// Publish current stream params.
		c->center = hdr.center_freq;
		c->rate = hdr.sample_rate;
		c->band = hdr.band;
		c->connected = 1;

		// Push the CS16 payload into the ring (drops on overflow, counted).
		size_t bytes = (size_t)hdr.n_samples * IQ_BYTES_PER_SAMPLE;
		ring_write(&c->ring, (const uint8_t *)payload, bytes);
	}

	send_ctl(c, CTL_TYPE_UNSUBSCRIBE);
	return NULL;
}

//
// Lifecycle
//

struct rxclient *rxclient_new(const char *host, int port,
                              const char *token_str, size_t ring_cap_pow2)
{
	struct rxclient *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;

	if (ring_init(&c->ring, ring_cap_pow2) != 0) {
		free(c);
		return NULL;
	}

	c->fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (c->fd < 0) {
		ring_free(&c->ring);
		free(c);
		return NULL;
	}

	// 1 s recv timeout so the keepalive timer keeps ticking on a quiet stream
	// and stop is observed promptly.
	struct timeval tv = { 1, 0 };
	setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	memset(&c->hub, 0, sizeof(c->hub));
	c->hub.sin_family = AF_INET;
	c->hub.sin_port = htons((uint16_t)port);
	if (resolve_ipv4(host, &c->hub.sin_addr) != 0) {
		close(c->fd);
		ring_free(&c->ring);
		free(c);
		return NULL;
	}

	c->token = token_from_string(token_str);
	return c;
}

int rxclient_start(struct rxclient *c)
{
	c->stop = 0;
	if (pthread_create(&c->thread, NULL, rx_thread, c) != 0)
		return -1;
	c->thread_ok = 1;
	return 0;
}

void rxclient_stop(struct rxclient *c)
{
	if (c->thread_ok) {
		c->stop = 1;
		pthread_join(c->thread, NULL);
		c->thread_ok = 0;
	}
}

void rxclient_delete(struct rxclient *c)
{
	if (!c)
		return;
	rxclient_stop(c);
	if (c->fd >= 0)
		close(c->fd);
	ring_free(&c->ring);
	free(c);
}

//
// Consumer interface
//

size_t rxclient_used(const struct rxclient *c)
{
	return ring_used(&c->ring);
}

size_t rxclient_read(struct rxclient *c, uint8_t *dst, size_t n)
{
	return ring_read(&c->ring, dst, n);
}

uint64_t rxclient_dropped(const struct rxclient *c)
{
	return ring_dropped(&c->ring);
}

uint32_t rxclient_center(const struct rxclient *c)  { return c->center; }
uint32_t rxclient_rate(const struct rxclient *c)    { return c->rate; }
uint8_t  rxclient_band(const struct rxclient *c)    { return c->band; }
int      rxclient_connected(const struct rxclient *c) { return c->connected; }
uint64_t rxclient_lost(const struct rxclient *c)    { return c->lost; }
