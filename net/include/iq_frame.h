//
// iq_frame.h — IC-7760 I/Q Hub framing helpers
//
// Producer-side: fill an I/Q header and lay out a frame.
// Consumer-side: validate a received datagram and detect sequence loss.
//
// LE host assumed (x86-64 fleet, matches wire format): structs are raw-copied
// to/from the wire with no per-field byte swap. Validation byte-checks magic
// and length before trusting any field, so a foreign or short packet on the
// shared NAT port is rejected, not decoded as garbage.
//

#ifndef IQ_FRAME_H
#define IQ_FRAME_H

#include <stddef.h>
#include <stdint.h>

#include "iq_wire.h"

//
// Frame build — producer side
//

//
// Fill an I/Q header in place. center_freq/sample_rate/band describe the
// current stream; seq and flags are caller-supplied (the hub owns the
// per-client seq counter and pulses flags on band-change / restart).
// n_samples is clamped to IQ_SAMPLES_PER_FRAME.
//
void iq_hdr_fill(iq_frame_hdr *hdr, uint32_t seq, uint32_t sample_rate,
                 uint32_t center_freq, uint8_t band, uint8_t flags,
                 uint16_t n_samples);

//
// Serialize header + CS16 payload into a contiguous datagram buffer.
// `samples` points to n_samples interleaved I16Q16 pairs. Returns the total
// byte count written, or 0 if the buffer is too small or n_samples is out of
// range. buf must hold at least IQ_FRAME_BYTES.
//
size_t iq_frame_pack(uint8_t *buf, size_t buf_len, const iq_frame_hdr *hdr,
                     const int16_t *samples);

//
// Frame parse — consumer side
//

//
// Validation result for a received datagram.
//

typedef enum {
	IQ_RX_OK = 0,        // valid I/Q frame
	IQ_RX_SHORT,         // datagram smaller than the header
	IQ_RX_BAD_MAGIC,     // not an I/Q frame (foreign / control / stray)
	IQ_RX_BAD_VERSION,   // version this build does not understand
	IQ_RX_BAD_LENGTH,    // n_samples disagrees with datagram length
	IQ_RX_BAD_FORMAT     // format field not understood (expect CS16)
} iq_rx_result;

//
// Validate a received datagram and expose its header and payload.
// On IQ_RX_OK: *out_hdr is the parsed header (copied out, alignment-safe) and
// *out_payload points into `buf` at the first sample (8-byte aligned if buf
// is). On any error the result code says why and out_* are left untouched.
//
iq_rx_result iq_frame_parse(const uint8_t *buf, size_t len,
                            iq_frame_hdr *out_hdr,
                            const int16_t **out_payload);

//
// Sequence-gap count between the previous and current seq, accounting for
// uint32 wrap. 0 = in order (curr == prev + 1). N>0 = N datagrams lost.
// Returns 0 for the first frame (caller passes have_prev=0).
//
uint32_t iq_seq_gap(uint32_t prev, uint32_t curr, int have_prev);

//
// Control frame check — shared port demux
//

//
// True if the datagram is a control frame (CTL_MAGIC), so the shared-port
// receive loop can route it to the control handler instead of the I/Q path.
// Length-safe: false on a datagram too short to hold the magic.
//
int ctl_is_control(const uint8_t *buf, size_t len);

//
// Control frame build / parse
//

//
// Validation result for a received control datagram.
//

typedef enum {
	CTL_RX_OK = 0,       // valid control frame, *out_hdr populated
	CTL_RX_SHORT,        // smaller than the control header
	CTL_RX_BAD_MAGIC,    // not a control frame
	CTL_RX_BAD_VERSION,  // control protocol version not understood
	CTL_RX_BAD_TYPE      // type field out of range
} ctl_rx_result;

//
// Parse and validate a received control datagram. On CTL_RX_OK *out_hdr is the
// copied-out header (alignment-safe) and, if the type is SUBACK and the
// datagram is long enough, *out_ack points at the trailing payload (else NULL).
// out_ack may be NULL if the caller does not care.
//
ctl_rx_result ctl_frame_parse(const uint8_t *buf, size_t len,
                              ctl_hdr *out_hdr,
                              const ctl_suback_payload **out_ack);

//
// Serialize a control header (no payload) into buf. Returns bytes written
// (sizeof ctl_hdr) or 0 if buf is too small. reason is meaningful for SUBNAK
// only; token for SUBSCRIBE/KEEPALIVE only (0 elsewhere).
//
size_t ctl_frame_pack(uint8_t *buf, size_t buf_len, uint8_t type,
                      uint16_t reason, uint64_t token);

//
// Serialize a SUBACK (header + band/rate/center payload) into buf. Returns
// bytes written or 0 if buf is too small.
//
size_t ctl_suback_pack(uint8_t *buf, size_t buf_len, uint8_t band,
                       uint32_t sample_rate, uint32_t center_freq);

//
// Token derivation
//

//
// Derive an 8-byte token from a user string. If `s` is exactly 16 hexadecimal
// characters it is parsed as 8 raw bytes (big-endian over the hex), giving
// exact byte control; otherwise the string is folded with FNV-1a. This is a
// gate to keep the open internet out, not a cryptographic boundary — a holder
// can still reshare the token, which is acceptable for personal use.
//
uint64_t token_from_string(const char *s);

#endif // IQ_FRAME_H
