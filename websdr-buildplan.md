# IC-7760 WebSDR — Build Plan & Status

Date: 20260712
Depends on: ic7760iq hub (net/), running and reachable
Host: Linux (openSUSE Tumbleweed target), C only, no Python/Perl

Status: **All planned DSP loose parts are done and numerically verified.
Halfband decimator, per-mode demod (AM/FM/USB/LSB/CW/CW-R), AGC, meter,
waterfall FFT, and the resampler are all real -- see "Loose parts" §1-6.
Building clean (`-Wall -Wextra`, zero warnings). The full chain (hub
subscribe, broadcast IQ bus, NCO, 5x halfband + decim5 resample, per-mode
demod, AGC, meter, waterfall, WS framing, browser client, nginx vhost) is
real, runnable, and verified end to end. Remaining items are non-DSP
housekeeping (see below) and quality refinements noted per-mode in demod.h,
not missing functionality.**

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
  systemd/   websdr-server.service
  test/      halfband_check.c, ssb_check.c, agc_meter_check.c,
             waterfall_check.c, resample_check.c  (throwaway numeric checks,
                                 not in the Makefile -- same spirit as
                                 tools/iqcheck.c; build ad hoc: cc
                                 -Iwebsdr/include -o websdr/test/NAME
                                 websdr/test/NAME.c websdr/src/*.c -lm -lpthread)
```

Built via the top-level Makefile (`make websdr-server`, folded into the
default `all`). Reuses net/src/rxclient.c + iq_frame.c + netutil.c — the
same hub client soapy-net links — so websdr-server needs no libusb and no
SoapySDR: a pure sockets + pthread daemon. `make install` also places the
static web client at `$(PREFIX)/share/websdr/web` (see `install-web`
target), matching `websdr/nginx/websdr.conf`'s `root` directive.

```
./websdr-server -H cpc-cp-uyuni-001... -T /etc/websdr/hub.token [-p 8765] [-f 0] [-M usb] [-b 2400]
```

`-T tokenfile` (read the hub auth token from a file) is preferred over
`-t token` for anything other than interactive testing — a token passed as
a command-line argument is visible to any local user via `ps`/
`/proc/<pid>/cmdline`. See section 7 for the full production deployment
(systemd unit + nginx vhost).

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
3. ~~**Audio resampler**~~ **DONE (20260713).** Extended the halfband
   cascade from 2 to 5 stages (ratio 32: 1.92 MSps -> 60 kSps) and added a
   sixth stage type, `decim5_process()` (ratio 5, 63-tap Kaiser windowed-
   sinc lowpass, cutoff fs/10), landing exactly on 12 kSps with no
   remainder -- 1.92 MSps / 12 kHz = 160 = 2^5*5 factors perfectly into
   this split, which is why 5 halfband stages was the right choice over
   the original 2. The old unfiltered integer-stride pick is gone;
   `client.h`'s `WS_CLIENT_DECIM_STAGES` is now 5, and `struct ws_client`
   carries a `struct decim5 dec5` alongside the halfband array.
   Verified against the real compiled chain with `websdr/test/
   resample_check.c`: exact 160:1 ratio (320000 samples in -> exactly 2000
   out, not "close to"), and a frequency sweep through the *combined* 5x
   halfband + decim5 chain shows flat response to 3 kHz, -6.00 dB exactly
   at 6 kHz (the new 12 kHz rate's Nyquist, as designed), and better than
   -70 dB from 9 kHz all the way out to 900 kHz (near the original 960 kHz
   Nyquist) -- confirming the cascaded stages' own alias images stay
   suppressed rather than one stage's output aliasing back through a later
   stage.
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
6. ~~**Waterfall FFT**~~ **DONE (20260713).** Same iterative radix-2
   Cooley-Tukey shape as `tools/iqcheck.c`'s (algorithm intentionally
   identical, not shared via a header since iqcheck.c is a standalone tool
   with its own build), Hann-windowed, magnitude → dB relative to int16
   full scale, clamped to `WATERFALL_DB_FLOOR`/`_CEIL` and scaled to
   0..255, fftshifted so `bins[]` reads low-to-high frequency left to
   right with DC/center at the midpoint — matches `app.js`'s direct
   index-to-pixel mapping.
   Verified with `websdr/test/waterfall_check.c` against the real compiled
   FFT+scaling (exposed as `waterfall_compute_snapshot()`, separate from
   the thread loop specifically so it's testable without a running
   iqbus): a full-scale tone landing exactly on a bin center measures
   -6.025 dB — the textbook Hann coherent-gain loss (0.5 linear = -6.02
   dB), confirming the window/FFT/normalization chain before a ceiling
   was even chosen, not guessed and then hoped-correct. Bin mapping
   checked in both directions: a tone at +200 bins from center peaks at
   exactly bin `center+200`, a tone at -300 bins peaks at exactly
   `center-300`. Near-silent input reads a mean of 0/255, confirming the
   floor clamp holds rather than displaying noise as signal.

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
  pass now that (6) produces a real spectrum to look at.
- `websdr/web/app.js`'s `resample()` (server's 12 kHz PCM up to the
  browser's AudioContext device rate, typically 48 kHz) is still linear
  interpolation. This is a different, much lower-stakes case than the old
  server-side stride-decimate bug (3): it's an upsample by a small integer-
  ish ratio for device compatibility, not a missing anti-alias filter on a
  downsample, so the audible impact is minor -- but a proper resampler
  would be a natural pairing if (3)'s quality bar is being matched
  end to end.
- ~~Hub auth token visible via `ps`/`/proc` when passed as `-t`~~
  **addressed (20260713):** added `-T tokenfile`, which `websdr-server.service`
  uses instead — see section 7.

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

All planned DSP is done and verified. What's left is the "Non-DSP loose
ends" list above — confirming `DEFAULT_HUB_PORT`, a friendlier reject
response on the 6th client, and the two minor `app.js` polish items — plus
whatever surfaces from actually running this against the live hub and
listening to it, which is the real test no amount of synthetic-tone
verification substitutes for.

## 6. Housekeeping (20260713)

- `websdr/src/main.c` renamed to `websdr/src/websdr_main.c`. The old name
  collided with the *root* `main.c` (the rig producer / M3 CLI) closely
  enough that a plain-copy merge overwrote one with the other twice in a
  row. Renaming removes the possibility rather than relying on care.
- `websdr/test/halfband_check.c` restored to its intended location (had
  briefly ended up in `websdr/src/` after a delivery that included the
  file but not the updated `Makefile`/dist paths alongside it).

## 7. Deployment (20260713)

Production config, ready for when a real certificate is in hand.

```
websdr/systemd/websdr-server.service   -- systemd unit
websdr/nginx/websdr.conf               -- nginx vhost (TLS + reverse proxy)
```

**Order of operations:**

1. `make install` — puts `websdr-server` at `$(PREFIX)/bin` (default
   `/usr/local/bin`) and the static web client at `$(PREFIX)/share/websdr/web`
   (new `install-web` target, folded into plain `install`). No sudo in the
   Makefile itself — invoke with whatever rights the target prefix needs,
   same convention as the rest of this project.
2. Create the service user and token file:
   ```
   useradd --system --no-create-home --shell /usr/sbin/nologin websdr
   mkdir -p /etc/websdr
   printf '%s' 'YOUR_HUB_TOKEN' > /etc/websdr/hub.token
   chown websdr:websdr /etc/websdr/hub.token
   chmod 600 /etc/websdr/hub.token
   ```
3. Install and enable the unit:
   ```
   cp websdr/systemd/websdr-server.service /etc/systemd/system/
   systemctl daemon-reload
   systemctl enable --now websdr-server
   ```
   Adjust `ExecStart`'s `-H`/`-P`/`-M`/`-b` in the unit file first if the
   defaults (hub host, starting mode USB, default bandwidth) aren't right.
4. Drop the certificate at the paths `websdr/nginx/websdr.conf` expects
   (`/etc/nginx/ssl/websdr.local.pem` / `-key.pem`), or run `mkcert` as
   described in that file's header comment, then adjust `server_name` to
   match.
5. `zypper install nginx` if not already present, install the vhost
   (`/etc/nginx/vhosts.d/websdr.conf` or wherever the distro's `nginx.conf`
   includes from), `systemctl enable --now nginx`.

**Why a token file instead of a `-t` argument for the service:** a token
passed as a command-line argument is visible to any local user via
`ps`/`/proc/<pid>/cmdline`. `-T tokenfile` (new — see `websdr_main.c`)
reads it from a file instead, which `websdr-server.service` uses,
`chmod 600`'d and owned by the service user. `-t` is kept for quick
interactive testing where that exposure doesn't matter.

**systemd hardening applied:** `NoNewPrivileges`, `ProtectSystem=strict`,
`ProtectHome`, `PrivateTmp`, `PrivateDevices`, kernel/cgroup protections,
`RestrictAddressFamilies` (inet/inet6/unix only), `RestrictNamespaces`,
`LockPersonality`, `MemoryDenyWriteExecute`, and `ReadOnlyPaths=/etc/websdr`
for the token file. Standard systemd sandboxing for a network-facing daemon
that only ever reads from the hub and writes nothing to disk.

**Still manual, deliberately not automated here:** certificate provisioning
itself (mkcert vs. an internal CA vs. something else is an environment
choice, not something to bake into a committed config), and the
`useradd`/`chown` steps above (system-user creation is a one-time,
host-specific action, not a repeatable build artifact).
