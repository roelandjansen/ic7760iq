# IC-7760 I/Q over Linux — Build Plan

Date: 20260613
Target rig: IC-7760, RF-deck `[USB]` (I/Q) port
Host: Linux (SLES), libusb, C only. No Python/Perl. No FTDI binary blob.

---

## 1. Confirmed facts (from public I/Q Reference Guide + live usbmon capture)

Device: `0c26:004b` "IC-7760 SuperSpeed-FIFO Bridge" (Icom Inc.), an FT60x-class
SuperSpeed FIFO bridge reprogrammed into the ICOM/Prolific `0c26` VID space. This
is why FTDI's `libftd3xx` ignores it — its match table filters on FTDI's `0403`
VID. Irrelevant to libusb, which opens by ID.

Topology: two interfaces.

- Interface 0 — bulk OUT `0x01`, interrupt IN `0x81`. FT60x management/notify.
  Not required to obtain I/Q (capture proves the stream starts without touching it).
- Interface 1 — eight bulk endpoints in IN/OUT pairs `0x02/0x82`, `0x03/0x83`,
  `0x04/0x84`, `0x05/0x85`. The documented three live here. `0x03/0x05/0x83/0x85`
  are idle (2 frames each in capture). Ignore them.

The three endpoints that matter (all bulk, interface 1):

| Use | Address | Dir |
|-----|---------|-----|
| I/Q data | `0x84` | IN  |
| CI-V acknowledge | `0x82` | IN |
| CI-V command | `0x02` | OUT |

I/Q format: 1.92 Msps, 16-bit signed, interleaved `I I Q Q` little-endian, one
complex sample = 4 bytes. Range `0x8000..0x7FFF`. Frame alignment is 4 bytes,
MSB-first-is-I. Steady payload rate = 1.92e6 * 4 = 7.68 MB/s.

Activation (proven on the wire, not inferred): a single CI-V write on `0x02`.

```
FE FE B2 E0 1A 0B 01 FD     I/Q output ON, MAIN band
FE FE B2 E0 1A 0B 02 FD     I/Q output ON, SUB band
FE FE B2 E0 1A 0B 00 FD     I/Q output OFF (clean stop)
```

There is no mandatory FT60x vendor control write to start the data. The
`40 03 wIndex=8000` control transfer seen in capture is generic D3XX housekeeping,
not a precondition. CI-V `1A 0B 01` is the switch; `0x84` begins flowing within
~ms. All other CI-V traffic in the capture is HDSDR's display polling loop
(`25` freq, `1A 0A` meter, `26` mode, `29`-wrapped reads) and is not needed to
acquire I/Q.

Tuning/retune: standard CI-V. `25` sets frequency, `1A 0B 01/02` selects band.
Maps directly onto SoapySDR `setFrequency` / channel select.

Kernel binding: `Driver=[none]` on both interfaces. No `ftdi_sio`/`cp210x` grab.
No detach needed. Clean field for libusb.

---

## 2. Open items (non-blocking)

1. **Link speed.** Device enumerated at High Speed (480M) in capture — wrong
   cable/port/hub. At HS the 7.68 MB/s payload fits but with thin margin. Move to
   a real USB3 port (Bus 004, 5000M) before trusting throughput numbers.
2. **Interface 0 role.** Stream starts without it. Confirm it stays unneeded under
   sustained load and clean teardown; claim it only if a stall appears.
3. **I/Q sideband sense.** Whether I/Q must be swapped/conjugated to get the
   spectrum the right way round — determined empirically against a known carrier
   (M2).
4. **Burst sizing at SuperSpeed.** When the link comes up at 5G, `wMaxPacketSize`
   becomes 1024 with a burst companion; size async transfers accordingly.

---

## 3. Architecture decision

C + libusb-1.0 userspace. No kernel module (no reason to go kernel-side for a
vendor bulk reader). No `libftd3xx` (closed blob, wrong VID anyway). The GPL3
`ft60x` reverse-engineering project is **reference only** — read it to understand
generic FT60x behaviour, implement fresh from observed wire facts + the public
ICOM doc. Keeps the result clean and unencumbered.

End target: a SoapySDR module (`CS16`, native 1.92 Msps) so GQRX / SDR++ /
CubicSDR work for free. Sits alongside kappanhang as a sibling C project.

---

## 4. Milestones

### M0 — Activation + drain POC  ← delivered with this plan
Goal: prove we can start the stream from Linux, drain `0x84`, stop cleanly.
- open `0c26:004b`, claim interface 1
- send `1A 0B 01`, drain `0x84` async, count bytes/samples, report rate
- SIGINT → send `1A 0B 00`, cancel, release
Exit criteria: sustained counter reads ~7.68 MB/s / 1.92 MS/s with no error spam;
`1A 0B 00` on exit leaves the rig in a clean state (re-runnable without power
cycle).

### M1 — Raw capture to file
Goal: dump raw interleaved int16 I/Q to disk for offline inspection.
- same path as M0 with `-d FILE`
- fixed-duration capture (`-n SECONDS`) for repeatable artifacts
Exit criteria: a known-length `.iq` file whose size matches duration * 7.68 MB/s
within tolerance.

### M2 — Spectral sanity / sideband
Goal: confirm the data is real I/Q and get sideband sense right.
- tune rig to a clean carrier (e.g. WWV/known beacon or a signal generator)
- offline FFT of the `.iq` file; verify the tone lands at the expected offset
- determine whether I/Q swap or conjugate is needed; record the fixup
Exit criteria: documented, reproducible spectrum with the carrier at the correct
bin and known sideband orientation.

### M3 — Async, robust, long-run
Goal: sustained capture with no overruns over hours.
- transfer ring (N async transfers kept in flight), zero-copy to a SPSC ring
- handle short/zero-length packets, resubmit discipline, error/stall recovery
- correct teardown on signal and on USB error
Exit criteria: multi-hour run, zero dropped transfers, stable rate, clean exit.

### M4 — SoapySDR module
Goal: expose as a Soapy device.
- `SoapySDR::Device` subclass, stream format `CS16`, rate 1.92 Msps fixed
- `setFrequency` → CI-V `25`; channel/band → `1A 0B 01/02`
- activate/deactivate stream → `1A 0B 01` / `1A 0B 00`
- map gain/atten/preamp later (optional) via `14 02` / `11` / `16`
Exit criteria: GQRX/SDR++ opens the device, shows the band, retunes correctly.

---

## 5. CI-V framing rules (for the control path)

Every OUT frame is padded with `FF` to a multiple of 4 bytes (matches every
command in the capture). `1A 0B 0x` and the `25`/`26` reads observed:

```
FE FE B2 E0 1A 0B 01 FD            8 bytes, already mult-of-4, no pad
FE FE B2 E0 25 00 FD FF            7 payload -> 1x FF pad
```

Acks arrive on `0x82`: `FE FE E0 B2 FB FD ..` (OK) / `.. FA ..` (NG). For pure RX
they can be ignored, but drain `0x82` so it does not stall.

---

## 6. Repo layout (proposed)

```
ic7760iq/
  README.md
  ic7760iq-buildplan.md      this file
  src/
    civ.c  civ.h             CI-V frame build/send, 4-byte padding
    iqdev.c iqdev.h          libusb open/claim/start/stop/read
    main.c                   POC CLI (counter / dump)
  soapy/                     M4
    SoapyIC7760IQ.cpp
  Makefile
```

The M0 POC is a single `main.c` + `Makefile`; it gets refactored into the
`civ`/`iqdev` split at M3.
