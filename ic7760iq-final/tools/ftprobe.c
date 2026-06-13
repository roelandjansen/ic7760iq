// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// ftprobe.c  --  replay the captured EP0 preamble, then test the 0x01 write.
//
// From the usbmon capture, before the first successful 0x01 descriptor write,
// D3XX issued this EP0 vendor sequence (bRequest 0x03, wValue 0x0001,
// wIndex encodes the endpoint: 0x8000=ctrl, 0x8400=pipe 0x84):
//   C0 03 wIndex=8000 len=4   (read)
//   40 03 wIndex=8000 len=4   data 00 14 23 01   (write)
//   C0 03 wIndex=8400 len=4   (read)
//   80 06 ... (get config descriptor)
//   C0 03 wIndex=8400 len=4   (read)
// This probe replays that, then attempts a ctrlreq write on 0x01 to see whether
// the preamble is what arms the management OUT endpoint.
//
// Build:  cc -O2 -Wall -o ftprobe ftprobe.c -lusb-1.0

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <libusb-1.0/libusb.h>

#define VID 0x0c26
#define PID 0x004b

struct ft60x_ctrlreq {
	uint32_t idx;
	uint8_t  pipe, cmd, unk1, unk2;
	uint32_t len, unk4, unk5;
} __attribute__((packed));

static int vctl_in(libusb_device_handle *h, uint16_t widx, const char *l)
{
	uint8_t b[8] = {0};
	int rc = libusb_control_transfer(h,
		LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
		0x03, 0x0001, widx, b, 4, 1000);
	printf("  vIN  0x03 wIndex=%04x: rc=%d", widx, rc);
	if (rc > 0) { printf(" data="); for (int i=0;i<rc;i++) printf("%02x", b[i]); }
	printf("  (%s)\n", l);
	return rc;
}

static int vctl_out(libusb_device_handle *h, uint16_t widx, const uint8_t *d, int n, const char *l)
{
	int rc = libusb_control_transfer(h,
		LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
		0x03, 0x0001, widx, (unsigned char *)d, n, 1000);
	printf("  vOUT 0x03 wIndex=%04x: rc=%d  (%s)\n", widx, rc, l);
	return rc;
}

static void try_write01(libusb_device_handle *h, uint8_t pipe, const char *label)
{
	struct ft60x_ctrlreq req;
	int sent = 0, rc;
	memset(&req, 0, sizeof(req));
	req.idx = 1; req.pipe = pipe; req.cmd = 1; req.len = 0x10000;
	rc = libusb_bulk_transfer(h, 0x01, (unsigned char *)&req, sizeof(req), &sent, 1000);
	printf("  >> write 0x01 (pipe %02x, %s): rc=%d (%s) sent=%d\n",
		pipe, label, rc, libusb_error_name(rc), sent);
}

int main(void)
{
	libusb_context *ctx = NULL;
	libusb_device_handle *h = NULL;
	uint8_t cfgwrite[4] = { 0x00, 0x14, 0x23, 0x01 };
	uint8_t descbuf[512];

	libusb_init(&ctx);
	h = libusb_open_device_with_vid_pid(ctx, VID, PID);
	if (!h) { fprintf(stderr, "not found\n"); return 1; }
	libusb_set_auto_detach_kernel_driver(h, 1);
	libusb_claim_interface(h, 0);
	libusb_claim_interface(h, 1);

	printf("baseline write (no preamble):\n");
	try_write01(h, 0x84, "cold");

	printf("replaying captured EP0 preamble:\n");
	vctl_in (h, 0x8000, "read ctrl status");
	vctl_out(h, 0x8000, cfgwrite, 4, "write 00142301");
	vctl_in (h, 0x8400, "read pipe84 status");
	// standard get config descriptor (wValue 0x0200), as in capture (80 06)
	libusb_get_descriptor(h, LIBUSB_DT_CONFIG, 0, descbuf, sizeof(descbuf));
	printf("  get config descriptor done\n");
	vctl_in (h, 0x8400, "read pipe84 status again");

	printf("write after preamble:\n");
	try_write01(h, 0x84, "after preamble");

	// Also try arming 0x82 (CI-V) the same way.
	vctl_in (h, 0x8200, "read pipe82 status");
	try_write01(h, 0x82, "after 8200 read");

	libusb_release_interface(h, 1);
	libusb_release_interface(h, 0);
	libusb_close(h);
	libusb_exit(ctx);
	return 0;
}
