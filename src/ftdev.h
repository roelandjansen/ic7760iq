// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// ftdev.h  --  IC-7760 FT60x bridge: open, session config, async I/Q engine.
//
// Encapsulates the FT60x SuperSpeed-FIFO transport for the IC-7760 I/Q bridge
// (0c26:004b): device open/claim, the 0xCF config read (session init), the
// ft60x_ctrlreq request channel on 0x01, and an async bulk-read ring on 0x84
// that feeds a caller-supplied SPSC ring. A dedicated event thread drives
// libusb; I/Q completion callbacks post the matching 0x01 request and push
// payload into the ring.
//
// Threading: ftdev_start() spawns the USB event thread. The producer side is
// entirely inside this module; the consumer reads from the ring passed in.

#ifndef IC7760_FTDEV_H
#define IC7760_FTDEV_H

#include <stdint.h>
#include <libusb-1.0/libusb.h>
#include "ring.h"

#define IC7760_VID		0x0c26
#define IC7760_PID		0x004b

//
// Endpoints / pipes
//

#define EP_REQ_OUT		0x01	// ft60x_ctrlreq descriptors
#define EP_CIV_OUT		0x02
#define EP_CIV_IN		0x82
#define EP_IQ_IN		0x84

#define IFACE_MGMT		0
#define IFACE_IQ		1

//
// I/Q stream constants
//

#ifndef IQ_RATE_SPS
#define IQ_RATE_SPS		1920000		// complex samples/sec (fixed)
#endif
#ifndef IQ_BYTES_PER_SAMPLE
#define IQ_BYTES_PER_SAMPLE	4		// int16 I + int16 Q
#endif

//
// ft60x request descriptor (20 bytes, packed LE). cmd=1 = read.
//

struct ft60x_ctrlreq {
	uint32_t idx;
	uint8_t  pipe, cmd, unk1, unk2;
	uint32_t len, unk4, unk5;
} __attribute__((packed));

//
// ft60x chip config (read via vendor 0xCF, DIR_IN, wValue=1).
//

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

//
// Device handle (opaque to callers except via the API below).
//

struct ftdev;

//
// Lifecycle
//

//
// Open the bridge, claim both interfaces, read config (session init).
// Returns a handle or NULL. On NULL, *err (if non-NULL) holds a libusb error.
//

struct ftdev *ftdev_open(int *err);

//
// Read the chip config into *cfg (re-read at any time). 0 on success.
//

int ftdev_get_config(struct ftdev *d, struct ft60x_config *cfg);

//
// Start the async I/Q engine: spawns the USB event thread, primes the read
// ring, and begins pushing I/Q payload into `out`. `xfer_count` transfers of
// `xfer_size` bytes each (xfer_size should be a multiple of 512; 65536 default).
// Returns 0 on success.
//

int ftdev_start(struct ftdev *d, struct ring *out, int xfer_count, int xfer_size);

//
// Stop the engine: cancel transfers, join the event thread. Safe to call once.
//

void ftdev_stop(struct ftdev *d);

//
// Close and free. Implies ftdev_stop() if still running.
//

void ftdev_close(struct ftdev *d);

//
// Stats / health
//

uint64_t ftdev_bytes(const struct ftdev *d);	// total I/Q bytes pushed
uint64_t ftdev_errors(const struct ftdev *d);	// transfer/resubmit errors
int      ftdev_device_gone(const struct ftdev *d);	// nonzero if USB device vanished

//
// Raw CI-V over the bridge (concurrent request/read, thread-safe wrt the engine
// only when called from the same thread that owns the event loop is NOT
// required: these synchronise internally). `resp`/`resp_len` may be NULL.
// Returns 0 on a completed exchange.
//

int ftdev_civ(struct ftdev *d, const uint8_t *payload, int plen,
	uint8_t *resp, int *resp_len);

#endif // IC7760_FTDEV_H
