// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// downlink.h  --  server -> browser binary frames (WS binary opcode).
//
// First byte is always the type tag; layout after that is type-specific.
// Little-endian throughout, matching iq_wire.h's convention.

#ifndef WEBSDR_DOWNLINK_H
#define WEBSDR_DOWNLINK_H

#include <stdint.h>

//
// Frame types
//

#define DL_TYPE_AUDIO     1	// [1B type][int16 LE PCM mono, N samples]
#define DL_TYPE_METER     2	// [1B type][struct dl_meter_payload]
#define DL_TYPE_WATERFALL 3	// [1B type][uint16 LE n_bins][uint8 bins[n_bins]]

//
// DL_TYPE_METER payload -- packed, no padding, sent as raw bytes after the
// type tag.
//

struct dl_meter_payload {
	float dbfs;		// current signal level, pre-AGC
	float agc_gain_db;	// current AGC gain applied
} __attribute__((packed));

#endif // WEBSDR_DOWNLINK_H
