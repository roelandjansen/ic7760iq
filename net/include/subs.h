//
// subs.h — IC-7760 I/Q Hub subscriber table
//
// Bounded set of external UDP subscribers, each an ip:port the hub streams I/Q
// to. Enforces the design caps (8 external max, one slot per source IP), tracks
// liveness via keepalive timestamps, and reclaims dead slots on a sweep.
//
// Local consumers are out of scope here: the cap bounds internet exposure, and
// LAN viewers read the UDP directly without occupying a slot.
//

#ifndef SUBS_H
#define SUBS_H

#include <stdint.h>
#include <time.h>

#include <netinet/in.h>

//
// Caps and timing — from the hub design.
//

#define SUBS_MAX_EXTERNAL 8   // hard cap on external subscribers
#define SUBS_KEEPALIVE_S  5   // client keepalive period
#define SUBS_TIMEOUT_S    15  // drop after this long unheard (3x keepalive)

//
// One subscriber slot.
//

typedef struct {
	int                in_use;
	struct sockaddr_in addr;     // ip:port to stream to
	double             last_seen; // monotonic seconds, refreshed on any packet
} sub_slot;

//
// The table.
//

typedef struct {
	sub_slot slots[SUBS_MAX_EXTERNAL];
	int      count;              // slots currently in use
} sub_table;

//
// Result of a subscribe attempt — maps directly to the wire reason codes.
//

typedef enum {
	SUBS_ADDED = 0,      // new slot registered
	SUBS_RENEWED,        // exact ip:port already present, liveness refreshed
	SUBS_REJECT_FULL,    // CTL_REASON_FULL
	SUBS_REJECT_DUP_IP   // CTL_REASON_DUP_IP (same IP, different port)
} subs_add_result;

//
// Lifecycle
//

void subs_init(sub_table *t);

//
// Attempt to register `addr`. Idempotent on an exact ip:port match (returns
// SUBS_RENEWED, refreshes last_seen). A different port on an IP that already
// holds a slot is SUBS_REJECT_DUP_IP. A new IP when full is SUBS_REJECT_FULL.
// `now` is monotonic seconds.
//
subs_add_result subs_add(sub_table *t, const struct sockaddr_in *addr, double now);

//
// Refresh liveness for a known subscriber on any packet (keepalive or
// re-subscribe). Returns 1 if the exact ip:port was found and refreshed, 0 if
// unknown (caller may then reply unknown-resubscribe).
//
int subs_refresh(sub_table *t, const struct sockaddr_in *addr, double now);

//
// Remove a subscriber by exact ip:port. Returns 1 if removed, 0 if absent.
//
int subs_remove(sub_table *t, const struct sockaddr_in *addr);

//
// Drop every slot whose last_seen is older than SUBS_TIMEOUT_S. Returns the
// number reclaimed.
//
int subs_sweep(sub_table *t, double now);

#endif // SUBS_H
