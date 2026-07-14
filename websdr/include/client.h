// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// client.h  --  one connected browser: its DSP chain, WS socket, and thread.
//
// Lifecycle: main.c's accept loop hands off an already-handshaken fd to
// ws_client_start(), which spawns ws_client_thread(). That thread owns the
// full per-client chain (NCO -> decimate -> demod -> AGC -> meter -> WS
// out) and a second, lighter task: draining control frames from the browser
// and applying them (ctl_parse + ctl_apply). Both tasks share one fd, so
// they run interleaved in the same thread rather than two threads racing on
// one socket -- see client.c for the poll()-based loop shape.

#ifndef WEBSDR_CLIENT_H
#define WEBSDR_CLIENT_H

#include <stdint.h>
#include <signal.h>
#include <pthread.h>

#include "iqbus.h"
#include "waterfall.h"
#include "dsp.h"
#include "demod.h"
#include "agc.h"
#include "meter.h"

//
// Chain tunables
//

#define WS_CLIENT_AUDIO_RATE_HZ   12000	// post-demod audio rate; FM widens its own filter within this
#define WS_CLIENT_DECIM_STAGES    5		// halfband cascade depth: 1.92 MSps -> 60 kSps (ratio 32)
						// paired with one decim5 stage (ratio 5) below for the
						// full 1.92 MSps / 12 kHz = 160 = 2^5*5 -- see client.c's
						// rate-plan comment
#define WS_CLIENT_AUDIO_BLOCK     512		// audio samples per DL_TYPE_AUDIO frame
#define WS_MAX_CLIENTS            5		// hard cap, enforced by main.c's accept loop

struct ws_client {
	int         fd;
	pthread_t   thread;
	int         slot;			// index into main.c's client table, for logging

	struct iqbus            *bus;
	uint64_t                  bus_pos;	// this client's read position into bus
	struct waterfall_state   *wf;
	uint64_t                  wf_gen_sent;	// last waterfall generation forwarded

	struct nco          nco;
	struct halfband     hb[WS_CLIENT_DECIM_STAGES];
	struct decim5       dec5;		// final /5 stage, after the halfband cascade
	struct demod_state  demod;
	struct agc_state    agc;
	struct meter_state  meter;

	int32_t     freq_offset_hz;		// current NCO offset, bounds-checked against bus sample_rate/2
	uint32_t    center_freq;		// cached from bus at connect, for offset bounds

	volatile sig_atomic_t stop;
};

//
// Initialises the DSP chain (NCO/decimator/demod/AGC/meter) at the given
// starting offset/mode/bw and spawns the client thread. fd must already
// have completed ws_handshake(). Returns 0 on success.
//

int ws_client_start(struct ws_client *c, int fd, int slot, struct iqbus *bus,
                     struct waterfall_state *wf,
                     int32_t start_freq_offset_hz, enum ws_mode start_mode,
                     uint32_t start_bw_hz);

//
// Signals stop and joins the thread. Closes fd. Safe to call once.
//

void ws_client_stop(struct ws_client *c);

//
// Thread entry (spawned by ws_client_start, not called directly).
//

void *ws_client_thread(void *arg);

#endif // WEBSDR_CLIENT_H
