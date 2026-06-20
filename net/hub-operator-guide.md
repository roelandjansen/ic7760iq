# IC-7760 I/Q Hub — Operator Guide

Run the hub on the rig host, consume the I/Q stream from one or more clients
(GQRX via `soapy-net`, or any UDP consumer). Reference for day-to-day use:
starting the hub, verifying it, wiring GQRX, network exposure, and limits.

The rig is claimed once. The hub is the sole USB owner and redistributes over
UDP. One band at a time (MAIN or SUB), full-rate CS16, 1.92 MSps.

---

## 1. Start the hub

On the rig host:

```
./hub -l 9999 -t mysecret -s
```

- `-l 9999`  listen mode: bind UDP port 9999 for control + I/Q fan-out
- `-t mysecret`  subscribe token (gate). 16 hex chars = raw 8 bytes; anything
  else is hashed. Required in listen mode.
- `-s`  SUB band. Omit for MAIN.

The hub stays the warm owner with zero subscribers — start it first, connect
clients later, no cold-start penalty.

Status line (once per second):

```
12.4s  5333 frame/s  total 66127  subs 1  sent 66127  err 0  drop 0  ring 0%
```

- `frame/s` ~5333 at full rate (1920000 / 360 samples per frame)
- `subs` current external subscriber count
- `sent` datagrams sent (sum over all subscribers)
- `drop` ring overflow bytes — should stay 0
- `ring` ring fill — should stay near 0%

---

## 2. Verify before involving GQRX

Two checks confirm the hub and stream are sound without a GUI.

### 2a. Owner + framing (no network)

```
./hub -c -n 10
```

Count mode: claims the rig, reframes, no socket. Expect `~5333 frame/s`,
`drop 0`, `ring 0%`, and a stable `checksum` in the summary. Proves the hub
owns the device and frames correctly.

### 2b. Loopback capture + spectrum

Hub in one terminal on a known carrier (e.g. rig tuned +90 Hz from centre):

```
./hub -l 9999 -t mysecret -s
```

Subscribe and capture in another:

```
./tools/iqnet -S 127.0.0.1:9999 -t mysecret -n 20000 -d /tmp/cap.iq
```

Expect `SUBACK`, then `lost 0  bad 0`. Then check the spectrum:

```
./tools/iqcheck /tmp/cap.iq 65536 20
```

The peak offset should match the carrier's known offset and sign. A matching
sign confirms I/Q orientation is correct end to end.

---

## 3. Consume from GQRX (soapy-net)

`soapy-net` is a SoapySDR module: it subscribes to the hub and presents the
I/Q to any Soapy app. GQRX never touches the rig.

### 3a. Confirm the module enumerates

```
SoapySDRUtil --find
```

Expect:

```
Found device 0
  driver = ic7760net
  hub = 127.0.0.1:9999
  label = IC-7760 hub @ 127.0.0.1:9999
```

The module advertises a default-hub entry so GUI apps list it.

### 3b. Hub address and token

Resolved in this order: explicit device arg, then environment variable, then
built-in default (`127.0.0.1:9999`, empty token).

The host part of `hub=` (and of `IC7760_HUB`) may be a **DNS name or a dotted-quad
IPv4 address** — e.g. `hub=rig.shack.lan:9999` or `hub=192.168.1.17:9999`. It is
resolved with `getaddrinfo` restricted to A records (the fleet is IPv4-only); the
first address returned is used. A name that does not resolve fails the open
cleanly (`rxclient_new failed`).

GQRX opens the device from its enumeration entry, so the token must be in the
environment **before** launching GQRX — otherwise it opens with an empty token
and the hub rejects it (`bad-token`).

```
export IC7760_HUB=127.0.0.1:9999
export IC7760_TOKEN=mysecret
gqrx
```

In GQRX's I/O config, select **IC-7760 hub @ ...** from the device list, set
input rate **1920000**, start.

### 3c. Explicit device string (alternative)

Where the app accepts a raw Soapy device string:

```
driver=ic7760net,hub=127.0.0.1:9999,token=mysecret
```

Probe it directly:

```
SoapySDRUtil --probe="driver=ic7760net,hub=127.0.0.1:9999,token=mysecret"
```

Stream test (sustained ~1.92 Msps / ~15.3 MBps confirms a working path):

```
SoapySDRUtil --args="driver=ic7760net,hub=127.0.0.1:9999,token=mysecret" \
             --rate=1920000 --direction=RX --format=CF32
```

### 3d. Module coexistence on the rig host

The rig host has both the USB module (`ic7760iq`) and the network module
(`ic7760net`) installed. A GUI that auto-selects by enumeration may grab the
USB module and fail with `ftdev_open failed libusb err -6` — the rig is already
owned by the hub.

On a real viewer box (no rig, no libusb, only `ic7760net` installed) this does
not occur. To force the issue on the rig host, move the USB module aside:

```
mv /usr/lib64/SoapySDR/modules0.8-3/libSoapyIC7760IQ.so /tmp/
```

Restore later with `make install-soapy` (or move it back). Confirm the search
path on your system with `SoapySDRUtil --info`.

---

## 4. Network exposure (LAN / remote)

The hub binds `INADDR_ANY`, so `-l 9999` already listens on all interfaces —
LAN and any routable address. No LAN/WAN distinction in the design: every
consumer is one entry in the subscriber list.

### 4a. From another host on the LAN

Point the consumer at the hub host's IP (or DNS name — see 3b) instead of
loopback:

```
export IC7760_HUB=192.168.10.5:9999
export IC7760_TOKEN=mysecret
gqrx
```

or `./tools/iqnet -S 192.168.10.5:9999 -t mysecret -d /tmp/cap.iq`.

### 4b. Remote site over the internet

The transport is a single **UDP** port — the one given to `-l`. That is all
that needs to be reachable.

- **Protocol/port:** UDP, the `-l` port (e.g. 9999). One port, control and I/Q
  multiplexed on it.
- **Firewall:** allow inbound UDP on that port to the hub host. Nothing else.
- **NAT:** survives NAT without port-forwarding gymnastics on the client side.
  The client's SUBSCRIBE punches the mapping, and the hub streams I/Q back
  through the **same** mapping the client opened — so a client behind NAT
  reaches a hub on a routable address with only the hub-side port open. If the
  **hub** itself is behind NAT, forward the UDP port to the hub host.
- **ACLs:** restrict the source ranges allowed to reach the UDP port to known
  remote sites; the token is a gate, not an access-control boundary.

Bandwidth: ~59 Mbit/s per full-rate subscriber. Gbit egress comfortably serves
the subscriber cap.

### 4c. SoapyRemote bridge (clients that can't speak the hub UDP)

Sections 4a/4b assume the consumer runs the `ic7760net` module itself and
points it at the hub. A client that only speaks **SoapyRemote** (e.g. an
SDRangel build with just the remote input) instead reaches the hub through a
stock `SoapySDRServer` running on the rig host. The chain is:

```
hub --UDP--> ic7760net module --> SoapySDRServer --SoapyRemote--> remote client
```

The server box loads `ic7760net` as a normal Soapy device and re-exports it.

**Packages (Tumbleweed):**

- `soapy-remote-server` — the `SoapySDRServer` daemon (rig host).
- `soapysdr0.8-3-module-remote` — the `driver=remote` *client* module. Needed
  on every box that *connects* (and inside the client app on other platforms).
  The package name tracks the Soapy ABI (`modules0.8-3`); match it to
  `SoapySDRUtil --info`.

**Run the server** — bind the explicit IPv4 address, not bare `--bind`. Bare
`--bind` has historically listened on IPv6 only, which an IPv4-only network
cannot reach, and an explicit bind also stops `127.0.0.1` from working, so use
the LAN address consistently on both ends:

```
SoapySDRServer --bind=192.168.1.172:55132
```

**Connect**, steering the server to the net module — a bare `driver=remote`
makes the server enumerate and grab the **USB** module (`ftdev_open libusb -6`,
same trap as 3d). Forward the net args with the `remote:` prefix:

```
SoapySDRUtil --probe="driver=remote,remote=tcp://192.168.1.172:55132,\
remote:driver=ic7760net,hub=127.0.0.1:9999,token=mysecret"
```

**GUI clients** (GQRX, SDRangel) generally will not pass the nested
`remote:driver=` through their device-string box; they enumerate and pick a
device. As in 3b, export the hub env on the **server** so `ic7760net`
advertises and is the device the server offers:

```
export IC7760_HUB=127.0.0.1:9999 IC7760_TOKEN=mysecret   # before SoapySDRServer
```

**Stream transport.** The SoapyRemote RPC is TCP/55132, but the samples default
to a separate **UDP** flow (`remote:prot=udp`) on a negotiated port — a second
flow any VPN/ACL must also pass. To force everything down the one TCP
connection (SSH/VPN-friendly) use `remote:prot=tcp`; note TCP may not keep up
with the full 1.92 MSps stream over a constrained link. `remote:window` (kernel
socket buffer, ~44 MB default) is the knob if UDP shows overflow drops.

This bridge is only for clients that cannot run `ic7760net` directly. A Linux
viewer should use the native path (4a) — fewer moving parts, no server.

---

## 5. Subscriber model and caps

- **External cap:** 8 subscribers. Bounds send-loop syscall load, not bandwidth.
- **Per-IP:** 1 slot per source IP. Two machines behind the same public IP —
  the second is rejected (`dup-ip`). Acceptable for personal use.
- **Keepalive:** clients send every 5 s; a subscriber unheard for 15 s
  (3 missed) is dropped and its slot freed. No notification.
- **Token gate:** stops the open internet. Does not stop a holder resharing the
  token — fine for personal use.

Reject reasons a denied client may see: `bad-token`, `full`, `dup-ip`,
`bad-version`, `unknown-resubscribe` (hub restarted — client re-subscribes).

---

## 6. Limitations (by design)

- **Tuning is at the rig only.** The hub owns the rig; `soapy-net` exposes
  frequency and band as **read-only**. GQRX's tuning control does nothing (it
  logs `tuning is owned by the hub`). Change frequency, mode, and band on the
  IC-7760 itself. Consumers see the new centre on the next frame and re-label.
- **Sample rate is fixed** at 1.92 MSps. `soapy-net` reports it and ignores
  attempts to change it (`sample rate is fixed by the hub`).
- **One band at a time.** A single USB claim delivers MAIN *or* SUB, chosen at
  hub start (`-s`). Switching bands means restarting the hub on the other band.
- **No tuning feedback loop to remote clients.** Remote operators view; they do
  not control. Control stays local to the rig site.

---

## 7. Quick reference

| Action | Command |
|---|---|
| Start hub (SUB, port 9999) | `./hub -l 9999 -t mysecret -s` |
| Owner/framing self-test | `./hub -c -n 10` |
| Loopback capture | `./tools/iqnet -S 127.0.0.1:9999 -t mysecret -n 20000 -d /tmp/cap.iq` |
| Spectrum check | `./tools/iqcheck /tmp/cap.iq 65536 20` |
| List Soapy devices | `SoapySDRUtil --find` |
| Probe module | `SoapySDRUtil --probe="driver=ic7760net,hub=HOST:9999,token=mysecret"` |
| GQRX env | `export IC7760_HUB=HOST:9999 IC7760_TOKEN=mysecret` |
| SoapyRemote server | `SoapySDRServer --bind=192.168.1.172:55132` |
| SoapyRemote probe | `SoapySDRUtil --probe="driver=remote,remote=tcp://HOST:55132,remote:driver=ic7760net,hub=127.0.0.1:9999,token=mysecret"` |

Client packages for the bridge: `soapy-remote-server` (daemon) and
`soapysdr0.8-3-module-remote` (the `driver=remote` client module).

Firewall, one line: **open inbound UDP on the `-l` port to the hub host.**
