# IC-7760 I/Q Hub — Fan-Out Design Reference

Single source (the rig) → one owner (the hub) → many sinks (viewers).
Reference notes for a future build. Hub + LAN version + gqrx glue are out of
scope here; this records the agreed design so far.

## Problem

`ic7760iq` SoapySDR module opens the rig over USB (libusb claim) and exposes one
Rx stream. Two structural facts make it strictly single-consumer:

1. **USB claim** — libusb claims the interface; a second process cannot open the
   same device.
2. **Destructive read** — SoapySDR `readStream` consumes samples from a queue.
   Even a shared handle would have each reader steal samples from the others.
   Soapy has no tee.

Conclusion: the driver cannot be made multi-consumer cleanly. The rig produces
one I/Q stream and must be claimed exactly once. Fan-out lives one layer up: one
owner of the device, redistributing to many.

## Architecture

```
rig (one band) --> hub (sole USB owner, full-rate CS16)
                     |
                     +-- UDP unicast to each subscribed client
                         (LAN or WAN, no distinction)
```

- **One band at a time.** The rig delivers a single band per USB claim
  (main *or* sub). Whether the deck can emit both concurrently is unconfirmed;
  design assumes one.
- **No multicast.** Ruled out: does not route over the internet, and not wanted
  on the LAN either. Single transport everywhere: **UDP unicast per client**.
  LAN and WAN treated identically — every consumer is one entry in the
  subscriber list.
- **Gbit egress.** Bandwidth is a non-issue. ~59 Mbit/s per full-rate client
  against Gbit allows ~10+ remote viewers before sensibility runs out. No forced
  decimation; full-rate CS16 to everyone.
- **gqrx** cannot read the UDP stream directly — it wants a Soapy device. A
  companion thin Soapy module (the "LAN version") subscribes to the hub and
  presents samples to gqrx. This is the one real piece of code beyond the hub.
  Own consumers (web page, etc.) read the UDP directly.
- **Skimmer is out of scope here** (separate chat). It sits as a single *local*
  consumer — one canonical decode, one upload. Must never be duplicated
  downstream: six viewers each running a skimmer would spam aggregators with
  identical spots. Viewers *view*; only the one local skimmer decodes-and-uploads.

## Data plane — I/Q frames

### Datagram sizing

- Path MTU 1500 − IP(20) − UDP(8) = **1472 bytes usable**. Stay under it: zero IP
  fragmentation (one lost fragment kills the whole datagram, UDP won't say which).
- CS16 = 4 bytes/sample (I16 + Q16).
- **360 samples/frame** = 1440 B payload + 24 B header = **1464 B total**.
  Comfortably under 1472.
- At 1.92 MSps: 1920000 / 360 = **5333 datagrams/sec**.
- **Fixed samples-per-frame, not fixed bytes** — constant receiver buffer math;
  a future decimated tap changes the rate field, not the framing.

### CS16-only on the wire

- CF32 (8 B/sample) at 360 samples = 2880 B → **fragments**. Avoid.
- Ship **CS16 always**; receivers convert to CF32 if they want it.
- Header still carries a `format` field for forward-compat, but in practice it is
  always CS16. One framing constant, no fragmentation trap.

### I/Q frame header — 24 bytes, little-endian

LE matches the fleet's native byte order and the rig `.dat` convention. Layout
is 8-byte aligned so the payload starts on an 8-byte boundary (receiver can cast
the payload pointer to `int16_t*` with no misalignment penalty).

```
offset size field         notes
0      4    magic         'I''Q''7''6' (0x36375149 LE) — discard foreign packets
4      1    version       frame format version, start at 1
5      1    format        1=CS16, 2=CF32 (in practice always 1=CS16)
6      1    band          0=main, 1=sub
7      1    flags         bit0=band-changed, bit1=stream-restart, rest reserved
8      4    seq           uint32, +1 per datagram, wraps — per-client loss detect
12     4    sample_rate   uint32 Hz, e.g. 1920000
16     4    center_freq   uint32 Hz — current tuned center (HF fits in 32-bit)
20     2    n_samples     uint16, samples in this datagram (360 full rate)
22     2    reserved      zero, pad to 8-byte alignment
```

Then `n_samples * 4` bytes of interleaved I16Q16 payload.

Rationale:

- **magic** — shared NAT; stray packets to the port get discarded, not decoded
  as garbage I/Q.
- **seq per-datagram (not per-sample)** — cheap gap tracking; a jump of >1 = that
  many lost frames, client knows exactly how many samples to zero-fill or skip.
- **band + band-changed flag** — owner switches band → flag pulses on the first
  frame of the new band so viewers re-label immediately.
- **center_freq every frame** — viewers (gqrx via the shim) need it to label the
  waterfall; in-band means a mid-stream joiner is correct on frame one. 32-bit Hz
  tops out at 4.29 GHz — fine for HF.
- **sample_rate every frame** — self-describing; a future decimated tap is free.
- **no timestamp (v1)** — seq + known sample_rate gives relative timing (frame N
  is N*360/rate seconds in). Absolute wall-clock only earns its bytes for
  cross-source correlation, not needed here. Revisit in v2 if a use appears.
- 24 B header on a 1464 B datagram = ~1.6% overhead — negligible.

## Control plane — subscribe handshake

### Single port

One UDP port, control and I/Q multiplexed, distinguished by magic. The client's
SUBSCRIBE punches the NAT mapping; the hub streams I/Q back through the **same**
mapping — guaranteed open because it is the exact path the client opened. Two
ports would risk the data return path not being open.

### Control packet types

All tiny, little-endian, sharing a control magic distinct from the I/Q magic.

```
SUBSCRIBE    client -> hub   token (+ future requested format/rate)
SUBACK       hub -> client   accepted; current band/rate/center
SUBNAK       hub -> client   rejected; reason code
KEEPALIVE    client -> hub   renew liveness (carries token)
UNSUBSCRIBE  client -> hub   graceful leave
```

No hub→client keepalive — the I/Q stream itself proves the hub is alive. If
frames stop, the client re-subscribes.

### Control packet layout

```
offset size field      notes
0      4    magic      'C''T''L''7' — distinct from I/Q 'IQ76'
4      1    version    control protocol version
5      1    type       1=SUB 2=SUBACK 3=SUBNAK 4=KEEPALIVE 5=UNSUB
6      2    reason     SUBNAK only, else 0
8      8    token      shared secret (SUBSCRIBE / KEEPALIVE)
16     ...  payload    SUBACK: band/rate/center echo; else empty
```

Token in KEEPALIVE too, so a hijacker cannot keep someone else's slot warm
without it.

### Lifecycle

**Subscribe**

1. Client sends SUBSCRIBE with token.
2. Hub checks: token valid? external count < 8? source IP not already subscribed?
   - Fail → SUBNAK with reason. Client acts per reason.
   - Pass → register {ip:port, last_seen=now}, reply SUBACK with current
     band/rate/center, start streaming I/Q to that ip:port.
3. Client accepts I/Q frames. Frames may arrive before SUBACK — client tolerates
   I/Q before SUBACK, does not depend on ordering.

**Keepalive**

- Client sends KEEPALIVE every **5 s**.
- Hub refreshes last_seen on any packet from a known subscriber (KEEPALIVE or
  re-SUBSCRIBE).
- Sweep: any subscriber with last_seen older than **15 s** (3 missed keepalives)
  is dropped, slot freed, no notification. 5 s / 15 s = standard 3× ratio:
  tolerates two lost keepalives, reclaims a dead slot within 15 s.

**Unsubscribe**

- Clean exit → UNSUBSCRIBE → hub frees slot immediately, stops streaming.
- Best-effort: if lost, the keepalive timeout reclaims the slot anyway.
  UNSUBSCRIBE is an optimization; the timeout is the real backstop.

**Re-subscribe / idempotency**

- An already-subscribed client sending SUBSCRIBE again (restart, lost state):
  exact ip:port match → refresh last_seen, re-SUBACK, keep streaming. Not a new
  slot, not a dup-ip reject. The dup-ip check targets a *different* port on the
  same IP; exact ip:port match is a renewal.
- Client side stays trivial: on startup or after a stream gap, send SUBSCRIBE;
  end up subscribed either way.

**Hub restart**

- Hub table is empty; clients still KEEPALIVE an IP that no longer knows them.
- Hub replies to a KEEPALIVE from an unknown subscriber with reason
  `unknown-resubscribe`, so the client re-subscribes immediately instead of
  waiting for its own stream-gap detection.

### Reject reason codes (SUBNAK)

```
1  bad-token            wrong/no token                  (not retryable)
2  full                 external count already 8         (retryable later)
3  dup-ip               source IP already holds a slot   (retryable later)
4  bad-version          control protocol mismatch        (not retryable)
5  unknown-resubscribe  hub restarted; please re-subscribe
```

Explicit codes so a denied client logs *why*. Non-retryable codes
(`bad-token`, `bad-version`) must not be hammered.

## Subscriber limits

- **Hard cap: 8 external subscribers.** Bounds the send-loop syscall load
  (N × 5333 sendto/sec), not bandwidth. Protects stream quality for everyone.
  Raise later only if empirically fine.
- **Per-IP cap: 1.** One external subscriber per source IP — no peer holds
  multiple slots.
  - Consequence: two distinct machines behind the *same* NAT (same public IP)
    cannot both connect; the second is dup-ip rejected. Acceptable for personal
    use. Fix if ever needed: key on ip:port instead of ip, at the cost of the
    "one IP can't hog slots" guarantee. Per-IP for v1.
- **Local consumers exempt.** Separate counter, effectively unlimited on the LAN.
  The cap bounds *internet* exposure only; LAN viewers and remote slots cannot
  lock each other out.
- **Gate: token in the subscribe packet** (and in keepalive). Stops the internet
  at large. Does not stop a holder resharing the token — fine for personal use.
- **Internal allowlist: deferred.** Later tightening, not v1.
- **Reject reply** on full / bad-token / dup-ip so a denied client knows it is
  denied rather than black-holed.

## Open micro-decisions (not yet pinned)

- Token length/format: 8 random bytes, or a config string hashed to 8 bytes.
- SUBACK cadence: only on subscribe/renewal, or periodically re-sent.
- Flags semantics detail: stream-restart behavior on hub start, seq reset rules.

## Out of scope here (later threads)

- The LAN hub implementation (built on the `ic7760iq` src as the basis).
- The gqrx Soapy glue (consumes the same frames, does SUBSCRIBE/KEEPALIVE
  internally).
- The skimmer (separate chat).
