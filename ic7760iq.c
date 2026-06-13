// ic7760iq.c  --  IC-7760 I/Q activation + drain POC (M0)
//
// Opens the IC-7760 SuperSpeed-FIFO bridge (0c26:004b), claims interface 1,
// starts the I/Q stream with a CI-V "1A 0B 01" (MAIN) or "1A 0B 02" (SUB),
// drains bulk endpoint 0x84, and either counts throughput or dumps raw
// interleaved int16 I/Q to a file. SIGINT stops the stream cleanly with
// "1A 0B 00" and releases the device, so the rig is re-usable without a
// power cycle.
//
// Build:  cc -O2 -Wall -o ic7760iq ic7760iq.c -lusb-1.0
//
// Stream format on 0x84: 1.92 Msps, 16-bit signed, interleaved I I Q Q,
// little-endian, 4 bytes per complex sample, expected 7.68 MB/s.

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

#define IFACE_IQ		1	// interface carrying 0x02/0x82/0x84
#define EP_CIV_OUT		0x02	// CI-V command  (PC -> rig)
#define EP_CIV_IN		0x82	// CI-V ack      (rig -> PC)
#define EP_IQ_IN		0x84	// I/Q data      (rig -> PC)

#define CIV_RIG_ADDR		0xb2
#define CIV_PC_ADDR		0xe0

#define IQ_RATE_SPS		1920000	// complex samples/sec, fixed
#define IQ_BYTES_PER_SAMPLE	4	// I16 + Q16

//
// Async drain ring sizing
//

#define XFER_COUNT		8	// transfers kept in flight
#define XFER_SIZE		(128 * 1024)	// must be multiple of 512
#define CIV_TIMEOUT_MS		1000
#define IQ_TIMEOUT_MS		2000

//
// Globals (POC scope)
//

static volatile sig_atomic_t g_stop = 0;

static uint64_t g_bytes = 0;		// total payload bytes drained
static uint64_t g_xfer_errors = 0;
static FILE *g_dump = NULL;		// NULL => count-only mode

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

//
// CI-V: build a frame, pad with FF to a multiple of 4 bytes, send on 0x02,
// then drain one ack from 0x82. Returns 0 on a transferred command.
//

static int civ_send(libusb_device_handle *h, const uint8_t *payload, int plen)
{
	uint8_t buf[32];
	int n = 0;
	int sent = 0, rc;

	buf[n++] = 0xfe;
	buf[n++] = 0xfe;
	buf[n++] = CIV_RIG_ADDR;
	buf[n++] = CIV_PC_ADDR;
	memcpy(&buf[n], payload, plen);
	n += plen;
	buf[n++] = 0xfd;
	while (n % 4)			// pad to 4-byte multiple
		buf[n++] = 0xff;

	rc = libusb_bulk_transfer(h, EP_CIV_OUT, buf, n, &sent, CIV_TIMEOUT_MS);
	if (rc != 0) {
		fprintf(stderr, "civ_send: bulk OUT failed: %s\n",
			libusb_error_name(rc));
		return rc;
	}

	// Drain the ack so 0x82 does not back up. Content ignored for RX POC.
	uint8_t ack[64];
	int got = 0;
	libusb_bulk_transfer(h, EP_CIV_IN, ack, sizeof(ack), &got, CIV_TIMEOUT_MS);

	return 0;
}

static int iq_start(libusb_device_handle *h, int sub)
{
	uint8_t cmd[3] = { 0x1a, 0x0b, (uint8_t)(sub ? 0x02 : 0x01) };
	return civ_send(h, cmd, sizeof(cmd));
}

static int iq_stop(libusb_device_handle *h)
{
	uint8_t cmd[3] = { 0x1a, 0x0b, 0x00 };
	return civ_send(h, cmd, sizeof(cmd));
}

//
// Async I/Q drain
//

static void LIBUSB_CALL iq_cb(struct libusb_transfer *xfer)
{
	if (xfer->status == LIBUSB_TRANSFER_COMPLETED) {
		g_bytes += xfer->actual_length;
		if (g_dump && xfer->actual_length > 0) {
			fwrite(xfer->buffer, 1, xfer->actual_length, g_dump);
		}
	} else if (xfer->status != LIBUSB_TRANSFER_CANCELLED) {
		g_xfer_errors++;
	}

	if (!g_stop) {
		int rc = libusb_submit_transfer(xfer);
		if (rc != 0)
			g_xfer_errors++;
	}
}

//
// Rate reporter
//

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-s] [-d FILE] [-n SECONDS]\n"
		"  -s         use SUB band (default MAIN)\n"
		"  -d FILE    dump raw int16 I/Q to FILE ('-' = stdout)\n"
		"  -n SECS    auto-stop after SECS (0 = until SIGINT)\n"
		"  (no -d)    count-only: print throughput once per second\n",
		p);
}

int main(int argc, char **argv)
{
	int sub = 0;
	int run_secs = 0;
	const char *dump_path = NULL;
	int opt;

	while ((opt = getopt(argc, argv, "sd:n:h")) != -1) {
		switch (opt) {
		case 's': sub = 1; break;
		case 'd': dump_path = optarg; break;
		case 'n': run_secs = atoi(optarg); break;
		case 'h': default: usage(argv[0]); return 2;
		}
	}

	if (dump_path) {
		if (strcmp(dump_path, "-") == 0)
			g_dump = stdout;
		else if (!(g_dump = fopen(dump_path, "wb"))) {
			perror("fopen");
			return 1;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	libusb_context *ctx = NULL;
	libusb_device_handle *h = NULL;
	struct libusb_transfer *xfers[XFER_COUNT] = { 0 };
	uint8_t *bufs[XFER_COUNT] = { 0 };
	int rc, ret = 1;

	if ((rc = libusb_init(&ctx)) != 0) {
		fprintf(stderr, "libusb_init: %s\n", libusb_error_name(rc));
		goto out_final;
	}

	h = libusb_open_device_with_vid_pid(ctx, IC7760_VID, IC7760_PID);
	if (!h) {
		fprintf(stderr, "device %04x:%04x not found (powered on, "
			"I/Q cable connected?)\n", IC7760_VID, IC7760_PID);
		goto out_ctx;
	}

	libusb_set_auto_detach_kernel_driver(h, 1);	// no-op here, kept for safety

	if ((rc = libusb_claim_interface(h, IFACE_IQ)) != 0) {
		fprintf(stderr, "claim interface %d: %s\n",
			IFACE_IQ, libusb_error_name(rc));
		goto out_close;
	}

	// Known state, then start.
	iq_stop(h);
	if ((rc = iq_start(h, sub)) != 0) {
		fprintf(stderr, "iq_start failed\n");
		goto out_release;
	}
	fprintf(stderr, "I/Q started on %s band%s\n",
		sub ? "SUB" : "MAIN",
		g_dump ? " (dumping)" : " (counting)");

	// Prime the async ring.
	for (int i = 0; i < XFER_COUNT; i++) {
		bufs[i] = malloc(XFER_SIZE);
		xfers[i] = libusb_alloc_transfer(0);
		if (!bufs[i] || !xfers[i]) {
			fprintf(stderr, "alloc failed\n");
			goto out_stop;
		}
		libusb_fill_bulk_transfer(xfers[i], h, EP_IQ_IN,
			bufs[i], XFER_SIZE, iq_cb, NULL, IQ_TIMEOUT_MS);
		if ((rc = libusb_submit_transfer(xfers[i])) != 0) {
			fprintf(stderr, "submit %d: %s\n", i,
				libusb_error_name(rc));
			goto out_stop;
		}
	}

	// Event loop.
	double t0 = now_s(), tmark = t0;
	uint64_t bmark = 0;
	while (!g_stop) {
		struct timeval tv = { 0, 100000 };	// 100 ms
		libusb_handle_events_timeout(ctx, &tv);

		double t = now_s();
		if (!g_dump && t - tmark >= 1.0) {
			uint64_t b = g_bytes;
			double mbps = (double)(b - bmark) / (t - tmark) / 1e6;
			double msps = mbps / IQ_BYTES_PER_SAMPLE;
			fprintf(stderr,
				"\r%.1fs  %.2f MB/s  %.3f MS/s  total %.1f MB  err %llu   ",
				t - t0, mbps, msps, (double)b / 1e6,
				(unsigned long long)g_xfer_errors);
			fflush(stderr);
			tmark = t;
			bmark = b;
		}

		if (run_secs > 0 && (t - t0) >= run_secs)
			g_stop = 1;
	}
	fprintf(stderr, "\n");
	ret = 0;

out_stop:
	g_stop = 1;
	// Cancel in-flight transfers and let callbacks settle.
	for (int i = 0; i < XFER_COUNT; i++)
		if (xfers[i])
			libusb_cancel_transfer(xfers[i]);
	for (int drain = 0; drain < 10; drain++) {
		struct timeval tv = { 0, 50000 };
		libusb_handle_events_timeout(ctx, &tv);
	}
	iq_stop(h);
	for (int i = 0; i < XFER_COUNT; i++) {
		if (xfers[i]) libusb_free_transfer(xfers[i]);
		free(bufs[i]);
	}

out_release:
	libusb_release_interface(h, IFACE_IQ);
out_close:
	libusb_close(h);
out_ctx:
	libusb_exit(ctx);
out_final:
	if (g_dump && g_dump != stdout)
		fclose(g_dump);
	return ret;
}
