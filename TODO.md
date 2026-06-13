# ic7760iq — TODO

Status: M0 + M2 + M3 complete. I/Q streams at full rate (1.92 Msps),
verified real and correctly oriented, soak-tested zero-drop/zero-error.

## Next: M4 — SoapySDR module
Mostly glue over the ftdev/civ library API:
- [ ] `SoapySDR::Device` subclass; register as a Soapy device factory.
- [ ] `activateStream`   -> `ftdev_open` + `ftdev_start(ring)`
- [ ] `readStream`       -> `ring_read` (format CS16, native 1.92 Msps)
- [ ] `deactivateStream` -> `ftdev_stop` + `civ_iq_output(0)`
- [ ] `setFrequency`     -> `civ_set_freq` (cmd 25)
- [ ] channel/band select -> `1A 0B 01/02` (MAIN/SUB)
- [ ] (optional) gain/atten/preamp -> `14 02` / `11` / `16`
- [ ] Test: GQRX / SDR++ / CubicSDR open the device, tune, waterfall.

## M3 follow-ups (non-blocking)
- [ ] Multi-hour soak to catch rare/long-period issues.
- [ ] Genuine SuperSpeed link for margin (functionally fine at 480M now;
      host Bus 001 is 480M-only — use a Bus 002/004 port, no USB-2 hub).
- [ ] Tune XFER_COUNT / xfer_size and ring size under sustained load.

## Build / packaging
- [ ] `make install` target (binary + Soapy module path).
- [ ] Fetch real GPLv3 text into LICENSE (curl from gnu.org); LICENSE.txt
      currently holds the SPDX line + fetch instruction.
- [ ] Flatten archive/archive/ nesting.
- [ ] .gitignore already excludes *.iq / *.o / binaries / *.tar.gz.

## Possible later
- [ ] Read full rig scope-waveform (CI-V `27`-series) over the CONTROL port
      (/dev/IC7760A), separate from the I/Q bridge — needs the full IC-7760
      CI-V reference manual to confirm command set. Lower-res than the
      I/Q-derived waterfall; only worth it to mirror the rig's own display.
- [ ] Probe whether the bridge CI-V accepts the full command set or only the
      I/Q-port subset documented in the I/Q reference guide.
- [ ] I/Q swap is NOT needed (sideband verified correct, ~75 dB image rej).
