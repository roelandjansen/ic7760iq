//
// netutil.h — shared network helpers for the I/Q hub transport.
//
// IPv4-only by design: the fleet is IPv4-only (routed/tenant traffic), so the
// resolver asks for A records exclusively. A dotted-quad literal resolves as
// the degenerate case, so callers accept both "192.168.1.17" and "rig.local".
//
// SPDX-License-Identifier: GPL-3.0-or-later
//

#ifndef NETUTIL_H
#define NETUTIL_H

#include <netinet/in.h>

//
// Resolve host (hostname or dotted-quad IPv4) to an in_addr. Returns 0 on
// success and fills *out; returns -1 on failure (unknown name, no A record,
// or resolver error) and leaves *out untouched. Does not log: the caller owns
// the error message, since the three call sites word it differently.
//
int resolve_ipv4(const char *host, struct in_addr *out);

#endif // NETUTIL_H
