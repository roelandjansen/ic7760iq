//
// iq_frame.c — IC-7760 I/Q Hub framing helpers
//
// See iq_frame.h. LE host, raw struct copy to/from the wire.
//

#include <string.h>

#include "iq_frame.h"

//
// Frame build — producer side
//

void iq_hdr_fill(iq_frame_hdr *hdr, uint32_t seq, uint32_t sample_rate,
                 uint32_t center_freq, uint8_t band, uint8_t flags,
                 uint16_t n_samples)
{
	if (n_samples > IQ_SAMPLES_PER_FRAME)
		n_samples = IQ_SAMPLES_PER_FRAME;

	hdr->magic       = IQ_MAGIC;
	hdr->version     = IQ_VERSION;
	hdr->format      = IQ_FMT_CS16;
	hdr->band        = band;
	hdr->flags       = flags;
	hdr->seq         = seq;
	hdr->sample_rate = sample_rate;
	hdr->center_freq = center_freq;
	hdr->n_samples   = n_samples;
	hdr->reserved    = 0;
}

size_t iq_frame_pack(uint8_t *buf, size_t buf_len, const iq_frame_hdr *hdr,
                     const int16_t *samples)
{
	size_t payload = (size_t)hdr->n_samples * IQ_BYTES_PER_SAMPLE;
	size_t total   = IQ_HEADER_BYTES + payload;

	if (hdr->n_samples > IQ_SAMPLES_PER_FRAME)
		return 0;
	if (buf_len < total)
		return 0;

	memcpy(buf, hdr, IQ_HEADER_BYTES);
	memcpy(buf + IQ_HEADER_BYTES, samples, payload);

	return total;
}

//
// Frame parse — consumer side
//

iq_rx_result iq_frame_parse(const uint8_t *buf, size_t len,
                            iq_frame_hdr *out_hdr,
                            const int16_t **out_payload)
{
	iq_frame_hdr hdr;
	uint32_t magic;
	size_t payload;

	if (len < IQ_HEADER_BYTES)
		return IQ_RX_SHORT;

	//
	// Byte-check magic before trusting any field — a foreign or control
	// packet on the shared NAT port must not be read as I/Q.
	//
	memcpy(&magic, buf, sizeof(magic));
	if (magic != IQ_MAGIC)
		return IQ_RX_BAD_MAGIC;

	memcpy(&hdr, buf, IQ_HEADER_BYTES);

	if (hdr.version != IQ_VERSION)
		return IQ_RX_BAD_VERSION;
	if (hdr.format != IQ_FMT_CS16)
		return IQ_RX_BAD_FORMAT;
	if (hdr.n_samples > IQ_SAMPLES_PER_FRAME)
		return IQ_RX_BAD_LENGTH;

	//
	// n_samples must agree with the datagram length exactly — no trailing
	// slack, no truncation.
	//
	payload = (size_t)hdr.n_samples * IQ_BYTES_PER_SAMPLE;
	if (len != IQ_HEADER_BYTES + payload)
		return IQ_RX_BAD_LENGTH;

	*out_hdr     = hdr;
	*out_payload = (const int16_t *)(buf + IQ_HEADER_BYTES);

	return IQ_RX_OK;
}

uint32_t iq_seq_gap(uint32_t prev, uint32_t curr, int have_prev)
{
	if (!have_prev)
		return 0;

	//
	// Unsigned wrap-safe: (curr - prev - 1) is the count of missing
	// datagrams between them. In order => curr == prev+1 => 0.
	//
	// A late or repeated datagram gives a "gap" of nearly 2^32: not a loss.
	//
	uint32_t gap = curr - prev - 1u;
	return gap > UINT32_MAX / 2 ? 0 : gap;
}

//
// Control frame check — shared port demux
//

int ctl_is_control(const uint8_t *buf, size_t len)
{
	uint32_t magic;

	if (len < sizeof(magic))
		return 0;

	memcpy(&magic, buf, sizeof(magic));

	return magic == CTL_MAGIC;
}

//
// Control frame build / parse
//

ctl_rx_result ctl_frame_parse(const uint8_t *buf, size_t len,
                              ctl_hdr *out_hdr,
                              const ctl_suback_payload **out_ack)
{
	ctl_hdr hdr;
	uint32_t magic;

	if (len < sizeof(ctl_hdr))
		return CTL_RX_SHORT;

	memcpy(&magic, buf, sizeof(magic));
	if (magic != CTL_MAGIC)
		return CTL_RX_BAD_MAGIC;

	memcpy(&hdr, buf, sizeof(ctl_hdr));

	if (hdr.version != CTL_VERSION)
		return CTL_RX_BAD_VERSION;
	if (hdr.type < CTL_TYPE_SUBSCRIBE || hdr.type > CTL_TYPE_UNSUBSCRIBE)
		return CTL_RX_BAD_TYPE;

	*out_hdr = hdr;

	if (out_ack) {
		*out_ack = NULL;
		if (hdr.type == CTL_TYPE_SUBACK &&
		    len >= sizeof(ctl_hdr) + sizeof(ctl_suback_payload))
			*out_ack = (const ctl_suback_payload *)(buf + sizeof(ctl_hdr));
	}

	return CTL_RX_OK;
}

size_t ctl_frame_pack(uint8_t *buf, size_t buf_len, uint8_t type,
                      uint16_t reason, uint64_t token)
{
	ctl_hdr hdr;

	if (buf_len < sizeof(ctl_hdr))
		return 0;

	hdr.magic   = CTL_MAGIC;
	hdr.version = CTL_VERSION;
	hdr.type    = type;
	hdr.reason  = reason;
	hdr.token   = token;

	memcpy(buf, &hdr, sizeof(hdr));
	return sizeof(hdr);
}

size_t ctl_suback_pack(uint8_t *buf, size_t buf_len, uint8_t band,
                       uint32_t sample_rate, uint32_t center_freq)
{
	ctl_suback_payload pl;
	size_t total = sizeof(ctl_hdr) + sizeof(pl);

	if (buf_len < total)
		return 0;

	ctl_frame_pack(buf, buf_len, CTL_TYPE_SUBACK, CTL_REASON_NONE, 0);

	pl.band = band;
	pl.reserved[0] = pl.reserved[1] = pl.reserved[2] = 0;
	pl.sample_rate = sample_rate;
	pl.center_freq = center_freq;

	memcpy(buf + sizeof(ctl_hdr), &pl, sizeof(pl));
	return total;
}

//
// Token derivation
//

//
// One hex nibble, or -1 if not a hex digit.
//

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

uint64_t token_from_string(const char *s)
{
	size_t n = strlen(s);

	//
	// Exact 16 hex chars => 8 raw bytes, MSB first. Any non-hex char falls
	// through to the FNV-1a path.
	//
	if (n == 16) {
		uint64_t v = 0;
		int ok = 1;
		for (size_t i = 0; i < 16; i++) {
			int h = hex_nibble(s[i]);
			if (h < 0) { ok = 0; break; }
			v = (v << 4) | (uint64_t)h;
		}
		if (ok)
			return v;
	}

	//
	// FNV-1a 64-bit fold. Stable, dependency-free; a gate, not a cipher.
	//
	uint64_t h = 1469598103934665603ULL; // FNV offset basis
	for (size_t i = 0; i < n; i++) {
		h ^= (uint8_t)s[i];
		h *= 1099511628211ULL;           // FNV prime
	}
	return h;
}
