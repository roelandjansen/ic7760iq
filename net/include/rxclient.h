//
// rxclient.h — IC-7760 hub client (C side of soapy-net)
//
// Subscribes to a listen-mode hub over UDP, runs a background thread that
// drains I/Q frames into an internal SPSC ring and keeps the subscription
// alive with periodic keepalives, and exposes a consumer interface (used/read
// plus current stream parameters) for the SoapySDR module to drive.
//
// This is the reusable form of `iqnet -S`: the same SUBSCRIBE/KEEPALIVE/
// UNSUBSCRIBE handshake and frame validation, packaged so the C++ wrapper
// never touches sockets, threads, or the C11-atomic ring directly.
//

#ifndef RXCLIENT_H
#define RXCLIENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct rxclient; // opaque

//
// Create a client bound to hub `host:port` with `token_str` (16 hex => raw 8
// bytes, else hashed). `ring_cap_pow2` sizes the internal ring (bytes, power of
// two). Returns NULL on allocation/socket failure. Does not subscribe yet.
//
struct rxclient *rxclient_new(const char *host, int port,
                              const char *token_str, size_t ring_cap_pow2);

//
// Subscribe and start the background rx thread. Returns 0 on success (the
// SUBSCRIBE has been sent and the thread is running; SUBACK arrives async),
// nonzero on failure.
//
int rxclient_start(struct rxclient *c);

//
// Stop the rx thread, send UNSUBSCRIBE, and tear down. Safe to call once.
//
void rxclient_stop(struct rxclient *c);

//
// Destroy. Calls rxclient_stop first if still running.
//
void rxclient_delete(struct rxclient *c);

//
// Consumer interface — drain received I/Q.
//

size_t rxclient_used(const struct rxclient *c);                 // bytes available
size_t rxclient_read(struct rxclient *c, uint8_t *dst, size_t n); // CS16 bytes
uint64_t rxclient_dropped(const struct rxclient *c);            // ring overflow B

//
// Current stream parameters, taken from the most recent frame header. Valid
// once at least one frame has arrived (rxclient_connected() != 0). Before that
// they read 0.
//

uint32_t rxclient_center(const struct rxclient *c); // Hz
uint32_t rxclient_rate(const struct rxclient *c);   // Hz
uint8_t  rxclient_band(const struct rxclient *c);   // IQ_BAND_*

//
// 1 once at least one I/Q frame has been received, else 0. The C++ side uses
// this to honour the SoapySDR timeout contract before frames start flowing.
//
int rxclient_connected(const struct rxclient *c);

//
// Loss accounting from per-datagram sequence gaps (frames the client knows it
// missed on the wire, distinct from ring overflow).
//
uint64_t rxclient_lost(const struct rxclient *c);

#ifdef __cplusplus
}
#endif

#endif // RXCLIENT_H
