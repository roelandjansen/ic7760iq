# IC-7760 WebSDR — Build Plan & Status

Date: 20260712
Depends on: ic7760iq hub (net/), running and reachable
Host: Linux (openSUSE Tumbleweed target), C only, no Python/Perl

Status: **Scaffold complete and building clean (`-Wall -Wextra`, zero
warnings). Plumbing (hub subscribe, broadcast IQ bus, WS handshake/framing,
control parsing, client lifecycle, Makefile integration, browser client,
nginx vhost) is real and runnable end to end. Halfband decimator, per-mode
demod (AM/FM/USB/LSB/CW/CW-R), AGC, and meter are all real and numerically
verified -- see "Loose parts" §1-4. Remaining: waterfall FFT (currently a
flat placeholder) and a proper anti-aliased resampler (currently a crude
integer stride pick). Audio is correctly demodulated, level-controlled, and
metered end to end; only the waterfall display and resample quality remain.**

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
  test/      halfband_check.c, ssb_check.c, agc_meter_check.c  (throwaway
                                 numeric checks, not in the Makefile -- same
                                 spirit as tools/iqcheck.c; build ad hoc: cc
                                 -Iwebsdr/include -o websdr/test/NAME
                                 websdr/test/NAME.c websdr/src/*.c -lm)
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
2. ~~**Per-mode demod**~~ **DONE (20260713).** AM (envelope + one-pole DC
   block), FM (quadrature discriminator + 50 us de-emphasis), and a shared
   "SSB core" for USB/LSB/CW/CW-R (31-tap Kaiser Hilbert transformer on Q +
   matching delay line on I, `audio = I -+ Hilbert(Q)`; CW/CW-R add a small
   BFO pre-shift). All modes get a generic post-demod one-pole audio LPF
   driven by `bw_hz` (real filter control, gentle 6 dB/octave — not yet a
   sharp CW/SSB filter, see demod.h's noted limitation). Required moving
   the "decimate to audio rate" step to *before* demod instead of after
   (client.c's rate plan) — the Hilbert FIR needs to run near audio rate to
   have a flat response across the voice/CW band with a reasonable tap
   count; at the old ~480 kHz intermediate rate the same filter's passband
   barely reached a few kHz.
   Verified against the real compiled code with `websdr/test/ssb_check.c`,
   not just design math: 61.3 dB image rejection for both USB and LSB
   (positive- vs negative-frequency synthetic test tones), and a clean
   700 Hz CW/CW-R pitch (amplitude 0.79 at the pitch, <0.001 at DC or the
   2nd harmonic) for a carrier sitting exactly on the tuned frequency. That
   verification caught a real bug on the first pass: the CW BFO shift sign
   was backwards (shifted the carrier into the sideband the selector
   *rejects*, producing near-silence) — not something the design math alone
   would have caught, since the Hilbert filter and image-rejection logic
   were correct in isolation; only the BFO's shift *direction* was wrong.
3. **Audio resampler** (client.c) — the "decimate to audio rate" stage is
   still a crude integer stride pick (`audio_stride`) on the complex
   baseband, not a real resampler — it moved earlier in the chain (now
   before demod, see item 2) but is still unfiltered and still aliases.
   1.92 MSps / 12 kHz = 160 = 2^5 * 5 — not a clean halfband-only ratio, so
   this needs either more halfband stages (cheap to add, same 19-tap
   design) plus a small polyphase/CIC stage, or a dedicated FIR resampler
   at this point in the chain. The browser side (app.js `resample()`) is
   also linear-interpolation for the same reason and could stand replacing
   together.
4. ~~**AGC**~~ **DONE (20260713).** Gain-based envelope follower (same
   shape as CuteSDR-derived AGCs): per-sample desired gain toward
   `target_level`, smoothed by `attack_coeff` (falling, fast — 5 ms) or
   `decay_coeff` (rising, slow — 500 ms), clamped to `max_gain`. Verified
   with `websdr/test/agc_meter_check.c`: a loud (amplitude 1.0) tone
   converges gain to 0.31 (settled output peak 0.307, close to
   `target_level`); a quiet (amplitude 0.001) tone converges gain to 63.99
   (clamped at `max_gain`=64, settled output peak 0.064 = 0.001×64 exactly,
   confirming the ceiling holds rather than chasing an unreachable target);
   attack halves gain in 44 samples (3.7 ms) after a sudden loud onset,
   confirming attack is genuinely fast relative to the 500 ms decay.
   `client.c`'s `dl_meter_payload.agc_gain_db` now reports the real
   `20*log10f(gain)` instead of the hardcoded 0 dB placeholder.
5. ~~**Meter**~~ **DONE (20260713).** RMS over the block → dBFS, plus
   peak-hold with instant rise and a fixed 20 dB/s release (classic S-meter
   ballistics), timed against the actual sample rate so it's independent of
   block size. Verified with the same `agc_meter_check.c`: a full-scale
   sine measures -3.014 dBFS (textbook value for RMS of a unit sine is
   -3.01 dBFS), a -20 dBFS-peak sine measures -23.014 dBFS (-20 - 3.01,
   as expected) — both essentially exact.
6. **Waterfall FFT** (waterfall.c) — `waterfall_thread()` currently
   publishes an all-floor snapshot every interval. Needs a windowed
   radix-2 FFT over the pulled block (same shape as the existing
   `tools/iqcheck.c` FFT), magnitude -> dB, scaled into `bins[]`.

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

Fill in loose part (6) — waterfall FFT — since it's the only remaining
piece that's still a pure placeholder (flat floor) rather than a real,
verified implementation; the resampler (3) is a quality improvement on
something already functional, waterfall is currently non-functional.

## 6. Housekeeping (20260713)

- `websdr/src/main.c` renamed to `websdr/src/websdr_main.c`. The old name
  collided with the *root* `main.c` (the rig producer / M3 CLI) closely
  enough that a plain-copy merge overwrote one with the other twice in a
  row. Renaming removes the possibility rather than relying on care.
- `websdr/test/halfband_check.c` restored to its intended location (had
  briefly ended up in `websdr/src/` after a delivery that included the
  file but not the updated `Makefile`/dist paths alongside it).
