// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// control.c  --  "key=value;key=value" parser for browser control frames.

#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "control.h"

#define CTL_MAX_TOKEN 64

static void copy_bounded(char *dst, size_t dstcap, const char *src, size_t n)
{
	if (n >= dstcap) n = dstcap - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

int ctl_parse(const char *text, size_t len, struct ctl_msg *out)
{
	memset(out, 0, sizeof(*out));

	size_t i = 0;
	while (i < len) {
		// find end of this "key=value" token
		size_t start = i;
		while (i < len && text[i] != ';') i++;
		size_t end = i;
		if (i < len) i++;	// skip ';'

		if (end == start) continue;	// empty token (e.g. trailing ';')

		// split on first '='
		size_t eq = start;
		while (eq < end && text[eq] != '=') eq++;
		if (eq == end) continue;	// no '=' in this token, ignore

		char key[CTL_MAX_TOKEN];
		char val[CTL_MAX_TOKEN];
		copy_bounded(key, sizeof(key), text + start, eq - start);
		copy_bounded(val, sizeof(val), text + eq + 1, end - (eq + 1));

		if (strcmp(key, "freq") == 0) {
			char *endp = NULL;
			long v = strtol(val, &endp, 10);
			if (endp == val) return -1;
			out->have_freq = 1;
			out->freq_offset_hz = (int32_t)v;
		} else if (strcmp(key, "mode") == 0) {
			enum ws_mode m;
			if (ws_mode_from_name(val, &m) != 0) return -1;
			out->have_mode = 1;
			out->mode = m;
		} else if (strcmp(key, "bw") == 0) {
			char *endp = NULL;
			unsigned long v = strtoul(val, &endp, 10);
			if (endp == val) return -1;
			out->have_bw = 1;
			out->bw_hz = (uint32_t)v;
		}
		// unknown key: ignored, forward-compatible
	}

	return 0;
}
