// ic7760iq.c  --  IC-7760 I/Q via FT60x scheduled-mode read engine (M0)
//
// The bridge (0c26:004b) is an FT60x (FT600-class, 600 FIFO mode, 4 channels)
// running the D3XX session protocol. Chip config read via vendor request 0xCF
// reports OptionalFeatureSupport = 0x0000, i.e. ALL pipes are in scheduled
// mode: the host posts a read-request descriptor (cmd=1) on the interface-0
// OUT pipe 0x01, then bulk-reads the data pipe. No 0x81 interrupt/notification
// path is needed. Protocol and struct layouts from the lambdaconcept ft60x
// reference driver, confirmed against a usbmon capture of D3XX + HDSDR.
//
// Open / session init:
//   get_config (0xCF DIR_IN wValue=1)   -- also initialises the session
// Read request descriptor on 0x01 (ft60x_ctrlreq, 20 bytes packed LE):
//   u32 idx ; u8 pipe ; u8 cmd ; u8 unk1 ; u8 unk2 ; u32 len ; u32 unk4 ; u32 unk5
//   idx increments per request; cmd=1 = read; len = bytes wanted.
// CI-V activation:
//   request 0x82 (len 0x40) ; send 1A 0B 01 on 0x02 ; request 0x82 ; read ack.
// I/Q loop:
//   request 0x84 (len 0x10000) ; bulk-read 0x84 ; repeat.
//
// Build:  cc -O2 -Wall -o ic7760iq ic7760iq.c -lusb-1.0
//
// I/Q on 0x84: 1.92 Msps, int16 interleaved I I Q Q LE, 4 B/sample, 7.68 MB/s.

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

#define EP_REQ_OUT		0x01	// ft60x_ctrlreq descriptors
#define EP_CIV_OUT		0x02
#define EP_CIV_IN		0x82
#define EP_IQ_IN		0x84

#define CIV_RIG_ADDR		0xb2
#define CIV_PC_ADDR		0xe0

#define IQ_BYTES_PER_SAMPLE	4
#define IQ_REQ_LEN		0x00010000	// 512 max-packet * 128 = 64 KB
#define CIV_REQ_LEN		0x00000040

#define FT_CMD_READ		1

#define REQ_TIMEOUT_MS		1000
#define IQ_TIMEOUT_MS		2000

//
// FT60x config struct (packed), from the reference driver. Read via 0xCF.
//

struct ft60x_config {
	uint16_t VendorID;
	uint16_t ProductID;
	uint8_t  StringDescriptors[128];
	uint8_t  Reserved;
	uint8_t  PowerAttributes;
	uint16_t PowerConsumption;
	uint8_t  Reserved2;
	uint8_t  FIFOClock;
	uint8_t  FIFOMode;
	uint8_t  ChannelConfig;
	uint16_t OptionalFeatureSupport;
	uint8_t  BatteryChargingGPIOConfig;
	uint8_t  FlashEEPROMDetection;
	uint32_t MSIO_Control;
	uint32_t GPIO_Control;
} __attribute__((packed));

//
// FT60x read-request descriptor (packed), from the reference driver.
//

struct ft60x_ctrlreq {
	uint32_t idx;
	uint8_t  pipe;
	uint8_t  cmd;
	uint8_t  unk1;
	uint8_t  unk2;
	uint32_t len;
	uint32_t unk4;
	uint32_t unk5;
} __attribute__((packed));

//
// Globals (POC scope)
//

static volatile sig_atomic_t g_stop = 0;
static uint32_t g_idx = 0;
static uint64_t g_bytes = 0;
static uint64_t g_errors = 0;
static FILE *g_dump = NULL;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

//
// Read the chip config (also initialises the session).
//

static int ft_get_config(libusb_device_handle *h, struct ft60x_config *cfg)
{
	int rc = libusb_control_transfer(h,
		LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
		0xCF, 1, 0, (unsigned char *)cfg, sizeof(*cfg), REQ_TIMEOUT_MS);
	if (rc < 0) {
		fprintf(stderr, "ft_get_config: %s\n", libusb_error_name(rc));
		return rc;
	}
	return 0;
}

//
// Post a read-request descriptor for `pipe` of `len` bytes on 0x01.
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
	if (rc != 0)
		fprintf(stderr, "ft_cmd_read(pipe=%02x len=%u): %s\n",
			pipe, len, libusb_error_name(rc));
	return rc;
}

//
// CI-V: request ack pipe, send command, read ack.
//

static int civ_send(libusb_device_handle *h, const uint8_t *payload, int plen, int show)
{
	uint8_t buf[32];
	int n = 0, sent = 0, rc;

	buf[n++] = 0xfe; buf[n++] = 0xfe;
	buf[n++] = CIV_RIG_ADDR; buf[n++] = CIV_PC_ADDR;
	memcpy(&buf[n], payload, plen); n += plen;
	buf[n++] = 0xfd;
	while (n % 4) buf[n++] = 0xff;

	rc = libusb_bulk_transfer(h, EP_CIV_OUT, buf, n, &sent, REQ_TIMEOUT_MS);
	if (rc != 0) {
		fprintf(stderr, "civ_send: %s\n", libusb_error_name(rc));
		return rc;
	}

	ft_cmd_read(h, EP_CIV_IN, CIV_REQ_LEN);
	uint8_t ack[64];
	int got = 0;
	libusb_bulk_transfer(h, EP_CIV_IN, ack, sizeof(ack), &got, REQ_TIMEOUT_MS);
	if (show) {
		fprintf(stderr, "civ ack (%d):", got);
		for (int i = 0; i < got; i++) fprintf(stderr, " %02x", ack[i]);
		fprintf(stderr, "\n");
	}
	return 0;
}

static int iq_start(libusb_device_handle *h, int sub)
{
	uint8_t c[3] = { 0x1a, 0x0b, (uint8_t)(sub ? 0x02 : 0x01) };
	return civ_send(h, c, sizeof(c), 1);
}

static int iq_stop(libusb_device_handle *h)
{
	uint8_t c[3] = { 0x1a, 0x0b, 0x00 };
	return civ_send(h, c, sizeof(c), 0);
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-s] [-d FILE] [-n SECONDS]\n"
		"  -s         SUB band (default MAIN)\n"
		"  -d FILE    dump raw int16 I/Q ('-' = stdout)\n"
		"  -n SECS    auto-stop after SECS (0 = until SIGINT)\n", p);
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
	libusb_device_handle *h = NULL;
	struct ft60x_config cfg;
	int rc, ret = 1;

	if ((rc = libusb_init(&ctx)) != 0) {
		fprintf(stderr, "libusb_init: %s\n", libusb_error_name(rc));
		goto out_final;
	}

	h = libusb_open_device_with_vid_pid(ctx, IC7760_VID, IC7760_PID);
	if (!h) {
		fprintf(stderr, "device %04x:%04x not found\n", IC7760_VID, IC7760_PID);
		goto out_ctx;
	}

	libusb_set_auto_detach_kernel_driver(h, 1);

	if ((rc = libusb_claim_interface(h, IFACE_MGMT)) != 0) {
		fprintf(stderr, "claim mgmt iface: %s\n", libusb_error_name(rc));
		goto out_close;
	}
	if ((rc = libusb_claim_interface(h, IFACE_IQ)) != 0) {
		fprintf(stderr, "claim iq iface: %s\n", libusb_error_name(rc));
		libusb_release_interface(h, IFACE_MGMT);
		goto out_close;
	}

	// Session init: read the chip config (the one control transfer we know works).
	memset(&cfg, 0, sizeof(cfg));
	if (ft_get_config(h, &cfg) != 0) {
		fprintf(stderr, "config read failed\n");
		goto out_release;
	}
	if (cfg.OptionalFeatureSupport != 0x0000)
		fprintf(stderr, "warning: OptionalFeatureSupport=0x%04x "
			"(notif mode pipes present; this build assumes scheduled)\n",
			cfg.OptionalFeatureSupport);

	iq_stop(h);
	if (iq_start(h, sub) != 0) {
		fprintf(stderr, "iq_start failed\n");
		goto out_release;
	}
	fprintf(stderr, "I/Q started on %s band%s\n",
		sub ? "SUB" : "MAIN", g_dump ? " (dumping)" : " (counting)");

	uint8_t *buf = malloc(IQ_REQ_LEN);
	if (!buf) { fprintf(stderr, "malloc\n"); goto out_stop; }

	double t0 = now_s(), tmark = t0;
	uint64_t bmark = 0;

	while (!g_stop) {
		if (ft_cmd_read(h, EP_IQ_IN, IQ_REQ_LEN) != 0) { g_errors++; continue; }

		int got = 0;
		rc = libusb_bulk_transfer(h, EP_IQ_IN, buf, IQ_REQ_LEN, &got, IQ_TIMEOUT_MS);
		if (rc == 0 && got > 0) {
			g_bytes += got;
			if (g_dump) fwrite(buf, 1, got, g_dump);
		} else {
			g_errors++;
			if (g_errors <= 3)
				fprintf(stderr, "\niq read rc=%d (%s) got=%d\n",
					rc, libusb_error_name(rc), got);
		}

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
		if (run_secs > 0 && (t - t0) >= run_secs) break;
	}
	fprintf(stderr, "\n");
	free(buf);
	ret = 0;

out_stop:
	iq_stop(h);
out_release:
	libusb_release_interface(h, IFACE_IQ);
	libusb_release_interface(h, IFACE_MGMT);
out_close:
	libusb_close(h);
out_ctx:
	libusb_exit(ctx);
out_final:
	if (g_dump && g_dump != stdout) fclose(g_dump);
	return ret;
}
