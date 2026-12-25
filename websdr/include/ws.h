// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// ws.h  --  minimal RFC 6455 WebSocket server: handshake + frame I/O.
//
// Deliberately hand-rolled rather than pulling in libwebsockets: this
// project's only external deps are libusb and SoapySDR, both essential; a
// full WS library is not, for the small, fixed set of frame types this
// daemon actually needs (one text control channel in, three binary types
// out -- see control.h / downlink.h). SHA1 + base64 for the handshake
// accept key are implemented locally in ws.c (no OpenSSL dependency).
//
// No permessage-deflate, no fragmentation support on receive (control
// messages are short and always sent as a single frame by the browser
// client in web/app.js), no client-initiated frames larger than
// WS_MAX_CLIENT_FRAME. Server->client frames (audio/meter/waterfall) are
// sent unfragmented and unmasked per RFC 6455 (server frames never mask).

#ifndef WEBSDR_WS_H
#define WEBSDR_WS_H

#include <stddef.h>
#include <sys/types.h>

//
// Opcodes (RFC 6455 section 5.2)
//

#define WS_OP_CONT   0x0
#define WS_OP_TEXT   0x1
#define WS_OP_BINARY 0x2
#define WS_OP_CLOSE  0x8
#define WS_OP_PING   0x9
#define WS_OP_PONG   0xA

#define WS_MAX_CLIENT_FRAME 4096	// control messages only; generous headroom

//
// Blocking HTTP Upgrade handshake on fd. Reads the request line + headers,
// validates the Upgrade/Connection/Version headers, computes the
// Sec-WebSocket-Accept key, and writes the 101 response. Returns 0 on
// success, -1 on a malformed/non-WS request (caller should close fd).
//

int ws_handshake(int fd);

//
// Sends one complete (unfragmented, unmasked) frame.
//

int ws_send(int fd, int opcode, const void *data, size_t len);

//
// Receives one complete frame (client frames are masked; unmasked here
// before returning). Writes payload into buf (cap bytes). *opcode is set
// to the frame's opcode. Returns payload length (>= 0), 0 on a clean
// WS_OP_CLOSE, -1 on error or a frame exceeding cap.
//
// PING is answered with PONG internally; it and PONG return WS_RECV_CONTROL:
// no data, the connection goes on.
//

#define WS_RECV_CONTROL (-2)


ssize_t ws_recv(int fd, void *buf, size_t cap, int *opcode);

#endif // WEBSDR_WS_H
