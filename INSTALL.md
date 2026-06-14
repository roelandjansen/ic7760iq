# ic7760iq — install

IC-7760 I/Q over USB on Linux: the libusb driver/tools plus an optional
SoapySDR module that exposes the rig as `driver=ic7760iq` to GQRX, SDR++,
SDRangel and GNU Radio. Confirmed end to end on openSUSE Tumbleweed: the I/Q
streams into GQRX as a live waterfall and demodulates SSB correctly.

## Dependencies

The base driver needs **libusb-1.0** (+ headers) and a C compiler. The SoapySDR
module additionally needs **SoapySDR** (+ headers) and a C++ compiler.

openSUSE / Tumbleweed:

    zypper in gcc gcc-c++ make pkg-config libusb-1_0-devel soapy-sdr-devel

Debian / Ubuntu:

    apt install build-essential pkg-config libusb-1.0-0-dev libsoapysdr-dev

The SoapySDR CLI tool (`SoapySDRUtil`) is needed for verification and is the
authority on the install path. On SUSE it ships in the **`soapy-sdr`** package
(note: not `soapy-sdr-utils`):

    zypper in soapy-sdr

> **SUSE repos.** `soapy-sdr` and the SDR application stack (GQRX, etc.) may not
> be in the default Tumbleweed repos and can require adding an SDR repo first
> (e.g. an OBS `hardware:sdr` repo) before the packages above resolve. If a
> package is "not found", add the repo with `zypper ar <url>`, refresh, retry.
> (TODO: pin the exact repo URL once confirmed.)

## Build

    make

`make` builds the driver (`ic7760iq`) and tools (`tools/ftprobe`,
`tools/iqcheck`). If SoapySDR development files are present, it **also** builds
the module `soapy/libSoapyIC7760IQ.so` automatically — no separate step. On a
host without SoapySDR, `make` quietly builds just the driver + tools.

To build only the module explicitly (errors clearly if SoapySDR is missing):

    make soapy

## Install the SoapySDR module

    make install-soapy        # as root

The target installs the `.so` into the SoapySDR module directory, resolved from
`SoapySDRUtil --info` at install time so it is correct per distro. The trailing
directory is the SoapySDR **ABI** string, not a package version:

- openSUSE x86-64:  `/usr/lib64/SoapySDR/modules0.8-3`
- Debian/Ubuntu:    `/usr/lib/<triplet>/SoapySDR/modules0.8-3`

The dir need not already exist — detection takes the first system search path
(skipping `/usr/local`) even when SoapySDRUtil marks it `(missing)`, and
`install -d` creates it. Override if needed:

    make install-soapy SOAPY_MODDIR=/usr/lib64/SoapySDR/modules0.8-3

> If `SoapySDRUtil` is not installed, detection falls back to
> `pkg-config --variable=libdir/ABI_VERSION SoapySDR`. Installing `soapy-sdr`
> first gives the authoritative path.

## Verify

Module registered (no hardware needed):

    SoapySDRUtil --check=ic7760iq
    # -> Checking driver 'ic7760iq'... PRESENT

Module search paths (sanity-check the install dir):

    SoapySDRUtil --info | grep 'Search path'

With the rig connected and powered — enumeration:

    SoapySDRUtil --find="driver=ic7760iq"
    # -> Found device 0
    #      band = main
    #      driver = ic7760iq
    #      label = IC-7760 I/Q bridge

Full probe (first real enumeration — opens the device, walks
formats/rates/freq/antenna/gain, briefly activates and tears down the stream):

    SoapySDRUtil --probe="driver=ic7760iq"

A clean probe reports: 1 Rx channel; native CS16 (full-scale 32767) + CF32;
antenna RX; freq range 1.8–54 MHz; 1.92 MSps; 1.66 MHz bandwidth. Gain shows
`[0,0] dB` — a v1 stub, not a fault (real RF gain is a planned follow-up).

Pick the SUB band instead of MAIN with a device arg:

    SoapySDRUtil --probe="driver=ic7760iq,band=sub"

## Live test in GQRX

The fastest end-to-end confidence check. Launch GQRX, select **IC-7760 I/Q
bridge** (or device string `driver=ic7760iq`), accept the auto-filled 1.92 Msps,
click OK, then press play. A scrolling waterfall with real structure (peaks,
strikes) confirms streaming; selecting **USB** demod and hearing intelligible
SSB confirms sideband sense is correct. Tuning in GQRX retunes the rig (the
center frequency drives `civ_set_freq`), giving a working panadapter.

> GQRX's config dialog may show input rate/freq as 0 / n/a *before* play — that
> is cosmetic. The fields populate once the stream activates.

### GQRX libvolk soname mismatch (Tumbleweed)

GQRX (via GNU Radio) hard-depends on VOLK. A GQRX built against `libvolk.so.3.2`
will refuse to install/run against an installed `libvolk3_3` (which provides
`libvolk.so.3.3`). VOLK is ABI-stable across 3.x, so a soname shim works:

    # as root: point the wanted soname at the installed one
    ln -s libvolk.so.3.3 /usr/lib64/libvolk.so.3.2
    ldconfig

Confirm it resolves:

    ldd $(which gqrx) | grep -i volk
    # -> libvolk.so.3.2 => /lib64/libvolk.so.3.2 (found)

> **Caveat:** this symlink is outside the package manager and a future
> `libvolk3_3` update can orphan it. It is a test/stopgap. The durable fix is a
> repo shipping a GQRX built against the installed VOLK 3.3.

## Notes / gotchas

- **USB access.** The bridge enumerates as `0c26:004b`. If `--probe` fails with
  a permission error, add a udev rule granting access (e.g. plugdev group)
  rather than running as root.
- **Native format** is `CS16` (int16 `I I Q Q`); `CF32` is also offered. Sample
  rate is fixed at 1.92 Msps, usable bandwidth ~1.66 MHz, range 1.8–54 MHz.
- **`make clean`** removes the driver, tools, module and PIC objects.
- **CMake is not used.** The top-level `Makefile` is the only build path; any
  stale `soapy/CMakeLists.txt` can be deleted.

## Known v1 stubs (planned follow-ups)

- **Gain** is a fixed `[0,0] dB` element. Real RF gain/atten/preamp
  (CI-V `14 02` / `11` / `16`) is the next hardening step (notably for
  SDRangel, which exercises the gain model hard).
- **Per-element `RF` freq range** prints blank in `--probe`
  (only the channel-wide range is implemented); cosmetic.
- **readStream wait** polls the ring with a 200 µs sleep; fine in GQRX, may be
  worth a condition-variable signal under apps that issue larger reads.
