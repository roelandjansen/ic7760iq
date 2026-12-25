// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// ftdev.c  --  IC-7760 FT60x bridge transport implementation.
//
// Design notes
// ------------
// The FT60x bridge requires that each bulk read on a data pipe (0x84 I/Q,
// 0x82 CI-V ack) be paired with a read-request descriptor posted on 0x01 WHILE
// the read is already outstanding. We keep an async ring of 0x84 reads in
// flight; each (re)submission is followed by an async 0x01 request from a small
// pool. I/Q payload is pushed into the caller's SPSC ring from the completion
// callback.
//
// Threading: one event thread runs libusb_handle_events. All libusb calls that
// touch the device after start() are issued from that thread. CI-V requests
// from other threads are enqueued and executed by the event thread, with the
// caller blocking on a condition variable until the exchange completes. This
// avoids concurrent submission from multiple threads on one handle.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include "ftdev.h"

#define REQ_TIMEOUT_MS	1000
#define IQ_REQ_LEN	0x00010000	// 64 KB per I/Q request
#define CIV_REQ_LEN	0x00000040
#define FT_CMD_READ	1
#define REQ_POOL	(2 * MAX_XFERS)	// one per I/Q transfer, and room to spare
#define DRAIN_LOOPS	100		// of 20 ms, waiting for cancelled transfers
#define CIV_PAYLOAD_MAX	27		// cmd[32] less FE FE to from ... FD
#define MAX_XFERS	64

enum civ_state { CIV_IDLE, CIV_PENDING, CIV_DONE };

struct ftdev {
	libusb_context       *ctx;
	libusb_device_handle *h;

	// I/Q ring of async reads
	struct libusb_transfer *xfers[MAX_XFERS];
	uint8_t                *bufs[MAX_XFERS];
	int                     xfer_count;
	int                     xfer_size;
	int                     iq_live;	// submitted, not completed for good

	// async 0x01 request pool
	struct libusb_transfer *reqx[REQ_POOL];
	struct ft60x_ctrlreq    reqbuf[REQ_POOL];
	int                     reqnext;
	uint8_t                 req_busy[REQ_POOL];	// submitted, req_cb not run yet
	int                     req_live;	// how many of them
	uint32_t                idx;		// ft60x request sequence

	struct ring            *out;		// consumer ring (I/Q sink)

	// event thread
	pthread_t   thread;
	int         running;
	_Atomic int stop;
	_Atomic int device_gone;

	// stats
	_Atomic uint64_t bytes;
	_Atomic uint64_t errors;

	// CI-V cross-thread request
	pthread_mutex_t civ_lock;
	pthread_cond_t  civ_cv;
	enum civ_state  civ_state;
	const uint8_t  *civ_payload;
	int             civ_plen;
	uint8_t         civ_resp[64];
	int             civ_resp_len;
	int             thread_exited;	// under civ_lock: nobody serves requests
};

//
// EP0 config read
//

int ftdev_get_config(struct ftdev *d, struct ft60x_config *cfg)
{
	int rc = libusb_control_transfer(d->h,
		LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
		0xCF, 1, 0, (unsigned char *)cfg, sizeof(*cfg), REQ_TIMEOUT_MS);
	return (rc < 0) ? rc : 0;
}

//
// Async 0x01 request (from event-thread context only).
//

static void LIBUSB_CALL req_cb(struct libusb_transfer *x)
{
	struct ftdev *d = x->user_data;

	for (int i = 0; i < REQ_POOL; i++) {
		if (d->reqx[i] == x) {
			d->req_busy[i] = 0;
			d->req_live--;
			break;
		}
	}
	if (x->status != LIBUSB_TRANSFER_COMPLETED &&
	    x->status != LIBUSB_TRANSFER_CANCELLED)
		atomic_fetch_add_explicit(&d->errors, 1, memory_order_relaxed);
}

static int post_request(struct ftdev *d, uint8_t pipe, uint32_t len)
{
	int slot = -1;

	// A slot still in flight belongs to libusb: neither its transfer nor its
	// buffer may be touched until req_cb has run. Take the next free one.
	for (int i = 0; i < REQ_POOL; i++) {
		int s = (d->reqnext + i) % REQ_POOL;
		if (!d->req_busy[s]) { slot = s; break; }
	}
	if (slot < 0) {
		atomic_fetch_add_explicit(&d->errors, 1, memory_order_relaxed);
		return LIBUSB_ERROR_BUSY;
	}

	struct libusb_transfer *x = d->reqx[slot];
	struct ft60x_ctrlreq *r = &d->reqbuf[slot];
	d->reqnext = (slot + 1) % REQ_POOL;

	memset(r, 0, sizeof(*r));
	r->idx = ++d->idx;
	r->pipe = pipe;
	r->cmd = FT_CMD_READ;
	r->len = len;

	libusb_fill_bulk_transfer(x, d->h, EP_REQ_OUT, (unsigned char *)r,
		sizeof(*r), req_cb, d, REQ_TIMEOUT_MS);
	int rc = libusb_submit_transfer(x);
	if (rc == 0) {
		d->req_busy[slot] = 1;
		d->req_live++;
	} else {
		atomic_fetch_add_explicit(&d->errors, 1, memory_order_relaxed);
	}
	return rc;
}

//
// I/Q completion: push payload, resubmit, re-request. iq_live counts the
// transfers libusb still owns; it drops when one is not resubmitted.
//

static void LIBUSB_CALL iq_cb(struct libusb_transfer *x)
{
	struct ftdev *d = x->user_data;

	if (x->status == LIBUSB_TRANSFER_COMPLETED) {
		if (x->actual_length > 0) {
			ring_write(d->out, x->buffer, x->actual_length);
			atomic_fetch_add_explicit(&d->bytes, x->actual_length,
				memory_order_relaxed);
		}
	} else if (x->status == LIBUSB_TRANSFER_NO_DEVICE) {
		atomic_store_explicit(&d->device_gone, 1, memory_order_relaxed);
		d->iq_live--;
		return;	// do not resubmit
	} else if (x->status != LIBUSB_TRANSFER_CANCELLED) {
		atomic_fetch_add_explicit(&d->errors, 1, memory_order_relaxed);
		// Best-effort: clear a possible stall before resubmitting.
		libusb_clear_halt(d->h, EP_IQ_IN);
	}

	if (!atomic_load_explicit(&d->stop, memory_order_relaxed)) {
		if (libusb_submit_transfer(x) == 0) {
			post_request(d, EP_IQ_IN, IQ_REQ_LEN);
			return;
		}
		atomic_fetch_add_explicit(&d->errors, 1, memory_order_relaxed);
	}
	d->iq_live--;
}

//
// CI-V exchange executed in event-thread context. Submits an async 0x82 read,
// posts its request, sends the command, and waits (within the event loop) for
// the ack. Fills d->civ_resp and signals the waiting caller.
//

struct civ_ack_ctx { int done; uint8_t *buf; int len; };

static void LIBUSB_CALL civ_ack_cb(struct libusb_transfer *x)
{
	struct civ_ack_ctx *c = x->user_data;
	c->len = (x->status == LIBUSB_TRANSFER_COMPLETED) ? x->actual_length : 0;
	c->done = 1;
}

static void civ_run_locked(struct ftdev *d)
{
	uint8_t cmd[32];
	int n = 0, sent = 0;
	struct civ_ack_ctx c = { 0, d->civ_resp, 0 };
	struct libusb_transfer *rx = libusb_alloc_transfer(0);

	if (!rx) { d->civ_resp_len = 0; return; }

	libusb_fill_bulk_transfer(rx, d->h, EP_CIV_IN, d->civ_resp,
		sizeof(d->civ_resp), civ_ack_cb, &c, 1500);
	if (libusb_submit_transfer(rx) != 0) {
		libusb_free_transfer(rx);
		d->civ_resp_len = 0;
		return;
	}
	post_request(d, EP_CIV_IN, CIV_REQ_LEN);

	cmd[n++] = 0xfe; cmd[n++] = 0xfe; cmd[n++] = 0xb2; cmd[n++] = 0xe0;
	memcpy(&cmd[n], d->civ_payload, d->civ_plen); n += d->civ_plen;
	cmd[n++] = 0xfd;
	while (n % 4) cmd[n++] = 0xff;
	libusb_bulk_transfer(d->h, EP_CIV_OUT, cmd, n, &sent, REQ_TIMEOUT_MS);

	// Pump events until the ack read completes (bounded).
	struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
	while (!c.done) {
		struct timeval tv = { 0, 20000 };
		libusb_handle_events_timeout(d->ctx, &tv);
		struct timespec t1; clock_gettime(CLOCK_MONOTONIC, &t1);
		double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
		if (dt > 2.0) break;
	}
	if (!c.done) {
		libusb_cancel_transfer(rx);
		while (!c.done) {
			struct timeval tv = { 0, 20000 };
			libusb_handle_events_timeout(d->ctx, &tv);
		}
	}
	d->civ_resp_len = c.len;
	libusb_free_transfer(rx);
}

//
// Event thread: drives libusb, services queued CI-V requests.
//

static void *event_thread(void *arg)
{
	struct ftdev *d = arg;
	while (!atomic_load_explicit(&d->stop, memory_order_relaxed)) {
		struct timeval tv = { 0, 50000 };	// 50 ms
		libusb_handle_events_timeout(d->ctx, &tv);

		// Service a pending CI-V request, if any.
		pthread_mutex_lock(&d->civ_lock);
		if (d->civ_state == CIV_PENDING) {
			civ_run_locked(d);
			d->civ_state = CIV_DONE;
			pthread_cond_broadcast(&d->civ_cv);
		}
		pthread_mutex_unlock(&d->civ_lock);

		if (atomic_load_explicit(&d->device_gone, memory_order_relaxed))
			break;
	}

	// Nobody serves CI-V requests from here on: release waiting callers.
	pthread_mutex_lock(&d->civ_lock);
	d->thread_exited = 1;
	pthread_cond_broadcast(&d->civ_cv);
	pthread_mutex_unlock(&d->civ_lock);
	return NULL;
}

//
// Public CI-V: enqueue and wait. Before the engine starts (no thread), runs
// inline. One request at a time: a second caller waits for its turn. Fails with
// LIBUSB_ERROR_NO_DEVICE when the event thread has ended (device gone, stop).
//

static void civ_copy_resp(const struct ftdev *d, uint8_t *resp, int *resp_len)
{
	if (resp && resp_len) {
		memcpy(resp, d->civ_resp, d->civ_resp_len);
		*resp_len = d->civ_resp_len;
	}
}

int ftdev_civ(struct ftdev *d, const uint8_t *payload, int plen,
	uint8_t *resp, int *resp_len)
{
	int rc = 0;

	if (plen < 0 || plen > CIV_PAYLOAD_MAX)
		return LIBUSB_ERROR_INVALID_PARAM;
	if (resp_len) *resp_len = 0;

	pthread_mutex_lock(&d->civ_lock);
	if (!d->running) {
		// inline path (used during open/activation before the thread runs)
		d->civ_payload = payload; d->civ_plen = plen;
		civ_run_locked(d);
		civ_copy_resp(d, resp, resp_len);
		pthread_mutex_unlock(&d->civ_lock);
		return 0;
	}

	while (d->civ_state != CIV_IDLE && !d->thread_exited)
		pthread_cond_wait(&d->civ_cv, &d->civ_lock);
	if (d->thread_exited) {
		pthread_mutex_unlock(&d->civ_lock);
		return LIBUSB_ERROR_NO_DEVICE;
	}

	d->civ_payload = payload; d->civ_plen = plen;
	d->civ_state = CIV_PENDING;
	while (d->civ_state != CIV_DONE && !d->thread_exited)
		pthread_cond_wait(&d->civ_cv, &d->civ_lock);
	if (d->civ_state == CIV_DONE)
		civ_copy_resp(d, resp, resp_len);
	else
		rc = LIBUSB_ERROR_NO_DEVICE;
	d->civ_state = CIV_IDLE;
	pthread_cond_broadcast(&d->civ_cv);	// the next caller's turn
	pthread_mutex_unlock(&d->civ_lock);
	return rc;
}

//
// Open / config
//

struct ftdev *ftdev_open(int *err)
{
	struct ftdev *d = calloc(1, sizeof(*d));
	int rc;
	if (!d) { if (err) *err = LIBUSB_ERROR_NO_MEM; return NULL; }

	pthread_mutex_init(&d->civ_lock, NULL);
	pthread_cond_init(&d->civ_cv, NULL);
	d->civ_state = CIV_IDLE;

	if ((rc = libusb_init(&d->ctx)) != 0) goto fail;
	d->h = libusb_open_device_with_vid_pid(d->ctx, IC7760_VID, IC7760_PID);
	if (!d->h) { rc = LIBUSB_ERROR_NO_DEVICE; goto fail_ctx; }

	libusb_set_auto_detach_kernel_driver(d->h, 1);
	if ((rc = libusb_claim_interface(d->h, IFACE_MGMT)) != 0) goto fail_close;
	if ((rc = libusb_claim_interface(d->h, IFACE_IQ)) != 0) {
		libusb_release_interface(d->h, IFACE_MGMT);
		goto fail_close;
	}

	struct ft60x_config cfg;
	if ((rc = ftdev_get_config(d, &cfg)) != 0) goto fail_release;

	// Allocate the async 0x01 request pool now, so CI-V activation (which runs
	// before ftdev_start) has it available.
	for (int i = 0; i < REQ_POOL; i++) {
		d->reqx[i] = libusb_alloc_transfer(0);
		if (!d->reqx[i]) { rc = LIBUSB_ERROR_NO_MEM; goto fail_pool; }
	}

	return d;

fail_pool:
	for (int i = 0; i < REQ_POOL; i++)
		if (d->reqx[i]) { libusb_free_transfer(d->reqx[i]); d->reqx[i] = NULL; }
fail_release:
	libusb_release_interface(d->h, IFACE_IQ);
	libusb_release_interface(d->h, IFACE_MGMT);
fail_close:
	libusb_close(d->h);
fail_ctx:
	libusb_exit(d->ctx);
fail:
	if (err) *err = rc;
	free(d);
	return NULL;
}

//
// Start / stop engine
//

// Run the event loop until libusb owns none of our transfers (bounded). Only
// with the event thread gone. Nonzero when some are still in flight.
static int drain_transfers(struct ftdev *d)
{
	for (int i = 0; i < DRAIN_LOOPS && (d->iq_live > 0 || d->req_live > 0); i++) {
		struct timeval tv = { 0, 20000 };
		libusb_handle_events_timeout(d->ctx, &tv);
	}
	return d->iq_live > 0 || d->req_live > 0;
}

// Cancel, drain and free the I/Q transfers. Any still in flight after the drain
// are leaked on purpose: libusb may yet write to them.
static void iq_teardown(struct ftdev *d)
{
	atomic_store_explicit(&d->stop, 1, memory_order_relaxed);
	for (int i = 0; i < d->xfer_count; i++)
		if (d->xfers[i]) libusb_cancel_transfer(d->xfers[i]);
	drain_transfers(d);

	const int leak = d->iq_live > 0;
	if (leak)
		fprintf(stderr, "ftdev: %d I/Q transfers did not finish\n", d->iq_live);
	for (int i = 0; i < d->xfer_count; i++) {
		if (!leak) {
			if (d->xfers[i]) libusb_free_transfer(d->xfers[i]);
			free(d->bufs[i]);
		}
		d->xfers[i] = NULL;
		d->bufs[i] = NULL;
	}
}

int ftdev_start(struct ftdev *d, struct ring *out, int xfer_count, int xfer_size)
{
	int rc = 0;

	if (xfer_count < 1 || xfer_count > MAX_XFERS) xfer_count = 8;
	if (xfer_size <= 0) xfer_size = IQ_REQ_LEN;
	d->out = out;
	d->xfer_count = xfer_count;
	d->xfer_size = xfer_size;
	d->thread_exited = 0;
	atomic_store_explicit(&d->stop, 0, memory_order_relaxed);

	for (int i = 0; i < xfer_count; i++) {
		d->bufs[i] = malloc(xfer_size);
		d->xfers[i] = libusb_alloc_transfer(0);
		if (!d->bufs[i] || !d->xfers[i]) { rc = LIBUSB_ERROR_NO_MEM; goto fail; }
		libusb_fill_bulk_transfer(d->xfers[i], d->h, EP_IQ_IN,
			d->bufs[i], xfer_size, iq_cb, d, 0);
		rc = libusb_submit_transfer(d->xfers[i]);
		if (rc != 0) goto fail;
		d->iq_live++;
		post_request(d, EP_IQ_IN, IQ_REQ_LEN);
	}

	d->running = 1;
	if (pthread_create(&d->thread, NULL, event_thread, d) != 0) {
		d->running = 0;
		rc = LIBUSB_ERROR_OTHER;
		goto fail;
	}
	return 0;

fail:
	iq_teardown(d);	// those submitted already are in flight
	return rc;
}

void ftdev_stop(struct ftdev *d)
{
	if (!d->running) return;
	atomic_store_explicit(&d->stop, 1, memory_order_relaxed);
	pthread_join(d->thread, NULL);
	d->running = 0;
	iq_teardown(d);
}

void ftdev_close(struct ftdev *d)
{
	if (!d) return;
	ftdev_stop(d);
	for (int i = 0; i < REQ_POOL; i++)
		if (d->req_busy[i]) libusb_cancel_transfer(d->reqx[i]);
	drain_transfers(d);
	for (int i = 0; i < REQ_POOL; i++) {
		if (d->reqx[i] && !d->req_busy[i]) libusb_free_transfer(d->reqx[i]);
		d->reqx[i] = NULL;
	}
	libusb_release_interface(d->h, IFACE_IQ);
	libusb_release_interface(d->h, IFACE_MGMT);
	libusb_close(d->h);
	libusb_exit(d->ctx);
	pthread_mutex_destroy(&d->civ_lock);
	pthread_cond_destroy(&d->civ_cv);
	free(d);
}

uint64_t ftdev_bytes(const struct ftdev *d)
{ return atomic_load_explicit(&d->bytes, memory_order_relaxed); }

uint64_t ftdev_errors(const struct ftdev *d)
{ return atomic_load_explicit(&d->errors, memory_order_relaxed); }

int ftdev_device_gone(const struct ftdev *d)
{ return atomic_load_explicit(&d->device_gone, memory_order_relaxed); }
