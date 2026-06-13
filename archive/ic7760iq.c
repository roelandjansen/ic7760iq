// ic7760iq.c  --  IC-7760 I/Q via FT60x concurrent request/read engine (M0)
//
// Key correction over earlier attempts: the 0x01 read-request descriptor must
// be posted WHILE a bulk read on the data pipe is already submitted and pending
// -- not sequentially. The usbmon capture of D3XX + HDSDR shows the 0x84 read
// outstanding (async) at the moment the 0x01 request is written; every
// sequential version (request-then-read or read-then-request on one thread)
// failed because the device only accepts the 0x01 request when the matching
// data read is already armed. This version uses libusb async transfers so a
// 0x84 read is always in flight, and posts the 0x01 request from the submit
// path. HDSDR proves this works at High Speed (480M), so link speed is not the
// gate -- concurrency is.
//
// Protocol facts (capture + FTDI/lambdaconcept reference):
//   device 0c26:004b, FT600-class, 600 FIFO mode, 4 channels, scheduled mode
//   (OptionalFeatureSupport=0). Config read via vendor 0xCF (session init).
//   ft60x_ctrlreq (20B LE): u32 idx; u8 pipe; u8 cmd; u8 unk1; u8 unk2;
//                           u32 len; u32 unk4; u32 unk5.  cmd=1=read.
//   I/Q on 0x84: 1.92 Msps int16 IIQQ LE, request len 0x10000 (64 KB).
//   CI-V on 0x02/0x82 (this transport) OR activate out-of-band on the control
//   port; here we activate via this transport's 0x02 after arming a 0x82 read.
//
// Build:  cc -O2 -Wall -o ic7760iq ic7760iq.c -lusb-1.0

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <libusb-1.0/libusb.h>

//
// Device / protocol constants
//

#define IC7760_VID		0x0c26
#define IC7760_PID		0x004b

#define IFACE_MGMT		0
#define IFACE_IQ		1

#define EP_REQ_OUT		0x01
#define EP_CIV_OUT		0x02
#define EP_CIV_IN		0x82
#define EP_IQ_IN		0x84

#define CIV_RIG_ADDR		0xb2
#define CIV_PC_ADDR		0xe0

#define IQ_BYTES_PER_SAMPLE	4
#define IQ_REQ_LEN		0x00010000
#define CIV_REQ_LEN		0x00000040

#define FT_CMD_READ		1
#define REQ_TIMEOUT_MS		1000

#define XFER_COUNT		8
#define XFER_SIZE		IQ_REQ_LEN

struct ft60x_config {
	uint16_t VendorID, ProductID;
	uint8_t  StringDescriptors[128];
	uint8_t  Reserved, PowerAttributes;
	uint16_t PowerConsumption;
	uint8_t  Reserved2, FIFOClock, FIFOMode, ChannelConfig;
	uint16_t OptionalFeatureSupport;
	uint8_t  BatteryChargingGPIOConfig, FlashEEPROMDetection;
	uint32_t MSIO_Control, GPIO_Control;
} __attribute__((packed));

struct ft60x_ctrlreq {
	uint32_t idx;
	uint8_t  pipe, cmd, unk1, unk2;
	uint32_t len, unk4, unk5;
} __attribute__((packed));

//
// Globals (POC scope)
//

static volatile sig_atomic_t g_stop = 0;
static uint32_t g_idx = 0;
static uint64_t g_bytes = 0;
static uint64_t g_errors = 0;
static FILE *g_dump = NULL;
static libusb_device_handle *g_h = NULL;

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

//
// EP0 vendor helpers
//

static int ft_get_config(libusb_device_handle *h, struct ft60x_config *cfg)
{
	int rc = libusb_control_transfer(h,
		LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
		0xCF, 1, 0, (unsigned char *)cfg, sizeof(*cfg), REQ_TIMEOUT_MS);
	if (rc < 0) fprintf(stderr, "get_config: %s\n", libusb_error_name(rc));
	return rc < 0 ? rc : 0;
}

//
// Post a read-request descriptor on 0x01 ASYNCHRONOUSLY. A synchronous transfer
// cannot be issued from inside the async event-handling context (libusb returns
// BUSY), so the I/Q ring callbacks use this fire-and-forget async form. The
// 20-byte payload is held in a small pool of buffers cycled per request.
//

#define REQ_POOL 16
static struct libusb_transfer *g_reqx[REQ_POOL];
static struct ft60x_ctrlreq g_reqbuf[REQ_POOL];
static int g_reqnext = 0;

static void LIBUSB_CALL req_cb(struct libusb_transfer *xfer)
{
	if (xfer->status != LIBUSB_TRANSFER_COMPLETED &&
	    xfer->status != LIBUSB_TRANSFER_CANCELLED)
		g_errors++;
}

static int ft_cmd_read_async(libusb_device_handle *h, uint8_t pipe, uint32_t len)
{
	int slot = g_reqnext;
	struct libusb_transfer *x = g_reqx[slot];
	struct ft60x_ctrlreq *r = &g_reqbuf[slot];
	g_reqnext = (g_reqnext + 1) % REQ_POOL;

	memset(r, 0, sizeof(*r));
	r->idx = ++g_idx;
	r->pipe = pipe;
	r->cmd = FT_CMD_READ;
	r->len = len;

	libusb_fill_bulk_transfer(x, h, EP_REQ_OUT, (unsigned char *)r,
		sizeof(*r), req_cb, NULL, REQ_TIMEOUT_MS);
	return libusb_submit_transfer(x);
}

//
// Post a read-request descriptor on 0x01 (synchronous; setup-time only, never
// from inside the async event loop).
//

static int ft_cmd_read(libusb_device_handle *h, uint8_t pipe, uint32_t len)
{
	struct ft60x_ctrlreq req;
	int sent = 0, rc;

	memset(&req, 0, sizeof(req));
	req.idx = ++g_idx;
	req.pipe = pipe;
	req.cmd = FT_CMD_READ;
	req.len = len;

	rc = libusb_bulk_transfer(h, EP_REQ_OUT, (unsigned char *)&req,
		sizeof(req), &sent, REQ_TIMEOUT_MS);
	if (rc != 0 && g_errors < 5)
		fprintf(stderr, "ft_cmd_read(pipe=%02x): %s\n", pipe, libusb_error_name(rc));
	return rc;
}

//
// I/Q async ring: each read resubmitted on completion, and a fresh 0x01 request
// posted right after (re)submission so a request is always paired with a
// pending read.
//

static void LIBUSB_CALL iq_cb(struct libusb_transfer *xfer)
{
	if (xfer->status == LIBUSB_TRANSFER_COMPLETED) {
		g_bytes += xfer->actual_length;
		if (g_dump && xfer->actual_length > 0)
			fwrite(xfer->buffer, 1, xfer->actual_length, g_dump);
	} else if (xfer->status != LIBUSB_TRANSFER_CANCELLED) {
		g_errors++;
		if (g_errors <= 3)
			fprintf(stderr, "\niq xfer status=%d len=%d\n",
				xfer->status, xfer->actual_length);
	}

	if (!g_stop) {
		if (libusb_submit_transfer(xfer) == 0)
			ft_cmd_read_async(g_h, EP_IQ_IN, IQ_REQ_LEN);	// async: safe in event ctx
		else
			g_errors++;
	}
}

//
// CI-V activation done concurrently: submit an async 0x82 ack read, post the
// 0x82 request, send the command, pump events until the ack arrives.
//

struct civ_ctx { int done; uint8_t buf[64]; int len; };

static void LIBUSB_CALL civ_cb(struct libusb_transfer *xfer)
{
	struct civ_ctx *c = xfer->user_data;
	c->len = (xfer->status == LIBUSB_TRANSFER_COMPLETED) ? xfer->actual_length : 0;
	c->done = 1;
}

static int civ_exchange(libusb_device_handle *h, libusb_context *ctx,
		const uint8_t *payload, int plen, int show)
{
	uint8_t cmd[32];
	int n = 0, sent = 0, rc;
	struct civ_ctx c = { 0, {0}, 0 };
	struct libusb_transfer *rx = libusb_alloc_transfer(0);

	if (!rx) return -1;

	// Arm the ack read first (async, pending).
	libusb_fill_bulk_transfer(rx, h, EP_CIV_IN, c.buf, sizeof(c.buf),
		civ_cb, &c, 1500);
	if (libusb_submit_transfer(rx) != 0) { libusb_free_transfer(rx); return -1; }

	// Post the request for the ack while the read is pending.
	ft_cmd_read(h, EP_CIV_IN, CIV_REQ_LEN);

	// Build and send the command.
	cmd[n++] = 0xfe; cmd[n++] = 0xfe;
	cmd[n++] = CIV_RIG_ADDR; cmd[n++] = CIV_PC_ADDR;
	memcpy(&cmd[n], payload, plen); n += plen;
	cmd[n++] = 0xfd;
	while (n % 4) cmd[n++] = 0xff;
	rc = libusb_bulk_transfer(h, EP_CIV_OUT, cmd, n, &sent, REQ_TIMEOUT_MS);
	if (rc != 0) fprintf(stderr, "civ tx: %s\n", libusb_error_name(rc));

	// Pump events until the ack read completes or times out.
	double t0 = now_s();
	while (!c.done && now_s() - t0 < 2.0) {
		struct timeval tv = { 0, 50000 };
		libusb_handle_events_timeout(ctx, &tv);
	}
	if (!c.done) libusb_cancel_transfer(rx);
	while (!c.done) {
		struct timeval tv = { 0, 50000 };
		libusb_handle_events_timeout(ctx, &tv);
	}

	if (show) {
		fprintf(stderr, "civ ack (%d):", c.len);
		for (int i = 0; i < c.len; i++) fprintf(stderr, " %02x", c.buf[i]);
		fprintf(stderr, "\n");
	}
	libusb_free_transfer(rx);
	return 0;
}

static int iq_start(libusb_device_handle *h, libusb_context *ctx, int sub)
{
	uint8_t c[3] = { 0x1a, 0x0b, (uint8_t)(sub ? 0x02 : 0x01) };
	return civ_exchange(h, ctx, c, sizeof(c), 1);
}

static int iq_stop(libusb_device_handle *h, libusb_context *ctx)
{
	uint8_t c[3] = { 0x1a, 0x0b, 0x00 };
	return civ_exchange(h, ctx, c, sizeof(c), 0);
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-s] [-d FILE] [-n SECONDS]\n"
		"  -s  SUB band   -d FILE dump  -n SECS auto-stop\n", p);
}

int main(int argc, char **argv)
{
	int sub = 0, run_secs = 0, opt;
	const char *dump_path = NULL;

	while ((opt = getopt(argc, argv, "sd:n:h")) != -1) {
		switch (opt) {
		case 's': sub = 1; break;
		case 'd': dump_path = optarg; break;
		case 'n': run_secs = atoi(optarg); break;
		default: usage(argv[0]); return 2;
		}
	}
	if (dump_path) {
		g_dump = (strcmp(dump_path, "-") == 0) ? stdout : fopen(dump_path, "wb");
		if (!g_dump) { perror("fopen"); return 1; }
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	libusb_context *ctx = NULL;
	struct libusb_transfer *xfers[XFER_COUNT] = { 0 };
	uint8_t *bufs[XFER_COUNT] = { 0 };
	struct ft60x_config cfg;
	int rc, ret = 1;

	if ((rc = libusb_init(&ctx)) != 0) {
		fprintf(stderr, "libusb_init: %s\n", libusb_error_name(rc));
		goto out_final;
	}
	g_h = libusb_open_device_with_vid_pid(ctx, IC7760_VID, IC7760_PID);
	if (!g_h) { fprintf(stderr, "device not found\n"); goto out_ctx; }

	libusb_set_auto_detach_kernel_driver(g_h, 1);
	if ((rc = libusb_claim_interface(g_h, IFACE_MGMT)) != 0) {
		fprintf(stderr, "claim mgmt: %s\n", libusb_error_name(rc)); goto out_close;
	}
	if ((rc = libusb_claim_interface(g_h, IFACE_IQ)) != 0) {
		fprintf(stderr, "claim iq: %s\n", libusb_error_name(rc));
		libusb_release_interface(g_h, IFACE_MGMT); goto out_close;
	}

	memset(&cfg, 0, sizeof(cfg));
	if (ft_get_config(g_h, &cfg) != 0) { fprintf(stderr, "config read failed\n"); goto out_release; }

	iq_stop(g_h, ctx);
	if (iq_start(g_h, ctx, sub) != 0) { fprintf(stderr, "iq_start failed\n"); goto out_release; }
	fprintf(stderr, "I/Q started on %s band%s\n",
		sub ? "SUB" : "MAIN", g_dump ? " (dumping)" : " (counting)");

	// Allocate the async 0x01 request pool (used from I/Q callbacks).
	for (int i = 0; i < REQ_POOL; i++) {
		g_reqx[i] = libusb_alloc_transfer(0);
		if (!g_reqx[i]) { fprintf(stderr, "alloc req\n"); goto out_stop; }
	}

	// Prime the async I/Q ring: submit reads, pairing each with a 0x01 request.
	for (int i = 0; i < XFER_COUNT; i++) {
		bufs[i] = malloc(XFER_SIZE);
		xfers[i] = libusb_alloc_transfer(0);
		if (!bufs[i] || !xfers[i]) { fprintf(stderr, "alloc\n"); goto out_stop; }
		libusb_fill_bulk_transfer(xfers[i], g_h, EP_IQ_IN,
			bufs[i], XFER_SIZE, iq_cb, NULL, 0);
		if ((rc = libusb_submit_transfer(xfers[i])) != 0) {
			fprintf(stderr, "submit %d: %s\n", i, libusb_error_name(rc)); goto out_stop;
		}
		ft_cmd_read_async(g_h, EP_IQ_IN, IQ_REQ_LEN);	// async request paired with pending read
	}

	double t0 = now_s(), tmark = t0;
	uint64_t bmark = 0;
	while (!g_stop) {
		struct timeval tv = { 0, 100000 };
		libusb_handle_events_timeout(ctx, &tv);
		double t = now_s();
		if (!g_dump && t - tmark >= 1.0) {
			double mbps = (double)(g_bytes - bmark) / (t - tmark) / 1e6;
			fprintf(stderr,
				"\r%.1fs  %.2f MB/s  %.3f MS/s  total %.1f MB  err %llu   ",
				t - t0, mbps, mbps / IQ_BYTES_PER_SAMPLE,
				(double)g_bytes / 1e6, (unsigned long long)g_errors);
			fflush(stderr);
			tmark = t; bmark = g_bytes;
		}
		if (run_secs > 0 && (t - t0) >= run_secs) g_stop = 1;
	}
	fprintf(stderr, "\n");
	ret = 0;

out_stop:
	g_stop = 1;
	for (int i = 0; i < XFER_COUNT; i++)
		if (xfers[i]) libusb_cancel_transfer(xfers[i]);
	for (int d = 0; d < 10; d++) {
		struct timeval tv = { 0, 50000 };
		libusb_handle_events_timeout(ctx, &tv);
	}
	iq_stop(g_h, ctx);
	for (int i = 0; i < XFER_COUNT; i++) {
		if (xfers[i]) libusb_free_transfer(xfers[i]);
		free(bufs[i]);
	}
	for (int i = 0; i < REQ_POOL; i++)
		if (g_reqx[i]) libusb_free_transfer(g_reqx[i]);
out_release:
	libusb_release_interface(g_h, IFACE_IQ);
	libusb_release_interface(g_h, IFACE_MGMT);
out_close:
	libusb_close(g_h);
out_ctx:
	libusb_exit(ctx);
out_final:
	if (g_dump && g_dump != stdout) fclose(g_dump);
	return ret;
}
