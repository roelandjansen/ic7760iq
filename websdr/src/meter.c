// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// meter.c  --  see meter.h TODO: meter_update() body not yet implemented.

#include "meter.h"

#define METER_FLOOR_DBFS -120.0f

void meter_init(struct meter_state *m)
{
	m->dbfs = METER_FLOOR_DBFS;
	m->peak_hold = METER_FLOOR_DBFS;
}

void meter_update(struct meter_state *m, const float *samples, size_t n)
{
	// TODO: RMS over the block -> 20*log10(rms) -> m->dbfs, with
	// peak_hold decaying slowly toward dbfs between blocks (classic
	// S-meter ballistics: fast rise, slow fall). Floor held until then.
	(void)samples;
	(void)n;
	m->dbfs = METER_FLOOR_DBFS;
}
