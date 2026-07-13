# IC-7760 WebSDR — Build Plan & Status

Date: 20260712
Depends on: ic7760iq hub (net/), running and reachable
Host: Linux (openSUSE Tumbleweed target), C only, no Python/Perl

Status: **Scaffold complete and building clean (`-Wall -Wextra`, zero
warnings). Plumbing (hub subscribe, broadcast IQ bus, WS handshake/framing,
control parsing, client lifecycle, Makefile integration, browser client,
nginx vhost) is real and runnable end to end. Halfband decimator (loose
part 1) is now real and numerically verified -- see "Loose parts" §1.
Remaining DSP math (per-mode demod, AGC, meter, waterfall FFT, audio
resampler) is stubbed. Running it today produces well-formed, correctly
band-limited audio/meter/waterfall frames with placeholder demod content
(AM-magnitude passthrough regardless of mode), not silence: useful for
proving the pipeline before the remaining DSP is correct.**

---

## 1. What is built

```
websdr/
  include/   iqbus.h dsp.h demod.h agc.h meter.h waterfall.h
             control.h downlink.h ws.h client.h
  src/       websdr_main.c iqbus.c ws.c control.c client.c
             dsp_nco.c dsp_filter.c demod.c agc.c meter.c waterfall.c
  web/       index.html app.js pcm-worklet.js style.css
  nginx/     websdr.conf
  test/      halfband_check.c  (throwaway numeric check, not in the
                                 Makefile -- same spirit as tools/iqcheck.c;
                                 build ad hoc: cc -Iwebsdr/include -o
                                 websdr/test/halfband_check
                                 websdr/test/halfband_check.c
                                 websdr/src/dsp_filter.c -lm)
```

Built via the top-level Makefile (`make websdr-server`, folded into the
default `all`). Reuses net/src/rxclient.c + iq_frame.c + netutil.c — the
same hub client soapy-net links — so websdr-server needs no libusb and no
SoapySDR: a pure sockets + pthread daemon.

```
./websdr-server -H cpc-cp-uyuni-001... -t <token> [-p 8765] [-f 0] [-M usb] [-b 2400]
```

## 2. Architecture

```
hub (existing) --UDP--> rxclient (net/) --feeder thread--> struct iqbus
                                                             (broadcast ring,
                                                              iqbus.h)
                                                                 |
                                        read independently by each of...
                                                                 v
                                    up to WS_MAX_CLIENTS=5 client threads
                                    (client.h): NCO -> halfband decimate
                                    cascade -> demod -> stride-decimate ->
                                    AGC -> meter -> PCM16 -> WS binary frame

                              struct waterfall_state, recomputed by one
                              shared thread, forwarded per-client on its
                              own connection when the generation changes
```

`iqbus` is deliberately mutex+condvar based, not lock-free: one feeder
(~5333 writes/sec) against <= 5 readers is nowhere near contended enough to
justify the complexity. `ring.h` (the existing SPSC byte ring) doesn't fit
here since it's single-consumer; `iqbus` is single-producer/multi-consumer
with each client tracking its own monotonic read position, resyncing
forward on overrun.

Control (browser -> server): WS text frames, "key=value;key=value" — same
shape as ic7760skimmer's `-a K=V` ingest convention, not JSON, to keep the
C-side parser dependency-free (control.c).

Downlink (server -> browser): WS binary frames, first byte = type tag
(downlink.h) — `DL_TYPE_AUDIO` / `DL_TYPE_METER` / `DL_TYPE_WATERFALL`.

WebSocket handshake/framing is hand-rolled (ws.c: local SHA1 + base64, no
OpenSSL dependency) rather than pulling in libwebsockets, since the daemon
only needs one text-in / three-binary-out frame shape.

## 3. Loose parts (TODO, tracked in-code)

DSP, in rough priority order for making the audio actually correct:

1. ~~**Halfband decimator taps**~~ **DONE (20260712).** 19-tap Kaiser
   (beta=5) windowed-sinc halfband lowpass, cutoff fs/4, DC-normalized —
   coefficients + design notes in `dsp_filter.c`. Verified against the real
   C implementation (not just the design math) with `websdr/test/
   halfband_check.c`: flat passband to 0.15×fs, -0.91 dB at 0.2×fs, -6.02 dB
   at the 0.25×fs halfband cutoff (exactly the expected halfband property),
   -20 dB by 0.3×fs, better than -56 dB from 0.35×fs on. Direct-form, not
   polyphase (see dsp.h's note on why that tradeoff is fine here).
2. **Per-mode demod** (demod.h/demod.c) — `demod_process()` currently
   returns `|I,Q|` magnitude for every mode. Needed: AM envelope + DC
   block, FM discriminator + de-emphasis, USB/LSB Hilbert-FIR filter
   method, CW/CW-R product detector against `cw_bfo_hz` + narrow audio FIR.
3. **Audio resampler** (client.c) — the final stage from "intermediate"
   rate to `WS_CLIENT_AUDIO_RATE_HZ` is a crude integer stride pick
   (`audio_stride`), not a real resampler. 1.92 MSps / 12 kHz = 160 =
   2^5 * 5 — not a clean halfband-only ratio, so this needs either more
   halfband stages (now cheap to add, same 19-tap design) plus a small
   polyphase/CIC stage, or an FIR resampler after demod. The browser side
   (app.js `resample()`) is also linear-interpolation for the same reason
   and could stand replacing together.
4. **AGC** (agc.h/agc.c) — `agc_apply()` body: envelope-follow, smooth
   `gain` toward `target_level` using `attack_coeff`/`decay_coeff`
   (already computed in `agc_init()`), apply, clamp to `max_gain`.
5. **Meter** (meter.h/meter.c) — `meter_update()` body: RMS -> dBFS, plus
   peak-hold ballistics (fast rise, slow decay).
6. **Waterfall FFT** (waterfall.c) — `waterfall_thread()` currently
   publishes an all-floor snapshot every interval. Needs a windowed
   radix-2 FFT over the pulled block (same shape as the existing
   `tools/iqcheck.c` FFT), magnitude -> dB, scaled into `bins[]`.
7. **`dl_meter_payload.agc_gain_db`** in client.c is hardcoded to 0 dB —
   trivial once (4) exposes a real linear gain to convert with `log10f`.

Non-DSP loose ends:

- `websdr_main.c`'s `DEFAULT_HUB_PORT` (7761) is a placeholder — confirm against
  `net/hub-operator-guide.md`'s actual listen-mode port before first run.
- `websdr_main.c`'s client-slot reject path just closes the socket on the 6th
  connection; a proper HTTP 503 (or a WS close frame with a reason) before
  closing would be friendlier to the browser's error reporting.
- No auth on the WS endpoint itself — relies entirely on network placement
  (nginx + VPN/VLAN ACL, per `websdr/nginx/websdr.conf`'s optional
  `allow`/`deny` block). Fine for the current single-operator use case;
  revisit if this is ever exposed more broadly.
- `websdr/web/app.js`'s waterfall color ramp and bin-to-pixel mapping are
  placeholder-reasonable, not tuned against real signal data yet — worth a
  pass once (6) produces a real spectrum to look at.

## 4. Fixed design decisions (not TODO, deliberate)

- **Max 5 concurrent clients** (`WS_MAX_CLIENTS` in client.h), enforced by
  `websdr_main.c`'s accept loop. Each client is a full DSP chain; this is a real
  CPU multiplier, not just a connection count.
- **Volume is 100% client-side** (`GainNode` in app.js) — never touches the
  server, zero round-trip.
- **PCM16 over WS binary, not Opus** — one less moving part for a personal/
  small-user-count deployment; revisit only if bandwidth becomes a
  constraint.
- **No WS fragmentation support on receive** (ws.h) — control messages are
  always short and sent as a single frame by app.js; simplifies ws.c
  meaningfully for no real cost here.
- **TLS via nginx, not in the daemon** — websdr-server binds
  `127.0.0.1` only; nginx does TLS termination + static file serving +
  the WS proxy. AudioWorklet requires a secure context, hence TLS is
  needed even for a VPN/LAN-only deployment (see websdr/nginx/websdr.conf
  for the `mkcert` suggestion to avoid a browser warning on your own
  devices).

## 5. Next step

Fill in loose part (2) — per-mode demod — since it's what makes each mode
audible/correct rather than every mode outputting AM-style magnitude. AM
itself is nearly free at that point (magnitude + DC block, close to what's
already there); USB/LSB (Hilbert FIR) is the one with the most design work.

## 6. Housekeeping (20260713)

- `websdr/src/main.c` renamed to `websdr/src/websdr_main.c`. The old name
  collided with the *root* `main.c` (the rig producer / M3 CLI) closely
  enough that a plain-copy merge overwrote one with the other twice in a
  row. Renaming removes the possibility rather than relying on care.
- `websdr/test/halfband_check.c` restored to its intended location (had
  briefly ended up in `websdr/src/` after a delivery that included the
  file but not the updated `Makefile`/dist paths alongside it).
