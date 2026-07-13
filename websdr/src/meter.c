// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// meter.c  --  RMS-to-dBFS signal meter with peak-hold ballistics.

#include <math.h>

#include "meter.h"

#define METER_FLOOR_DBFS      -120.0f
#define METER_PEAK_DECAY_DB_S   20.0f	// peak_hold release rate, dB/second

void meter_init(struct meter_state *m, float sample_rate_hz)
{
	m->dbfs = METER_FLOOR_DBFS;
	m->peak_hold = METER_FLOOR_DBFS;
	m->sample_rate_hz = sample_rate_hz;
}

void meter_update(struct meter_state *m, const float *samples, size_t n)
{
	if (n == 0) return;

	double sumsq = 0.0;
	for (size_t k = 0; k < n; k++)
		sumsq += (double)samples[k] * (double)samples[k];
	double rms = sqrt(sumsq / (double)n);

	float dbfs = (rms > 1e-9) ? 20.0f * log10f((float)rms) : METER_FLOOR_DBFS;
	if (dbfs < METER_FLOOR_DBFS) dbfs = METER_FLOOR_DBFS;
	m->dbfs = dbfs;

	// Peak hold: instant rise to a new higher level, fixed dB/s release
	// otherwise -- timed against sample_rate_hz so a caller's block size
	// doesn't change the perceived ballistics.
	float block_s = (float)n / m->sample_rate_hz;
	float decayed = m->peak_hold - METER_PEAK_DECAY_DB_S * block_s;
	m->peak_hold = (dbfs > decayed) ? dbfs : decayed;
}
