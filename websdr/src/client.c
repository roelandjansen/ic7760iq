// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// client.c  --  per-client thread: one browser, one DSP chain, one socket.
//
// Rate plan:
//   bus rate (1.92 MSps, fixed by iq_wire.h IQ_RATE_SPS)
//     -> NCO mix (no rate change)
//     -> WS_CLIENT_DECIM_STAGES halfband-by-2 stages -> "intermediate" rate
//     -> crude complex-domain stride decimate -> ~WS_CLIENT_AUDIO_RATE_HZ
//        (TODO: replace with a real polyphase resampler; 1.92 MSps / 12 kHz
//        = 160 = 2^5*5, not a clean halfband-only ratio, hence the leftover
//        integer stride after the halfband cascade -- this still aliases
//        whatever sits above the new Nyquist straight back down)
//     -> demod (1:1, at the decimated rate -- USB/LSB/CW/CW-R's Hilbert
//        core needs to run near audio rate to have a flat response across
//        the voice/CW band with a reasonably small tap count; that's why
//        this stride decimate now happens *before* demod, not after)
//     -> AGC -> meter -> PCM16 -> DL_TYPE_AUDIO frame
//
// Control frames are drained with a non-blocking poll() at the top of every
// iteration rather than a second thread, since both control-in and audio-out
// share the one fd and RFC 6455 frames from a single connection must not be
// interleaved by two writers.

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <unistd.h>

#include "client.h"
#include "control.h"
#include "downlink.h"
#include "ws.h"

//
// Raw wideband samples pulled per iteration. Sized so that after the
// halfband cascade + crude stride decimate, roughly WS_CLIENT_AUDIO_BLOCK
// audio samples come out -- see the rate plan above. Derived at connect
// time in ws_client_thread() from the bus's actual sample rate rather than
// hardcoded, so a future change to IQ_RATE_SPS doesn't silently desync this.
//

#define RAW_CHUNK_MAX (1u << 17)	// 128K wideband samples/iteration ceiling

static void client_apply_ctl(struct ws_client *c, const struct ctl_msg *m)
{
	if (m->have_freq) {
		int32_t bound = (int32_t)(c->bus->sample_rate / 2);
		int32_t f = m->freq_offset_hz;
		if (f > bound) f = bound;
		if (f < -bound) f = -bound;
		c->freq_offset_hz = f;
		nco_set_freq(&c->nco, f, c->bus->sample_rate);
	}
	if (m->have_mode || m->have_bw) {
		enum ws_mode mode = m->have_mode ? m->mode : c->demod.mode;
		uint32_t bw = m->have_bw ? m->bw_hz : c->demod.bw_hz;
		demod_set_mode(&c->demod, mode, bw);
	}
}

//
// Drains at most one pending control frame without blocking. Returns -1 if
// the connection should be torn down (error or clean close).
//

static int poll_control(struct ws_client *c)
{
	struct pollfd pfd = { .fd = c->fd, .events = POLLIN };
	if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN))
		return 0;

	char buf[WS_MAX_CLIENT_FRAME];
	int op;
	ssize_t n = ws_recv(c->fd, buf, sizeof(buf), &op);
	if (n < 0) return -1;
	if (n == 0) return -1;	// clean close

	if (op == WS_OP_TEXT) {
		struct ctl_msg m;
		if (ctl_parse(buf, (size_t)n, &m) == 0)
			client_apply_ctl(c, &m);
		// malformed control text is logged by the caller's caller if
		// desired; not fatal to the connection either way
	}
	return 0;
}

int ws_client_start(struct ws_client *c, int fd, int slot, struct iqbus *bus,
                     struct waterfall_state *wf,
                     int32_t start_freq_offset_hz, enum ws_mode start_mode,
                     uint32_t start_bw_hz)
{
	memset(c, 0, sizeof(*c));
	c->fd = fd;
	c->slot = slot;
	c->bus = bus;
	c->wf = wf;
	c->bus_pos = bus->head;	// start at "now", not backlog

	uint32_t sr, cf;
	iqbus_params(bus, &sr, &cf);
	c->center_freq = cf;

	int32_t bound = (int32_t)(sr / 2);
	c->freq_offset_hz = start_freq_offset_hz;
	if (c->freq_offset_hz > bound) c->freq_offset_hz = bound;
	if (c->freq_offset_hz < -bound) c->freq_offset_hz = -bound;

	nco_init(&c->nco, c->freq_offset_hz, sr);
	for (int s = 0; s < WS_CLIENT_DECIM_STAGES; s++)
		halfband_init(&c->hb[s]);

	// demod operates at the post-decimate rate, not the raw bus rate --
	// see the rate-plan comment at the top of this file. Same derivation
	// ws_client_thread() uses for buffer sizing (duplicated here since
	// demod_init() needs it before the thread body runs).
	{
		uint32_t decim_ratio = 1u << WS_CLIENT_DECIM_STAGES;
		uint32_t intermediate_rate = sr / decim_ratio;
		uint32_t audio_stride = intermediate_rate / WS_CLIENT_AUDIO_RATE_HZ;
		if (audio_stride < 1) audio_stride = 1;
		double demod_rate = (double)intermediate_rate / (double)audio_stride;
		demod_init(&c->demod, start_mode, start_bw_hz, demod_rate);
	}

	agc_init(&c->agc, (float)WS_CLIENT_AUDIO_RATE_HZ);
	meter_init(&c->meter);

	if (pthread_create(&c->thread, NULL, ws_client_thread, c) != 0)
		return -1;
	return 0;
}

void ws_client_stop(struct ws_client *c)
{
	c->stop = 1;
	pthread_join(c->thread, NULL);
	close(c->fd);
}

void *ws_client_thread(void *arg)
{
	struct ws_client *c = arg;

	uint32_t sr = c->bus->sample_rate ? c->bus->sample_rate : 1920000;
	uint32_t decim_ratio = 1u << WS_CLIENT_DECIM_STAGES;
	uint32_t intermediate_rate = sr / decim_ratio;
	uint32_t audio_stride = intermediate_rate / WS_CLIENT_AUDIO_RATE_HZ;
	if (audio_stride < 1) audio_stride = 1;	// degenerate guard

	size_t raw_chunk = (size_t)WS_CLIENT_AUDIO_BLOCK * audio_stride * decim_ratio;
	if (raw_chunk > RAW_CHUNK_MAX) raw_chunk = RAW_CHUNK_MAX;

	int16_t *raw = malloc(raw_chunk * 2 * sizeof(int16_t));
	cf32_t  *bufA = malloc(raw_chunk * sizeof(cf32_t));
	cf32_t  *bufB = malloc(raw_chunk * sizeof(cf32_t));
	cf32_t  *baseband = malloc(WS_CLIENT_AUDIO_BLOCK * sizeof(cf32_t));
	float   *audio = malloc(WS_CLIENT_AUDIO_BLOCK * sizeof(float));
	int16_t *pcm = malloc(WS_CLIENT_AUDIO_BLOCK * sizeof(int16_t));
	uint8_t *wf_bins = malloc(WATERFALL_N_BINS);

	if (!raw || !bufA || !bufB || !baseband || !audio || !pcm || !wf_bins)
		goto out;	// allocation failure: nothing to serve, just exit

	// One-time handshake text frame: tells the browser the actual output
	// sample rate (audio_stride truncates, so this can be a little off
	// nominal WS_CLIENT_AUDIO_RATE_HZ -- see the rate-plan comment above).
	{
		uint32_t actual_rate = intermediate_rate / audio_stride;
		char hello[64];
		int n = snprintf(hello, sizeof(hello), "rate=%u;bands=%d",
		                  actual_rate, (int)(sr / 2));
		ws_send(c->fd, WS_OP_TEXT, hello, (size_t)n);
	}

	while (!c->stop) {
		if (poll_control(c) != 0)
			break;

		int overrun = 0;
		size_t got = iqbus_read(c->bus, &c->bus_pos, raw, raw_chunk, &overrun);
		if (overrun) {
			for (int s = 0; s < WS_CLIENT_DECIM_STAGES; s++)
				halfband_init(&c->hb[s]);
			continue;
		}
		if (got == 0) continue;

		nco_mix(&c->nco, raw, bufA, got);

		size_t n = got;
		cf32_t *cur = bufA, *nxt = bufB;
		for (int s = 0; s < WS_CLIENT_DECIM_STAGES; s++) {
			n = halfband_decim2(&c->hb[s], cur, n, nxt);
			cf32_t *tmp = cur; cur = nxt; nxt = tmp;
		}

		// Crude stride decimate to (near) audio rate, in the complex
		// domain -- see the rate-plan comment at the top of this file
		// for why this now happens before demod rather than after.
		// TODO: unfiltered, still aliases (tracked as buildplan item 3).
		size_t n_baseband = 0;
		for (size_t k = 0; k < n && n_baseband < WS_CLIENT_AUDIO_BLOCK; k += audio_stride)
			baseband[n_baseband++] = cur[k];

		if (n_baseband == 0) continue;

		size_t n_audio = demod_process(&c->demod, baseband, n_baseband, audio);

		meter_update(&c->meter, audio, n_audio);
		agc_apply(&c->agc, audio, n_audio);

		for (size_t k = 0; k < n_audio; k++) {
			float v = audio[k];
			if (v > 1.0f) v = 1.0f;
			if (v < -1.0f) v = -1.0f;
			pcm[k] = (int16_t)(v * 32767.0f);
		}

		uint8_t audio_frame[1 + WS_CLIENT_AUDIO_BLOCK * sizeof(int16_t)];
		audio_frame[0] = DL_TYPE_AUDIO;
		memcpy(audio_frame + 1, pcm, n_audio * sizeof(int16_t));
		if (ws_send(c->fd, WS_OP_BINARY, audio_frame, 1 + n_audio * sizeof(int16_t)) != 0)
			break;

		struct dl_meter_payload mp = { .dbfs = c->meter.dbfs, .agc_gain_db = 20.0f * 0.0f };
		// TODO: agc_gain_db above is a placeholder 0 dB until agc_apply
		// actually tracks/exposes its gain in dB; c->agc.gain exists
		// (linear) but converting needs log10f, deferred with the rest
		// of the AGC body.
		uint8_t meter_frame[1 + sizeof(mp)];
		meter_frame[0] = DL_TYPE_METER;
		memcpy(meter_frame + 1, &mp, sizeof(mp));
		ws_send(c->fd, WS_OP_BINARY, meter_frame, sizeof(meter_frame));

		uint64_t gen = waterfall_snapshot(c->wf, wf_bins, WATERFALL_N_BINS);
		if (gen != c->wf_gen_sent) {
			uint8_t wf_frame[3 + WATERFALL_N_BINS];
			wf_frame[0] = DL_TYPE_WATERFALL;
			wf_frame[1] = (uint8_t)(WATERFALL_N_BINS & 0xFF);
			wf_frame[2] = (uint8_t)((WATERFALL_N_BINS >> 8) & 0xFF);
			memcpy(wf_frame + 3, wf_bins, WATERFALL_N_BINS);
			if (ws_send(c->fd, WS_OP_BINARY, wf_frame, sizeof(wf_frame)) == 0)
				c->wf_gen_sent = gen;
		}
	}

out:
	free(raw); free(bufA); free(bufB);
	free(baseband); free(audio); free(pcm); free(wf_bins);
	return NULL;
}
