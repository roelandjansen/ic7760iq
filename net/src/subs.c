//
// subs.c — IC-7760 I/Q Hub subscriber table. See subs.h.
//

#include <string.h>

#include "subs.h"

//
// Address comparison helpers
//

static int addr_eq(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
	return a->sin_addr.s_addr == b->sin_addr.s_addr &&
	       a->sin_port == b->sin_port;
}

static int ip_eq(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
	return a->sin_addr.s_addr == b->sin_addr.s_addr;
}

//
// Lifecycle
//

void subs_init(sub_table *t)
{
	memset(t, 0, sizeof(*t));
}

subs_add_result subs_add(sub_table *t, const struct sockaddr_in *addr, double now)
{
	//
	// Exact ip:port already present => renewal, not a new slot. Checked first
	// so a client restart never trips the dup-ip guard against itself.
	//
	for (int i = 0; i < SUBS_MAX_EXTERNAL; i++) {
		if (t->slots[i].in_use && addr_eq(&t->slots[i].addr, addr)) {
			t->slots[i].last_seen = now;
			return SUBS_RENEWED;
		}
	}

	//
	// Same IP on a different port => dup-ip reject (one slot per source IP).
	//
	for (int i = 0; i < SUBS_MAX_EXTERNAL; i++) {
		if (t->slots[i].in_use && ip_eq(&t->slots[i].addr, addr))
			return SUBS_REJECT_DUP_IP;
	}

	//
	// New subscriber — first free slot, or full.
	//
	for (int i = 0; i < SUBS_MAX_EXTERNAL; i++) {
		if (!t->slots[i].in_use) {
			t->slots[i].in_use = 1;
			t->slots[i].addr = *addr;
			t->slots[i].last_seen = now;
			t->count++;
			return SUBS_ADDED;
		}
	}

	return SUBS_REJECT_FULL;
}

int subs_refresh(sub_table *t, const struct sockaddr_in *addr, double now)
{
	for (int i = 0; i < SUBS_MAX_EXTERNAL; i++) {
		if (t->slots[i].in_use && addr_eq(&t->slots[i].addr, addr)) {
			t->slots[i].last_seen = now;
			return 1;
		}
	}
	return 0;
}

int subs_remove(sub_table *t, const struct sockaddr_in *addr)
{
	for (int i = 0; i < SUBS_MAX_EXTERNAL; i++) {
		if (t->slots[i].in_use && addr_eq(&t->slots[i].addr, addr)) {
			t->slots[i].in_use = 0;
			t->count--;
			return 1;
		}
	}
	return 0;
}

int subs_sweep(sub_table *t, double now)
{
	int reclaimed = 0;

	for (int i = 0; i < SUBS_MAX_EXTERNAL; i++) {
		if (t->slots[i].in_use &&
		    now - t->slots[i].last_seen > SUBS_TIMEOUT_S) {
			t->slots[i].in_use = 0;
			t->count--;
			reclaimed++;
		}
	}

	return reclaimed;
}
