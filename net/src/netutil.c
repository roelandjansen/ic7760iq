//
// netutil.c — shared network helpers for the I/Q hub transport.
//
// SPDX-License-Identifier: GPL-3.0-or-later
//

#include <netdb.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "netutil.h"

//
// Resolve host (hostname or dotted-quad) to an IPv4 in_addr. getaddrinfo with
// AF_INET handles both: a literal is returned verbatim, a name is looked up
// for A records. The first result wins. Numeric ports are not parsed here —
// the callers already split HOST:PORT and pass the host part only — so the
// service is left NULL.
//
int resolve_ipv4(const char *host, struct in_addr *out)
{
	if (!host || !out)
		return -1;

	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family   = AF_INET;     // A records only; fleet is IPv4-only.
	hints.ai_socktype = SOCK_DGRAM;  // hub transport is UDP.

	struct addrinfo *res = NULL;
	if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)
		return -1;

	const struct sockaddr_in *sin = (const struct sockaddr_in *)res->ai_addr;
	*out = sin->sin_addr;
	freeaddrinfo(res);
	return 0;
}
