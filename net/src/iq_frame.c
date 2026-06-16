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
	return curr - prev - 1u;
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
