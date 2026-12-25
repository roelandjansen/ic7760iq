// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// main.c  --  websdr-server: browser-facing consumer of the ic7760iq hub.
//
// Shape mirrors soapy-net: subscribes to a listen-mode hub via rxclient
// (net/include/rxclient.h), same SUBSCRIBE/KEEPALIVE/UNSUBSCRIBE handshake,
// no libusb, no SoapySDR. What's different is the output side: instead of
// one SoapySDR stream to one local app, this fans the wideband I/Q out to
// up to WS_MAX_CLIENTS independent browser DSP chains over WebSocket.
//
//   rxclient (UDP, hub)
//        |  feeder thread: drains rxclient, writes into...
//        v
//   struct iqbus (broadcast ring, iqbus.h)
//        |  read independently by...
//        v
//   up to WS_MAX_CLIENTS client threads (client.h), each doing its own
//   NCO/decimate/demod/AGC/meter and writing WS frames back to its browser
//
//   struct waterfall_state (waterfall.h), recomputed by one shared thread,
//   forwarded by each client thread on its own connection
//
// nginx sits in front (TLS termination + static file serving for web/);
// this daemon binds loopback-only and is never exposed directly -- see
// websdr/nginx/websdr.conf.

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <errno.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include "rxclient.h"
#include "iq_wire.h"	// IQ_BYTES_PER_SAMPLE

#include "iqbus.h"
#include "waterfall.h"
#include "client.h"
#include "ws.h"

//
// Defaults
//

#define DEFAULT_HUB_PORT     7761	// TODO: confirm against net/hub-operator-guide.md's convention
#define DEFAULT_LISTEN_PORT  8765
#define DEFAULT_LISTEN_ADDR  "127.0.0.1"	// loopback only; nginx proxies from here
#define RXCLIENT_RING_POW2   (1u << 22)	// 4 MiB rxclient-side ring

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

// usleep() needs _DEFAULT_SOURCE under strict _POSIX_C_SOURCE; nanosleep is
// the portable POSIX.1-2008 primitive hub.c already uses for the same reason.
static void sleep_us(unsigned us)
{
	struct timespec ts = { .tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000 };
	nanosleep(&ts, NULL);
}

//
// Reads the first line of `path` as the hub token, trimming a trailing
// newline. Returned buffer is malloc'd and intentionally never freed --
// this is a long-lived daemon, and the token needs to outlive parse_opts().
// Preferred over -t for anything other than interactive testing: a token
// passed as a command-line argument is visible to any local user via
// `ps`/`/proc/<pid>/cmdline`; a token file can be chmod 600, root:websdr
// or similar (see websdr/systemd/websdr-server.service for the intended
// EnvironmentFile-free, file-based pattern).
//

static char *read_token_file(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		fprintf(stderr, "could not open token file %s: %s\n", path, strerror(errno));
		return NULL;
	}

	char line[512];
	if (!fgets(line, sizeof(line), f)) {
		fprintf(stderr, "token file %s is empty\n", path);
		fclose(f);
		return NULL;
	}
	fclose(f);

	size_t len = strlen(line);
	while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
		line[--len] = '\0';
	if (len == 0) {
		fprintf(stderr, "token file %s has no token on its first line\n", path);
		return NULL;
	}

	char *tok = malloc(len + 1);
	if (tok) memcpy(tok, line, len + 1);
	return tok;
}

struct opts {
	const char *hub_host;
	int         hub_port;
	const char *token;
	const char *listen_addr;
	int         listen_port;
	int32_t     start_freq_offset_hz;
	enum ws_mode start_mode;
	uint32_t    start_bw_hz;
	int         verbose;
};

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s -H hub_host [-P hub_port] {-t token | -T tokenfile} [-p listen_port]\n"
		"          [-f start_freq_offset_hz] [-M mode] [-b bw_hz] [-v]\n"
		"  -t token      hub auth token, given directly (visible via ps/proc --\n"
		"                fine for interactive testing, avoid for a running service)\n"
		"  -T tokenfile  read the hub auth token from the first line of this file\n"
		"                (preferred for systemd/production use -- see\n"
		"                websdr/systemd/websdr-server.service)\n"
		"  mode: am | fm | cw | cwr | usb | lsb   (default usb)\n",
		argv0);
}

static int parse_opts(int argc, char **argv, struct opts *o)
{
	memset(o, 0, sizeof(*o));
	o->hub_port = DEFAULT_HUB_PORT;
	o->listen_addr = DEFAULT_LISTEN_ADDR;
	o->listen_port = DEFAULT_LISTEN_PORT;
	o->start_mode = WS_MODE_USB;
	o->start_bw_hz = 0;	// 0 => demod_init applies the per-mode default

	int c;
	while ((c = getopt(argc, argv, "H:P:t:T:p:f:M:b:vh")) != -1) {
		switch (c) {
		case 'H': o->hub_host = optarg; break;
		case 'P': o->hub_port = atoi(optarg); break;
		case 't': o->token = optarg; break;
		case 'T':
			o->token = read_token_file(optarg);
			if (!o->token) return -1;
			break;
		case 'p': o->listen_port = atoi(optarg); break;
		case 'f': o->start_freq_offset_hz = (int32_t)atol(optarg); break;
		case 'M':
			if (ws_mode_from_name(optarg, &o->start_mode) != 0) {
				fprintf(stderr, "unknown mode: %s\n", optarg);
				return -1;
			}
			break;
		case 'b': o->start_bw_hz = (uint32_t)atol(optarg); break;
		case 'v': o->verbose = 1; break;
		case 'h': default: usage(argv[0]); return -1;
		}
	}
	if (!o->hub_host || !o->token) {
		usage(argv[0]);
		return -1;
	}
	return 0;
}

//
// Feeder thread: drains the hub subscription into the broadcast iqbus.
// Polling, not blocking -- rxclient_read() is a non-blocking ring drain
// (same shape as ring_read() in src/ring.h); a short sleep backs off when
// nothing is available rather than busy-spinning.
//

struct feeder_args {
	struct rxclient *rx;
	struct iqbus    *bus;
	volatile sig_atomic_t *stop;
};

#define FEEDER_BUF_SAMPLES 4096

static void *feeder_thread(void *arg)
{
	struct feeder_args *a = arg;
	int16_t *buf = malloc(FEEDER_BUF_SAMPLES * 2 * sizeof(int16_t));
	if (!buf) {
		fprintf(stderr, "websdr-server: out of memory\n");
		*a->stop = 1;	// nothing to serve without the feeder
		return NULL;
	}

	while (!*a->stop) {
		size_t avail_bytes = rxclient_used(a->rx);
		if (avail_bytes < IQ_BYTES_PER_SAMPLE) {
			sleep_us(2000);
			continue;
		}

		size_t want_bytes = FEEDER_BUF_SAMPLES * IQ_BYTES_PER_SAMPLE;
		if (want_bytes > avail_bytes) want_bytes = avail_bytes;
		want_bytes -= want_bytes % IQ_BYTES_PER_SAMPLE;

		size_t got_bytes = rxclient_read(a->rx, (uint8_t *)buf, want_bytes);
		if (got_bytes == 0) { sleep_us(2000); continue; }

		size_t n_samples = got_bytes / IQ_BYTES_PER_SAMPLE;
		iqbus_write(a->bus, buf, n_samples, rxclient_rate(a->rx), rxclient_center(a->rx));
	}

	free(buf);
	return NULL;
}

//
// Accept loop
//

#define ACCEPT_POLL_MS		500
#define CLIENT_IO_TIMEOUT_S	5

int main(int argc, char **argv)
{
	struct opts o;
	if (parse_opts(argc, argv, &o) != 0)
		return 1;

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);	// a client gone is an error from send(), not the end

	struct rxclient *rx = rxclient_new(o.hub_host, o.hub_port, o.token, RXCLIENT_RING_POW2);
	if (!rx) {
		fprintf(stderr, "rxclient_new failed\n");
		return 1;
	}
	if (rxclient_start(rx) != 0) {
		fprintf(stderr, "rxclient_start failed\n");
		return 1;
	}

	fprintf(stderr, "websdr-server: waiting for hub stream from %s:%d ...\n",
		o.hub_host, o.hub_port);
	while (!rxclient_connected(rx) && !g_stop)
		sleep_us(50000);
	if (g_stop) return 0;
	fprintf(stderr, "websdr-server: hub stream live (center=%u Hz, rate=%u Hz)\n",
		rxclient_center(rx), rxclient_rate(rx));

	struct iqbus bus;
	if (iqbus_init(&bus) != 0) {
		fprintf(stderr, "iqbus_init failed\n");
		return 1;
	}

	struct feeder_args fargs = { .rx = rx, .bus = &bus, .stop = &g_stop };
	pthread_t feeder_tid;
	if (pthread_create(&feeder_tid, NULL, feeder_thread, &fargs) != 0) {
		fprintf(stderr, "feeder thread failed\n");
		return 1;
	}

	// Wait for the feeder to land the first frame before starting the
	// waterfall thread and accepting clients, so both see real sample_rate.
	while (bus.head == 0 && !g_stop)
		sleep_us(20000);

	struct waterfall_state wf;
	waterfall_init(&wf);
	struct waterfall_thread_args wfargs = {
		.bus = &bus, .wf = &wf, .stop = &g_stop, .interval_ms = 200,
	};
	pthread_t wf_tid;
	if (pthread_create(&wf_tid, NULL, waterfall_thread, &wfargs) != 0) {
		fprintf(stderr, "waterfall thread failed\n");
		return 1;
	}

	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) { perror("socket"); return 1; }
	int one = 1;
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in addr = { 0 };
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)o.listen_port);
	if (inet_pton(AF_INET, o.listen_addr, &addr.sin_addr) != 1) {
		fprintf(stderr, "bad listen address: %s\n", o.listen_addr);
		return 1;
	}
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind"); return 1; }
	if (listen(lfd, 16) != 0) { perror("listen"); return 1; }

	fprintf(stderr, "websdr-server: listening on %s:%d (max %d clients)\n",
		o.listen_addr, o.listen_port, WS_MAX_CLIENTS);

	struct ws_client clients[WS_MAX_CLIENTS];
	int client_active[WS_MAX_CLIENTS] = { 0 };

	while (!g_stop) {
		// A finished thread leaves stop=1: join it, close its socket, free the slot
		for (int i = 0; i < WS_MAX_CLIENTS; i++) {
			if (client_active[i] && clients[i].stop) {
				ws_client_stop(&clients[i]);
				client_active[i] = 0;
				fprintf(stderr, "websdr-server: client gone, slot %d\n", i);
			}
		}

		// Bounded wait: accept() alone may sleep through a signal another thread took
		struct pollfd pfd = { .fd = lfd, .events = POLLIN };
		if (poll(&pfd, 1, ACCEPT_POLL_MS) <= 0)
			continue;

		struct sockaddr_in peer;
		socklen_t peerlen = sizeof(peer);
		int cfd = accept(lfd, (struct sockaddr *)&peer, &peerlen);
		if (cfd < 0) {
			if (errno == EINTR) continue;
			perror("accept");
			continue;
		}

		int slot = -1;
		for (int i = 0; i < WS_MAX_CLIENTS; i++) {
			if (!client_active[i]) { slot = i; break; }
		}

		if (slot < 0) {
			fprintf(stderr, "websdr-server: rejecting connection, %d/%d clients active\n",
				WS_MAX_CLIENTS, WS_MAX_CLIENTS);
			close(cfd);	// TODO: send a proper HTTP 503 before closing
			continue;
		}

		// Bounded reads and writes: a stalled client ends its own thread
		struct timeval tv = { CLIENT_IO_TIMEOUT_S, 0 };
		setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

		if (ws_client_start(&clients[slot], cfd, slot, &bus, &wf,
		                     o.start_freq_offset_hz, o.start_mode, o.start_bw_hz) != 0) {
			close(cfd);
			continue;
		}
		client_active[slot] = 1;
		int active = 0;
		for (int i = 0; i < WS_MAX_CLIENTS; i++)
			active += client_active[i];
		fprintf(stderr, "websdr-server: client connected, slot %d (%d/%d active)\n",
			slot, active, WS_MAX_CLIENTS);
	}

	for (int i = 0; i < WS_MAX_CLIENTS; i++)
		if (client_active[i]) ws_client_stop(&clients[i]);

	close(lfd);
	pthread_join(wf_tid, NULL);
	pthread_join(feeder_tid, NULL);
	rxclient_stop(rx);
	rxclient_delete(rx);
	iqbus_free(&bus);

	return 0;
}
