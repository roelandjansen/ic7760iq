// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// civ.h  --  IC-7760 CI-V helpers over the FT60x bridge.
//
// Thin layer over ftdev_civ(): activation, band select, frequency/mode set,
// using the I/Q-port CI-V command subset (1A 0B, 25, 26, 12, 29). Frame
// assembly (preamble/addresses/postamble/FF padding) is handled by ftdev_civ;
// these helpers build the command payload (command + subcommand + data).

#ifndef IC7760_CIV_H
#define IC7760_CIV_H

#include <stdint.h>
#include "ftdev.h"

//
// I/Q output control (1A 0B): 00=off, 01=MAIN, 02=SUB.
//

int civ_iq_output(struct ftdev *d, int mode);	// 0/1/2

static inline int civ_iq_on_main(struct ftdev *d){ return civ_iq_output(d, 1); }
static inline int civ_iq_on_sub (struct ftdev *d){ return civ_iq_output(d, 2); }
static inline int civ_iq_off    (struct ftdev *d){ return civ_iq_output(d, 0); }

//
// Set operating frequency (command 25) for a band (0=MAIN, 1=SUB), Hz.
// Encodes the 10-digit BCD little-endian-by-digit-pair form the rig expects.
//

int civ_set_freq(struct ftdev *d, int band, uint64_t hz);

//
// Read operating frequency (command 25). Returns Hz, or 0 on failure.
//

uint64_t civ_get_freq(struct ftdev *d, int band);

//
// Returns nonzero if the last ack indicated OK (FB), zero for NG (FA)/none.
//

int civ_ack_ok(const uint8_t *resp, int len);

#endif // IC7760_CIV_H
