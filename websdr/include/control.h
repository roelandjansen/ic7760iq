// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// control.h  --  browser -> server control messages.
//
// Same "-a K=V" shape as ic7760skimmer's network ingest, sent as a WS text
// frame: "freq=-4200;mode=usb;bw=2400". Any subset of keys may be present;
// omitted keys are left untouched by ctl_apply(). Deliberately not JSON --
// keeps the C-side parser tiny and dependency-free, matching the rest of
// this project's wire formats (iq_wire.h is binary for the same reason).

#ifndef WEBSDR_CONTROL_H
#define WEBSDR_CONTROL_H

#include <stddef.h>
#include <stdint.h>
#include "demod.h"

//
// Keys
//
//   freq   int32, Hz, offset from the hub's center_freq. Range is bounded
//          to +/- sample_rate/2 by ctl_apply(), not by the parser.
//   mode   one of ws_mode_from_name()'s tokens
//   bw     uint32, Hz, filter bandwidth request
//

struct ctl_msg {
	int          have_freq;
	int32_t      freq_offset_hz;

	int          have_mode;
	enum ws_mode mode;

	int          have_bw;
	uint32_t     bw_hz;
};

//
// Parses a ';'-separated "key=value" text frame of length len (not
// necessarily NUL-terminated -- WS text frames aren't). Unknown keys are
// ignored (forward-compatible). Returns 0 on success, -1 if a *known* key
// had an unparseable value.
//

int ctl_parse(const char *text, size_t len, struct ctl_msg *out);

#endif // WEBSDR_CONTROL_H
