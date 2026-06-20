# IC-7760 I/Q over Linux — Build Plan & Status

Date: 20260613
Rig: IC-7760, RF-deck `[USB]` (I/Q) port
Host: Linux (SLES), libusb, C only. No Python/Perl, no FTDI blob, no kernel module.

Status: **M0 + M2 + M3 complete — refactored library, async ring, soak-tested
(1.4 GB, zero drop, zero error). Ready for M4 (SoapySDR).**

---

## 1. What is built

Three C tools (libusb-1.0), plus this plan. All build with the supplied Makefile.

**`ic7760iq`** — the working driver POC. Opens the bridge, brings up the FT60x
session, activates I/Q via CI-V, and drains the I/Q stream with an async
transfer ring. Counts throughput, or dumps raw interleaved int16 I/Q.

```
./ic7760iq            # count: ~7.68 MB/s / 1.919 MS/s, err 0
./ic7760iq -s         # SUB band
./ic7760iq -n 5 -d cap.iq   # 5-second raw dump (int16 IIQQ LE)
./ic7760iq -d -       # stream raw I/Q to stdout
```

**`ftprobe`** — diagnostic. Reads the FT60x chip config (vendor request `0xCF`)
and prints `FIFOMode`, `ChannelConfig`, `OptionalFeatureSupport` (per-pipe
notification-vs-scheduled mode), the interface/endpoint layout, and tests an
`0x01` write in several states. Used to determine the rig is in scheduled mode.

**`iqread`** — diagnostic. Data-path-only: EP0 preamble then a blocking `0x84`
read, no `0x01`/CI-V. Used to prove the data path needs the concurrent request
channel (a blocking read alone yields nothing).

**`iqcheck`** — M2 sideband/sanity checker (libm only, no libusb). Reads a raw
int16 IIQQ dump, runs a radix-2 FFT, reports the peak offset (signed) and
positive/negative half-spectrum power. Optional search-window arg constrains the
peak search near an expected offset.

```
./iqcheck cap.iq                 # whole-span peak
./iqcheck cap.iq 65536 20        # restrict peak search to +/- 20 kHz of centre
```

---

## 2. Confirmed protocol (the hard-won part)

Device: `0c26:004b` "IC-7760 SuperSpeed-FIFO Bridge" — an FT60x (FT600-class)
SuperSpeed FIFO bridge, reprogrammed by ICOM into the Prolific/ICOM `0c26` VID
space. FTDI's `libftd3xx` ignores it (filters on FTDI's `0403` VID); irrelevant
to libusb, which opens by ID. Kernel binds nothing (`Driver=[none]`), so no
unbinding needed.

Two interfaces:
- **Interface 0** — bulk OUT `0x01` (FT60x request/"session list" descriptors),
  interrupt IN `0x81` (**unused** on this rig). Must be claimed.
- **Interface 1** — eight bulk endpoints (4 channels). Used: `0x02/0x82` CI-V,
  `0x84` I/Q. `0x03/0x05/0x83/0x85` idle. Must be claimed.

Chip config (read via vendor `0xCF`, DIR_IN, wValue=1 — this read also serves as
session init): `FIFOMode=0x01` (600 mode), `ChannelConfig=0x00` (4 channels),
`OptionalFeatureSupport=0x0000` → **all pipes scheduled mode** (no `0x81`
notification path needed).

I/Q format on `0x84`: 1.92 Msps, int16 signed, interleaved `I I Q Q`
little-endian, 4 B/complex sample. Steady rate 7.68 MB/s.

Request descriptor on `0x01` (`ft60x_ctrlreq`, 20 bytes packed LE):
```
u32 idx ;  u8 pipe ;  u8 cmd ;  u8 unk1 ;  u8 unk2 ;  u32 len ;  u32 unk4 ;  u32 unk5
```
`idx` increments per request; `cmd=1` = read; `len` = bytes wanted
(`0x10000`=64 KB for I/Q, `0x40`=64 B for a CI-V ack).

CI-V activation (over the bridge `0x02`, or out-of-band on the control port):
```
FE FE B2 E0 1A 0B 01 FD   I/Q ON, MAIN
FE FE B2 E0 1A 0B 02 FD   I/Q ON, SUB
FE FE B2 E0 1A 0B 00 FD   I/Q OFF
```
Frames padded with `FF` to a 4-byte multiple. Ack on `0x82`:
`FE FE E0 B2 FB FD ..` (OK) / `.. FA ..` (NG).

### The two non-obvious requirements (these cost the most time)

1. **Concurrency.** The `0x01` read-request must be posted **while a bulk read on
   the target pipe is already submitted and pending** — not sequentially. A
   request with no matching read outstanding NAKs and the `0x01` write times out.
   This is why every "request then read" / "read then request" single-threaded
   attempt failed. The fix is async: submit the `0x84` (or `0x82`) read, then
   post the `0x01` request while it is in flight. The Windows D3XX driver does
   exactly this; the usbmon capture shows the data read pending when the request
   is written.

2. **Async request posting.** The `0x01` request issued from inside an I/Q
   completion callback must itself be **asynchronous**. A synchronous
   `libusb_bulk_transfer` called from within `libusb_handle_events` returns
   `LIBUSB_ERROR_BUSY`. The driver keeps a small pool of async request transfers
   and submits them fire-and-forget from the callback.

### Things that turned out NOT to matter

- **Link speed.** The rig enumerates at High Speed (480M); D3XX/HDSDR also ran at
  480M in the capture and worked. 480M is sufficient for 7.68 MB/s. SuperSpeed is
  a throughput-margin nicety, not a functional requirement. (See §5.)
- **The `0x81` interrupt endpoint** — unused in scheduled mode.
- **The EP0 `0x03 / wIndex=0x8X00` vendor transfers** (`00142301` etc.) — D3XX
  housekeeping, not required to stream. Only the `0xCF` config read matters.
- **The per-pipe `00`/`03` and enumeration records on `0x01`** — D3XX session
  bookkeeping; not required for the scheduled-mode read flow used here.

---

## 3. Driver architecture (as built)

```
open 0c26:004b
claim interface 0 (mgmt) and interface 1 (data)
get_config via 0xCF                     # session init
CI-V: submit async 0x82 read → post 0x01 request(0x82,len=0x40)
      → send 1A 0B 01 on 0x02 → pump events → read FB ack
I/Q ring (XFER_COUNT=8 async reads on 0x84, each 64 KB):
  on submit/completion: post async 0x01 request(0x84, len=0x10000)
  count / dump payload
shutdown: cancel ring, send 1A 0B 00, release
```

Synchronous CI-V at setup; fully async I/Q via libusb event loop. The request
pool (`REQ_POOL=16`) decouples request posting from the event context.

---

## 4. Remaining milestones

**M2 — spectral / sideband check. ✓ DONE (20260613).**
Verified with a tune carrier at a known +10 kHz offset (I/Q centre 14.260,
carrier 14.270). `iqcheck` reported the peak at **+9990 Hz (POSITIVE side)** with
a positive/negative half-spectrum ratio of **~3.2e7 (~75 dB)**. Conclusions:
- The stream is real, correctly-formed complex I/Q.
- **Sideband sense is correct — no I/Q swap or conjugation needed.** The raw
  `I I Q Q` order the device sends is already conventional (a +offset carrier
  appears at +offset).
- Image rejection ~75 dB — the rig's I/Q balance is excellent; no software image
  correction required.
A no-carrier baseline capture showed only noise (ratio ~1.2), confirming no
spurious signal was biasing the result.

**M3 — robustness / long-run. ✓ DONE (20260613).**
Refactored the monolith into a small library + CLI:
- `src/ring.h` — lock-free SPSC byte ring (C11 atomics, acquire/release),
  power-of-two capacity, drop counting on overrun.
- `src/ftdev.[ch]` — FT60x transport: open/claim, `0xCF` config (session init),
  the `ft60x_ctrlreq` request channel, and an async `0x84` read ring driven by a
  dedicated USB event thread that pushes I/Q into the caller's ring. Robustness
  added: `NO_DEVICE` detection (clean exit on cable pull), `clear_halt` +
  resubmit on transfer error, atomic stats. CI-V is thread-safe: requests from
  other threads are queued and executed by the event thread, so there is never
  concurrent libusb submission on one handle (matters for M4 retune mid-stream).
- `src/civ.[ch]` — activation, BCD frequency encode/decode (cmd `25`), ack parse.
- `main.c` — drains the ring to counter/file/stdout with overrun + ring-fill
  instrumentation; clean activation and `1A 0B 00` teardown on every exit path.

Soak result: **188 s, 1445 MB, err 0, drop 0, ring 0%**, steady 1.915 MS/s,
clean SIGINT teardown. The lock-free consumer keeps up with the USB producer
indefinitely (ring never backs up). A bug found only on hardware — the async
request pool was allocated in `ftdev_start` but used by CI-V activation which
runs before start, causing a NULL-transfer segfault — is fixed by allocating the
pool in `ftdev_open`.

Pending (optional): a multi-hour soak to catch rare/long-period issues; a
genuine SuperSpeed link for margin (functionally fine at 480M).

**M4 — SoapySDR module.** Now mostly glue, since the transport is a library:
`ftdev_open` + `ftdev_start(ring)` in `activateStream`, `ring_read` in
`readStream`, `civ_set_freq` in `setFrequency`, `civ_iq_output`/`ftdev_stop` in
deactivate. `CS16`, native 1.92 Msps. Band/channel → `1A 0B 01/02`. Then
GQRX / SDR++ / CubicSDR work for free (the waterfall is the app's FFT of the
I/Q — no separate stream needed). Optional: gain/atten/preamp via
`14 02` / `11` / `16`.

---

## 5. Port / cable recommendation

The rig currently negotiates **High Speed (480M)**, which works but leaves no
engineered margin (7.68 MB/s payload on a ~480 Mbps half-duplex bus). For M3
soak testing and headroom, get it onto a genuine SuperSpeed link:

- **Cable.** Use a true **USB 3.0 type-B** cable (the taller connector with the
  extra SuperSpeed contact block) — ICOM's supplied cable, or any "USB 3.0 B"
  cable. A plain USB-2 B cable caps at 480M regardless of port. (The existing
  cable does negotiate SuperSpeed to the Windows/HDSDR side, so it is likely
  fine — the limiter has been the host port.)
- **Port.** On this host, **Bus 001 is a 480M-only controller** — every physical
  socket wired to it tops out at High Speed. The SuperSpeed controllers are
  **Bus 002 (5000M)** and **Bus 004 (10000M)**. Plug the rig directly into a
  motherboard SuperSpeed socket (blue tongue, or marked `SS` / `10`), **not**
  through an intermediate USB-2 hub (a hub in the path forces 480M on everything
  downstream).
- **Find a SuperSpeed socket empirically.** A USB3 stick that enumerates under
  Bus 002/004 at 5000M in `lsusb -t` marks a real SuperSpeed port — use that
  socket for the rig. The mass-storage device already on Bus 002 identifies one
  working SuperSpeed socket.
- **Verify.** After moving, `lsusb -t` should show the bridge at **5000M** under
  Bus 002 or Bus 004 (and `lsusb -v -d 0c26:004b` will then show
  `wMaxPacketSize 1024` with a SuperSpeed burst companion, vs 512 at High Speed).
- **If it still enumerates at 480M** in a confirmed SuperSpeed socket with a
  confirmed USB3 cable: the limit is the rig's USB3 PHY or a BIOS xHCI / USB
  legacy setting. Functionally fine for I/Q (480M suffices), so this is optional.
- **VM note.** USB3 passthrough to a VM frequently downgrades to 2.0; capture and
  test on the native host for a true SuperSpeed link.

---

## 6. Note: the rig's own spectrum-scope waveform (separate from I/Q)

Distinct from the I/Q-derived waterfall (which any SDR app computes from the
stream for free), the IC-7760's *internal* scope-waveform data — the pre-computed
bin array the rig renders on its own display — is, on ICOM rigs that expose it,
delivered over the **CI-V control path** (the `cdc_acm` control port, e.g.
`/dev/IC7760A`), not over this I/Q bridge. It uses the `27`-series CI-V scope
commands (`27 00` waveform output), enabled by a CI-V command and then read as a
continuous stream of CI-V data frames.

Not documented in the I/Q reference guide (it is not part of the I/Q port). To
pursue it: consult the **full IC-7760 CI-V reference manual** for command `27`
and its subcommands; if present, build a small CI-V scope reader on the control
port, independent of the I/Q driver. Lower fidelity than the I/Q-derived
waterfall (rig display resolution, pre-windowed/averaged), but matches the front
panel and can cover spans the 1.66 MHz I/Q window cannot.

---

## 7. Repo layout (as built)

```
ic7760iq/
  README.md
  ic7760iq-buildplan.md     this file
  Makefile
  src/
    ftdev.c ftdev.h         open/claim, 0xCF config, ft60x_ctrlreq, async ring
    civ.c   civ.h           CI-V frame build/send, activation
    ring.h                  C11 _Atomic SPSC ring (shared)
    main.c                  CLI (count / dump)
  tools/
    ftprobe.c               config / mode diagnostic
    iqcheck.c               I/Q sanity / spectrum check
    iqnet.c                 hub verification listener (subscribe / capture)
  net/
    include/
      iq_wire.h             on-the-wire framing (constants, structs)
      iq_frame.h            framing helpers
      subs.h                subscriber table
      rxclient.h            C hub-subscriber client
      netutil.h             resolve_ipv4 (getaddrinfo, IPv4-only) — shared
    src/
      iq_frame.c subs.c
      hub.c                 listen-mode hub daemon (fan-out)
      rxclient.c            subscriber client
      netutil.c             resolve_ipv4 implementation
  soapy/
    SoapyIC7760IQ.cpp       direct USB module (M4)
    ring_shim.c ring_shim.h isolate C11 atomics from C++ TU
  soapy-net/
    SoapyIC7760Net.cpp      network subscriber module (consumes the hub)
```

---

## 8. Licensing

GPL-3.0-or-later (`SPDX-License-Identifier: GPL-3.0-or-later` in every source
file; `LICENSE.txt` points to the canonical text — fetch into `LICENSE` with
`curl -sL https://www.gnu.org/licenses/gpl-3.0.txt -o LICENSE`). Consistent with
the FT60x protocol lineage (lambdaconcept GPL reference) used to corroborate the
clean-room work; the implementation here is original, written from the public
ICOM I/Q reference guide plus our own usbmon captures.

## 9. Build

```
make            # ic7760iq + tools/ftprobe + tools/iqcheck
make dist       # source tarball ic7760iq-<ver>.tar.gz (no captures/binaries)
make clean      # remove binaries, objects, cores, tarballs
```
