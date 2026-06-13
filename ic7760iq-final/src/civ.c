// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// civ.c  --  IC-7760 CI-V helpers over the FT60x bridge.

#include <string.h>
#include "civ.h"

int civ_ack_ok(const uint8_t *resp, int len)
{
	// OK ack: FE FE E0 B2 FB FD ...   NG: ... FA ...
	for (int i = 0; i + 1 < len; i++) {
		if (resp[i] == 0xfb && resp[i + 1] == 0xfd) return 1;
		if (resp[i] == 0xfa && resp[i + 1] == 0xfd) return 0;
	}
	return 0;
}

int civ_iq_output(struct ftdev *d, int mode)
{
	uint8_t p[3] = { 0x1a, 0x0b, (uint8_t)mode };
	uint8_t resp[64];
	int rlen = 0;
	if (ftdev_civ(d, p, sizeof(p), resp, &rlen) != 0) return -1;
	return civ_ack_ok(resp, rlen) ? 0 : -1;
}

//
// Frequency BCD: command 25 expects band byte + 5 data bytes, each byte a pair
// of BCD digits, least-significant pair first. 10 digits total cover up to the
// GHz/100MHz fixed-0 positions.
//

int civ_set_freq(struct ftdev *d, int band, uint64_t hz)
{
	uint8_t p[8];
	uint8_t resp[64];
	int rlen = 0, n = 0;
	uint8_t digits[10];

	for (int i = 0; i < 10; i++) { digits[i] = hz % 10; hz /= 10; }

	p[n++] = 0x25;
	p[n++] = (uint8_t)band;			// 00 MAIN / 01 SUB
	// 5 data bytes, LS pair first: (d1<<4|d0), (d3<<4|d2), ...
	for (int i = 0; i < 5; i++)
		p[n++] = (uint8_t)((digits[2 * i + 1] << 4) | digits[2 * i]);

	if (ftdev_civ(d, p, n, resp, &rlen) != 0) return -1;
	return civ_ack_ok(resp, rlen) ? 0 : -1;
}

uint64_t civ_get_freq(struct ftdev *d, int band)
{
	uint8_t p[2] = { 0x25, (uint8_t)band };
	uint8_t resp[64];
	int rlen = 0;
	if (ftdev_civ(d, p, sizeof(p), resp, &rlen) != 0) return 0;

	// Reply: FE FE E0 B2 25 <band> <5 BCD data> FD ...
	// Find the 25 command echo, then band, then 5 data bytes.
	for (int i = 0; i + 7 < rlen; i++) {
		if (resp[i] == 0x25) {
			const uint8_t *dp = &resp[i + 2];	// skip cmd + band
			uint64_t hz = 0, mult = 1;
			for (int b = 0; b < 5; b++) {
				int lo = dp[b] & 0x0f;
				int hi = (dp[b] >> 4) & 0x0f;
				hz += lo * mult; mult *= 10;
				hz += hi * mult; mult *= 10;
			}
			return hz;
		}
	}
	return 0;
}
