# ic7760iq — install

IC-7760 I/Q over USB on Linux: the libusb driver/tools plus an optional
SoapySDR module that exposes the rig as `driver=ic7760iq` to GQRX, SDR++,
SDRangel and GNU Radio.

## Dependencies

The base driver needs **libusb-1.0** (+ headers) and a C compiler. The SoapySDR
module additionally needs **SoapySDR** (+ headers) and a C++ compiler.

openSUSE / Tumbleweed:

    zypper in gcc gcc-c++ make pkg-config libusb-1_0-devel soapy-sdr-devel

Debian / Ubuntu:

    apt install build-essential pkg-config libusb-1.0-0-dev libsoapysdr-dev

The Soapy CLI tool (`SoapySDRUtil`) is recommended for verification —
`soapy-sdr-utils` (SUSE) / `soapysdr-tools` (Debian).

## Build

    make

`make` builds the driver (`ic7760iq`) and tools (`tools/ftprobe`,
`tools/iqcheck`). If SoapySDR development files are present, it **also** builds
the module `soapy/libSoapyIC7760IQ.so` automatically — no separate step. On a
host without SoapySDR, `make` quietly builds just the driver + tools.

To build only the module explicitly (errors clearly if SoapySDR is missing):

    make soapy

## Install the SoapySDR module

    sudo make install-soapy

The target installs the `.so` into the SoapySDR module directory. The directory
is resolved from `SoapySDRUtil --info` at install time, so it is arch-correct
per distro (e.g. `/usr/lib64/SoapySDR/modules0.8` on SUSE,
`/usr/lib/<triplet>/SoapySDR/modules0.8` on Debian). Override if needed:

    sudo make install-soapy SOAPY_MODDIR=/usr/lib64/SoapySDR/modules0.8

> `modules0.8` is the SoapySDR **ABI** dir, not a package version. Whatever
> `SoapySDRUtil --info` lists is authoritative; the module is built against the
> ABI of the installed devel package, so the two match.

## Verify

Module registered (no hardware needed):

    SoapySDRUtil --check=ic7760iq        # -> Checking driver 'ic7760iq'... PRESENT

Module search paths (sanity-check the install dir):

    SoapySDRUtil --info | grep 'Search path'

With the rig connected — full enumeration / first probe:

    SoapySDRUtil --probe="driver=ic7760iq"

`--probe` opens the device, walks formats/rates/freq range/antenna/gain,
briefly activates the I/Q stream and tears it down. A clean probe means
GQRX / SDR++ / SDRangel will see the device in their dropdown.

Pick the SUB band instead of MAIN with a device arg:

    SoapySDRUtil --probe="driver=ic7760iq,band=sub"

## Notes / gotchas

- **USB access.** The bridge enumerates as `0c26:004b`. If `--probe` fails with
  a permission error, add a udev rule granting access (e.g. plugdev) rather than
  running as root.
- **Native format** is `CS16` (int16 `I I Q Q`); `CF32` is also offered. Sample
  rate is fixed at 1.92 Msps, usable bandwidth ~1.66 MHz.
- **`make clean`** removes the driver, tools, module and PIC objects.
- **CMake is not used.** Any stale `soapy/CMakeLists.txt` can be deleted; the
  top-level `Makefile` is the only build path.
