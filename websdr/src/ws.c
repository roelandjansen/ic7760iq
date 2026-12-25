// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// ws.c  --  RFC 6455 handshake + frame I/O. See ws.h for scope/limits.
//
// SHA1 and base64 below are self-contained (no OpenSSL dependency) --
// the handshake is the only place this daemon needs either.

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#include "ws.h"

#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

//
// SHA1 (public-domain shape, RFC 3174) -- only used on the ~60-byte
// handshake key, not in the data path, so no attempt to make it fast.
//

struct sha1_ctx {
	uint32_t h[5];
	uint64_t len;
	uint8_t  buf[64];
	int      buf_len;
};

static uint32_t rol(uint32_t v, int b) { return (v << b) | (v >> (32 - b)); }

static void sha1_block(struct sha1_ctx *c, const uint8_t *p)
{
	uint32_t w[80];
	for (int i = 0; i < 16; i++)
		w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
		       ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
	for (int i = 16; i < 80; i++)
		w[i] = rol(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);

	uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];

	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20)      { f = (b & cc) | ((~b) & d);       k = 0x5A827999; }
		else if (i < 40) { f = b ^ cc ^ d;                  k = 0x6ED9EBA1; }
		else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDC; }
		else             { f = b ^ cc ^ d;                  k = 0xCA62C1D6; }

		uint32_t tmp = rol(a, 5) + f + e + k + w[i];
		e = d; d = cc; cc = rol(b, 30); b = a; a = tmp;
	}

	c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

static void sha1_init(struct sha1_ctx *c)
{
	c->h[0] = 0x67452301; c->h[1] = 0xEFCDAB89; c->h[2] = 0x98BADCFE;
	c->h[3] = 0x10325476; c->h[4] = 0xC3D2E1F0;
	c->len = 0;
	c->buf_len = 0;
}

static void sha1_update(struct sha1_ctx *c, const uint8_t *data, size_t n)
{
	c->len += n;
	while (n > 0) {
		size_t take = 64 - c->buf_len;
		if (take > n) take = n;
		memcpy(c->buf + c->buf_len, data, take);
		c->buf_len += (int)take;
		data += take;
		n -= take;
		if (c->buf_len == 64) {
			sha1_block(c, c->buf);
			c->buf_len = 0;
		}
	}
}

static void sha1_final(struct sha1_ctx *c, uint8_t out[20])
{
	uint64_t bitlen = c->len * 8;
	uint8_t pad = 0x80;
	sha1_update(c, &pad, 1);
	uint8_t zero = 0;
	while (c->buf_len != 56)
		sha1_update(c, &zero, 1);
	uint8_t lenbuf[8];
	for (int i = 0; i < 8; i++)
		lenbuf[i] = (uint8_t)(bitlen >> (56 - 8 * i));
	// direct block append: bypasses sha1_update's own length accounting
	memcpy(c->buf + 56, lenbuf, 8);
	sha1_block(c, c->buf);

	for (int i = 0; i < 5; i++) {
		out[i*4]   = (uint8_t)(c->h[i] >> 24);
		out[i*4+1] = (uint8_t)(c->h[i] >> 16);
		out[i*4+2] = (uint8_t)(c->h[i] >> 8);
		out[i*4+3] = (uint8_t)(c->h[i]);
	}
}

static void base64_encode(const uint8_t *in, size_t n, char *out)
{
	static const char tbl[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t i = 0, o = 0;
	while (i + 3 <= n) {
		uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i+1] << 8) | in[i+2];
		out[o++] = tbl[(v >> 18) & 0x3F];
		out[o++] = tbl[(v >> 12) & 0x3F];
		out[o++] = tbl[(v >> 6) & 0x3F];
		out[o++] = tbl[v & 0x3F];
		i += 3;
	}
	size_t rem = n - i;
	if (rem == 1) {
		uint32_t v = (uint32_t)in[i] << 16;
		out[o++] = tbl[(v >> 18) & 0x3F];
		out[o++] = tbl[(v >> 12) & 0x3F];
		out[o++] = '='; out[o++] = '=';
	} else if (rem == 2) {
		uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i+1] << 8);
		out[o++] = tbl[(v >> 18) & 0x3F];
		out[o++] = tbl[(v >> 12) & 0x3F];
		out[o++] = tbl[(v >> 6) & 0x3F];
		out[o++] = '=';
	}
	out[o] = '\0';
}

//
// Socket helpers
//

static int read_full(int fd, void *buf, size_t n)
{
	uint8_t *p = buf;
	size_t got = 0;
	while (got < n) {
		ssize_t r = recv(fd, p + got, n - got, 0);
		if (r <= 0) return -1;
		got += (size_t)r;
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t n)
{
	const uint8_t *p = buf;
	size_t sent = 0;
	while (sent < n) {
		// MSG_NOSIGNAL: a browser gone mid-frame must not raise SIGPIPE, whose
		// default action ends the whole server.
		ssize_t w = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
		if (w <= 0) return -1;
		sent += (size_t)w;
	}
	return 0;
}

//
// Handshake
//

#define HANDSHAKE_MAX_S	10

static time_t mono_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

int ws_handshake(int fd)
{
	char req[4096];
	size_t len = 0;
	const time_t start = mono_s();

	// Read until the blank line terminating the HTTP request headers. The socket's
	// receive timeout bounds each read, HANDSHAKE_MAX_S all of them.
	while (len < sizeof(req) - 1) {
		if (mono_s() - start > HANDSHAKE_MAX_S) return -1;
		ssize_t r = recv(fd, req + len, 1, 0);
		if (r <= 0) return -1;
		len += (size_t)r;
		req[len] = '\0';
		if (len >= 4 && memcmp(req + len - 4, "\r\n\r\n", 4) == 0)
			break;
	}

	// Find "Sec-WebSocket-Key:" case-sensitively-enough (browsers send
	// this exact casing); a stricter parser is not worth it here.
	const char *key_hdr = "Sec-WebSocket-Key:";
	char *p = strstr(req, key_hdr);
	if (!p) return -1;
	p += strlen(key_hdr);
	while (*p == ' ') p++;
	char *end = strstr(p, "\r\n");
	if (!end) return -1;

	char key[256];
	size_t klen = (size_t)(end - p);
	if (klen >= sizeof(key)) return -1;
	memcpy(key, p, klen);
	key[klen] = '\0';

	char concat[256 + sizeof(WS_GUID)];
	snprintf(concat, sizeof(concat), "%s%s", key, WS_GUID);

	struct sha1_ctx sc;
	uint8_t digest[20];
	sha1_init(&sc);
	sha1_update(&sc, (const uint8_t *)concat, strlen(concat));
	sha1_final(&sc, digest);

	char accept[32];
	base64_encode(digest, sizeof(digest), accept);

	char resp[256];
	int n = snprintf(resp, sizeof(resp),
		"HTTP/1.1 101 Switching Protocols\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Accept: %s\r\n\r\n", accept);

	return write_full(fd, resp, (size_t)n);
}

//
// Frame send (server -> client, always unmasked per RFC 6455)
//

int ws_send(int fd, int opcode, const void *data, size_t len)
{
	uint8_t hdr[10];
	size_t hlen = 0;

	hdr[hlen++] = 0x80 | (uint8_t)(opcode & 0x0F);	// FIN=1

	if (len < 126) {
		hdr[hlen++] = (uint8_t)len;
	} else if (len <= 0xFFFF) {
		hdr[hlen++] = 126;
		hdr[hlen++] = (uint8_t)(len >> 8);
		hdr[hlen++] = (uint8_t)(len);
	} else {
		hdr[hlen++] = 127;
		for (int i = 7; i >= 0; i--)
			hdr[hlen++] = (uint8_t)((uint64_t)len >> (8 * i));
	}

	if (write_full(fd, hdr, hlen) != 0) return -1;
	if (len > 0 && write_full(fd, data, len) != 0) return -1;
	return 0;
}

//
// Frame receive (client -> server, always masked per RFC 6455)
//

ssize_t ws_recv(int fd, void *buf, size_t cap, int *opcode)
{
	uint8_t hdr[2];
	if (read_full(fd, hdr, 2) != 0) return -1;

	int fin  = (hdr[0] & 0x80) != 0;
	int op   = hdr[0] & 0x0F;
	int mask = (hdr[1] & 0x80) != 0;
	uint64_t plen = hdr[1] & 0x7F;

	if (!fin || op == WS_OP_CONT) return -1;	// no fragmentation support (see ws.h)
	if (!mask) return -1;				// client frames MUST be masked

	if (plen == 126) {
		uint8_t ext[2];
		if (read_full(fd, ext, 2) != 0) return -1;
		plen = ((uint64_t)ext[0] << 8) | ext[1];
	} else if (plen == 127) {
		uint8_t ext[8];
		if (read_full(fd, ext, 8) != 0) return -1;
		plen = 0;
		for (int i = 0; i < 8; i++)
			plen = (plen << 8) | ext[i];
	}

	if (plen > WS_MAX_CLIENT_FRAME || plen > cap) return -1;

	uint8_t maskkey[4];
	if (read_full(fd, maskkey, 4) != 0) return -1;

	if (plen > 0 && read_full(fd, buf, (size_t)plen) != 0) return -1;
	uint8_t *b = buf;
	for (uint64_t i = 0; i < plen; i++)
		b[i] ^= maskkey[i % 4];

	// Not a data frame. Back to the caller, not on to the next frame: that read
	// would block, and with it the audio of this client.
	if (op == WS_OP_PING) {
		if (ws_send(fd, WS_OP_PONG, buf, (size_t)plen) != 0) return -1;
		return WS_RECV_CONTROL;
	}
	if (op == WS_OP_PONG)
		return WS_RECV_CONTROL;	// unsolicited pong, ignore
	if (op == WS_OP_CLOSE) {
		ws_send(fd, WS_OP_CLOSE, buf, (size_t)plen);
		return 0;
	}

	*opcode = op;
	return (ssize_t)plen;
}
