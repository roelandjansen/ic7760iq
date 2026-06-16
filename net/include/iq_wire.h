//
// iq_wire.h — IC-7760 I/Q Hub wire format
//
// Shared transport core: the single I/Q producer's on-the-wire framing,
// consumed by both the hub (fan-out) and soapy-net (gqrx glue).
//
// All fields little-endian (fleet native byte order, matches rig .dat).
// Headers are 8-byte aligned so the I/Q payload starts on an 8-byte
// boundary and may be cast to int16_t* with no misalignment penalty.
//

#ifndef IQ_WIRE_H
#define IQ_WIRE_H

#include <stdint.h>

//
// Magic constants — distinguish I/Q from control on the shared port,
// and discard foreign packets on a shared NAT.
//

#define IQ_MAGIC  0x36375149u // 'I''Q''7''6' LE — I/Q data frames
#define CTL_MAGIC 0x374C5443u // 'C''T''L''7' LE — control frames

//
// Protocol versions — start at 1, bump on framing change.
//

#define IQ_VERSION  1
#define CTL_VERSION 1

//
// Sample format on the wire (header `format` field).
// CS16 always shipped; CF32 reserved for forward-compat only.
//

#define IQ_FMT_CS16 1
#define IQ_FMT_CF32 2

//
// Band selector (header `band` field).
//

#define IQ_BAND_MAIN 0
#define IQ_BAND_SUB  1

//
// I/Q header flag bits (header `flags` field).
//

#define IQ_FLAG_BAND_CHANGED   (1u << 0) // first frame after a band switch
#define IQ_FLAG_STREAM_RESTART (1u << 1) // first frame after producer restart

//
// Framing constants.
//
// CS16 = 4 bytes/sample (I16 + Q16). 360 samples = 1440 B payload + 24 B
// header = 1464 B total, under the 1472 B usable MTU (1500 - IP20 - UDP8):
// zero IP fragmentation. Fixed samples-per-frame, not fixed bytes — a future
// decimated tap changes the rate field, not the framing.
//

#define IQ_BYTES_PER_SAMPLE  4
#define IQ_SAMPLES_PER_FRAME 360
#define IQ_PAYLOAD_BYTES     (IQ_SAMPLES_PER_FRAME * IQ_BYTES_PER_SAMPLE) // 1440
#define IQ_HEADER_BYTES      24
#define IQ_FRAME_BYTES       (IQ_HEADER_BYTES + IQ_PAYLOAD_BYTES)         // 1464
#define IQ_MTU_USABLE        1472 // 1500 - IP(20) - UDP(8)

//
// Fixed complex sample rate. Also defined in the producer's ftdev.h; guarded so
// a consumer (soapy-net) that never includes ftdev.h still has the constant,
// and the hub including both headers sees no redefinition.
//
#ifndef IQ_RATE_SPS
#define IQ_RATE_SPS          1920000 // complex samples/sec (fixed)
#endif

//
// I/Q frame header — 24 bytes, little-endian, 8-byte aligned.
// Followed by n_samples * 4 bytes of interleaved I16Q16 payload.
//

typedef struct {
	//
	// Identity / versioning
	//
	uint32_t magic;       // IQ_MAGIC — discard foreign packets
	uint8_t  version;     // IQ_VERSION
	uint8_t  format;      // IQ_FMT_* — in practice always CS16
	uint8_t  band;        // IQ_BAND_*
	uint8_t  flags;       // IQ_FLAG_* bitmask

	//
	// Sequencing — per-datagram, wraps; client detects loss by gap size
	//
	uint32_t seq;         // +1 per datagram

	//
	// Stream description — self-describing, sent every frame
	//
	uint32_t sample_rate; // Hz, e.g. 1920000
	uint32_t center_freq; // Hz, current tuned center (HF fits 32-bit)
	uint16_t n_samples;   // samples in this datagram (360 at full rate)
	uint16_t reserved;    // zero, pads to 8-byte alignment
} iq_frame_hdr;

//
// Control packet types (control header `type` field).
//

#define CTL_TYPE_SUBSCRIBE   1
#define CTL_TYPE_SUBACK      2
#define CTL_TYPE_SUBNAK      3
#define CTL_TYPE_KEEPALIVE   4
#define CTL_TYPE_UNSUBSCRIBE 5

//
// SUBNAK reason codes (control header `reason` field).
//

#define CTL_REASON_NONE                0
#define CTL_REASON_BAD_TOKEN           1 // wrong/no token         (not retryable)
#define CTL_REASON_FULL                2 // external count == 8    (retryable)
#define CTL_REASON_DUP_IP              3 // source IP holds a slot (retryable)
#define CTL_REASON_BAD_VERSION         4 // protocol mismatch      (not retryable)
#define CTL_REASON_UNKNOWN_RESUBSCRIBE 5 // hub restarted; re-subscribe

//
// Control packet header — 16 bytes fixed, little-endian.
// SUBACK carries a band/rate/center echo payload after the header; all
// other types have empty payload.
//

typedef struct {
	//
	// Identity / versioning
	//
	uint32_t magic;   // CTL_MAGIC — distinct from IQ_MAGIC
	uint8_t  version; // CTL_VERSION
	uint8_t  type;    // CTL_TYPE_*
	uint16_t reason;  // CTL_REASON_* (SUBNAK only, else 0)

	//
	// Authentication — token in SUBSCRIBE and KEEPALIVE so a hijacker
	// cannot keep another holder's slot warm without it
	//
	uint64_t token;   // shared secret
} ctl_hdr;

//
// SUBACK payload — current stream parameters echoed to a new subscriber,
// so a mid-stream joiner labels its waterfall correctly from frame one.
//

typedef struct {
	uint8_t  band;        // IQ_BAND_*
	uint8_t  reserved[3]; // zero, align
	uint32_t sample_rate; // Hz
	uint32_t center_freq; // Hz
} ctl_suback_payload;

#endif // IQ_WIRE_H
