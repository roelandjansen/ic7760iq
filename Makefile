# SPDX-License-Identifier: GPL-3.0-or-later
# IC-7760 I/Q Linux driver

CC      ?= cc
CXX     ?= c++
CFLAGS  ?= -O2 -Wall -Wextra
CFLAGS  += $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
LDLIBS  := $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0) -lpthread

PKG     := ic7760iq
VERSION := 0.3.0

#
# Install layout. Binaries go to $(DESTDIR)$(PREFIX)/bin (default
# /usr/local/bin); the SoapySDR modules go to the ABI module dir instead
# (see install-soapy / install-soapy-net) — a .so under bin/ is never found
# by the Soapy loader. `make install` runs no privilege escalation: invoke it
# with whatever rights the target prefix needs.
#
PREFIX  ?= /usr/local
BINDIR  := $(PREFIX)/bin
WEBDIR  := $(PREFIX)/share/websdr/web
INSTALL ?= install

# Every executable produced by the default build. Deferred (=) so $(HUB),
# defined further down, resolves at use time rather than empty here.
BIN_PROGS = $(PKG) $(HUB) $(WEBSDR) tools/ftprobe tools/iqcheck tools/iqnet
# Unversioned tarball name (snapshot for review); VERSION is stamped inside.
DISTNAME := $(PKG)

OBJ = src/ftdev.o src/civ.o main.o

#
# Network hub (built by default — needs only sockets + the shared transport,
# NO SoapySDR). Reuses the static src/ftdev.o and src/civ.o producer objects;
# adds the wire framing (net/src/iq_frame.o) and the daemon (net/src/hub.o).
# net/ sources need both the net headers and src/ (they pull ftdev.h/civ.h).
#

HUB        := hub
NET_CFLAGS := -Inet/include -Isrc
HUB_OBJ    := net/src/hub.o net/src/iq_frame.o net/src/subs.o net/src/netutil.o src/ftdev.o src/civ.o

#
# websdr-server (built by default — same "sockets + shared transport, NO
# SoapySDR" shape as HUB, but on the *subscriber* side: reuses net/src's
# rxclient (the same client soapy-net links) instead of the hub's fan-out.
# No libusb: a viewer/websdr box builds this without ever touching the rig.
#

WEBSDR        := websdr-server
WEBSDR_CFLAGS := -Inet/include -Iwebsdr/include
WEBSDR_LIBS   := -lpthread -lm
WEBSDR_OBJ    := websdr/src/websdr_main.o websdr/src/iqbus.o websdr/src/ws.o \
                  websdr/src/control.o websdr/src/client.o \
                  websdr/src/dsp_nco.o websdr/src/dsp_filter.o \
                  websdr/src/demod.o websdr/src/agc.o websdr/src/meter.o \
                  websdr/src/waterfall.o \
                  net/src/rxclient.o net/src/iq_frame.o net/src/netutil.o

#
# SoapySDR module (built by `make soapy`, not part of the default `all`,
# since it needs SoapySDR-devel which the base driver does not).
#
# Plain cc/c++ rule, no cmake: flags come from pkg-config SoapySDR, the C++
# module reuses the already-built src/ftdev.o and src/civ.o, and the C ring
# shim is compiled as C (ring.h uses C11 _Atomic, which is not valid C++).
#

SOAPY_MOD   := soapy/libSoapyIC7760IQ.so
SOAPY_CXXFLAGS := $(shell pkg-config --cflags SoapySDR 2>/dev/null) -Isrc
SOAPY_LIBS  := $(shell pkg-config --libs SoapySDR 2>/dev/null) \
               $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0) -lpthread

# Build the module as part of `all` when SoapySDR-devel is present; otherwise
# `all` builds just the driver + tools (and `make soapy` reports it's missing).
SOAPY_PRESENT := $(shell pkg-config --exists SoapySDR 2>/dev/null && echo yes)
ifeq ($(SOAPY_PRESENT),yes)
SOAPY_ALL := $(SOAPY_MOD) $(SOAPYNET_MOD)
endif

#
# soapy-net: the network counterpart module. Subscribes to a listen-mode hub
# (hub -l) and presents the I/Q to Soapy apps. Links the C hub client
# (rxclient) + shared framing + pthread + SoapySDR. NO libusb, NO rig drivers:
# a viewer box builds only this. Almost the inverse dependency set of the
# direct module.
#
SOAPYNET_MOD     := soapy-net/libSoapyIC7760Net.so
SOAPYNET_CXXFLAGS := $(shell pkg-config --cflags SoapySDR 2>/dev/null) -Inet/include
SOAPYNET_LIBS    := $(shell pkg-config --libs SoapySDR 2>/dev/null) -lpthread

# Install dir. SoapySDRUtil reports the module search paths (the dir need not
# exist yet); take the first system path, skipping /usr/local. The trailing dir
# is the SoapySDR ABI string (e.g. modules0.8-3), not a hardcoded version.
SOAPY_MODDIR := $(shell SoapySDRUtil --info 2>/dev/null \
                | awk '/Search path/ && !/\/usr\/local\// {print $$3; exit}')
# Fallback if SoapySDRUtil is unavailable: build the path from libdir + ABI.
ifeq ($(SOAPY_MODDIR),)
SOAPY_ABI := $(shell pkg-config --variable=ABI_VERSION SoapySDR 2>/dev/null)
SOAPY_LIBDIR := $(shell pkg-config --variable=libdir SoapySDR 2>/dev/null)
SOAPY_MODDIR := $(SOAPY_LIBDIR)/SoapySDR/modules$(SOAPY_ABI)
endif

# Files that go into a source distribution tarball.
DIST_FILES = \
	README.md ic7760iq-buildplan.md LICENSE.txt Makefile .gitignore \
	main.c \
	src/ftdev.c src/ftdev.h src/civ.c src/civ.h src/ring.h \
	tools/ftprobe.c tools/iqcheck.c tools/iqnet.c \
	soapy/SoapyIC7760IQ.cpp soapy/ring_shim.c soapy/ring_shim.h \
	net/include/iq_wire.h net/include/iq_frame.h net/include/subs.h \
	net/include/rxclient.h net/include/netutil.h \
	net/src/iq_frame.c net/src/subs.c net/src/hub.c net/src/rxclient.c \
	net/src/netutil.c \
	soapy-net/SoapyIC7760Net.cpp \
	net/hub-operator-guide.md \
	websdr-buildplan.md \
	websdr/include/iqbus.h websdr/include/dsp.h websdr/include/demod.h \
	websdr/include/agc.h websdr/include/meter.h websdr/include/waterfall.h \
	websdr/include/control.h websdr/include/downlink.h websdr/include/ws.h \
	websdr/include/client.h \
	websdr/src/websdr_main.c websdr/src/iqbus.c websdr/src/ws.c \
	websdr/src/control.c websdr/src/client.c websdr/src/dsp_nco.c \
	websdr/src/dsp_filter.c websdr/src/demod.c websdr/src/agc.c \
	websdr/src/meter.c websdr/src/waterfall.c \
	websdr/web/index.html websdr/web/app.js websdr/web/style.css \
	websdr/web/pcm-worklet.js \
	websdr/test/halfband_check.c \
	websdr/test/ssb_check.c \
	websdr/test/agc_meter_check.c \
	websdr/test/waterfall_check.c \
	websdr/test/resample_check.c \
	websdr/nginx/websdr.conf \
	websdr/systemd/websdr-server.service

all: $(PKG) $(HUB) $(WEBSDR) tools/ftprobe tools/iqcheck tools/iqnet $(SOAPY_ALL)

$(PKG): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c src/ftdev.h src/civ.h src/ring.h
	$(CC) $(CFLAGS) -c -o $@ $<

main.o: main.c src/ftdev.h src/civ.h src/ring.h
	$(CC) $(CFLAGS) -c -o $@ $<

#
# Network hub objects + link. The framing unit depends only on the net headers;
# the daemon also pulls the producer headers from src/. The hub links the same
# static producer objects as the driver, plus libusb/pthread (the producer needs
# them) — but no SoapySDR.
#

net/src/iq_frame.o: net/src/iq_frame.c net/include/iq_frame.h net/include/iq_wire.h
	$(CC) $(CFLAGS) $(NET_CFLAGS) -c -o $@ $<

net/src/netutil.o: net/src/netutil.c net/include/netutil.h
	$(CC) $(CFLAGS) $(NET_CFLAGS) -c -o $@ $<

net/src/subs.o: net/src/subs.c net/include/subs.h
	$(CC) $(CFLAGS) $(NET_CFLAGS) -c -o $@ $<

# Static (non-PIC) rxclient, for websdr-server. soapy-net links a separate
# PIC copy (soapy-net/rxclient.pic.o) for its .so; this is the plain object
# for a regular executable.
net/src/rxclient.o: net/src/rxclient.c net/include/rxclient.h \
                     net/include/iq_frame.h net/include/iq_wire.h src/ring.h
	$(CC) $(CFLAGS) $(NET_CFLAGS) -c -o $@ $<

net/src/hub.o: net/src/hub.c net/include/iq_frame.h net/include/iq_wire.h \
               net/include/subs.h src/ftdev.h src/civ.h src/ring.h
	$(CC) $(CFLAGS) $(NET_CFLAGS) -c -o $@ $<

$(HUB): $(HUB_OBJ)
	$(CC) $(CFLAGS) -o $@ $(HUB_OBJ) $(LDLIBS)

#
# websdr-server objects. All websdr/src/*.c depend on their own headers plus
# whichever of net/include (rxclient/iq_wire) or src/ (none directly -- the
# daemon never touches ftdev/civ) they include; a single pattern rule with
# the combined include path covers every unit here.
#
websdr/src/%.o: websdr/src/%.c
	$(CC) $(CFLAGS) $(WEBSDR_CFLAGS) -c -o $@ $<

$(WEBSDR): $(WEBSDR_OBJ)
	$(CC) $(CFLAGS) -o $@ $(WEBSDR_OBJ) $(WEBSDR_LIBS)

tools/ftprobe: tools/ftprobe.c
	$(CC) $(CFLAGS) -o $@ $< $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0)

tools/iqcheck: tools/iqcheck.c
	$(CC) $(CFLAGS) -o $@ $< -lm

#
# iqnet — hub verification listener. No libusb/libm; links only the shared
# framing helper. Needs the net headers.
#
tools/iqnet: tools/iqnet.c net/src/iq_frame.o net/src/netutil.o net/include/iq_frame.h net/include/iq_wire.h net/include/netutil.h
	$(CC) $(CFLAGS) $(NET_CFLAGS) -o $@ tools/iqnet.c net/src/iq_frame.o net/src/netutil.o

#
# Soapy module. -fPIC on the reused C objects is required for the shared lib;
# build dedicated PIC copies so the static driver/tools are unaffected.
#

soapy/ftdev.pic.o: src/ftdev.c src/ftdev.h src/civ.h src/ring.h
	$(CC) $(CFLAGS) -fPIC -c -o $@ $<

soapy/civ.pic.o: src/civ.c src/civ.h src/ftdev.h
	$(CC) $(CFLAGS) -fPIC -c -o $@ $<

soapy/ring_shim.pic.o: soapy/ring_shim.c src/ring.h
	$(CC) $(CFLAGS) -fPIC -Isrc -c -o $@ $<

soapy/module.pic.o: soapy/SoapyIC7760IQ.cpp soapy/ring_shim.h src/ftdev.h src/civ.h
	$(CXX) -O2 -Wall -fPIC $(SOAPY_CXXFLAGS) -c -o $@ $<

$(SOAPY_MOD): soapy/module.pic.o soapy/ring_shim.pic.o soapy/ftdev.pic.o soapy/civ.pic.o
	$(CXX) -shared -o $@ $^ $(SOAPY_LIBS)

soapy:
	@pkg-config --exists SoapySDR 2>/dev/null || { \
		echo "SoapySDR development files not found (install soapy-sdr-devel)"; exit 1; }
	@$(MAKE) $(SOAPY_MOD)

install-soapy:
	@test -f "$(SOAPY_MOD)" || { \
		echo "$(SOAPY_MOD) not built; run 'make soapy' first (unprivileged)"; \
		exit 1; }
	@test -n "$(SOAPY_MODDIR)" || { echo "SoapySDR not found via pkg-config"; exit 1; }
	install -d "$(SOAPY_MODDIR)"
	install -m 0755 $(SOAPY_MOD) "$(SOAPY_MODDIR)/"
	@echo "installed $(SOAPY_MOD) -> $(SOAPY_MODDIR)"

#
# soapy-net module: PIC copies of rxclient + iq_frame (so the static hub/tools
# objects are unaffected), linked with the C++ shim. No libusb.
#

soapy-net/rxclient.pic.o: net/src/rxclient.c net/include/rxclient.h \
                          net/include/iq_frame.h net/include/iq_wire.h src/ring.h
	$(CC) $(CFLAGS) -fPIC -Inet/include -Isrc -c -o $@ $<

soapy-net/iq_frame.pic.o: net/src/iq_frame.c net/include/iq_frame.h net/include/iq_wire.h
	$(CC) $(CFLAGS) -fPIC -Inet/include -c -o $@ $<

soapy-net/netutil.pic.o: net/src/netutil.c net/include/netutil.h
	$(CC) $(CFLAGS) -fPIC -Inet/include -c -o $@ $<

soapy-net/module.pic.o: soapy-net/SoapyIC7760Net.cpp net/include/rxclient.h \
                        net/include/iq_wire.h
	$(CXX) -O2 -Wall -fPIC $(SOAPYNET_CXXFLAGS) -c -o $@ $<

$(SOAPYNET_MOD): soapy-net/module.pic.o soapy-net/rxclient.pic.o soapy-net/iq_frame.pic.o soapy-net/netutil.pic.o
	$(CXX) -shared -o $@ $^ $(SOAPYNET_LIBS)

soapy-net:
	@pkg-config --exists SoapySDR 2>/dev/null || { \
		echo "SoapySDR development files not found (install soapy-sdr-devel)"; exit 1; }
	@$(MAKE) $(SOAPYNET_MOD)

install-soapy-net:
	@test -f "$(SOAPYNET_MOD)" || { \
		echo "$(SOAPYNET_MOD) not built; run 'make soapy-net' first (unprivileged)"; \
		exit 1; }
	@test -n "$(SOAPY_MODDIR)" || { echo "SoapySDR not found via pkg-config"; exit 1; }
	install -d "$(SOAPY_MODDIR)"
	install -m 0755 $(SOAPYNET_MOD) "$(SOAPY_MODDIR)/"
	@echo "installed $(SOAPYNET_MOD) -> $(SOAPY_MODDIR)"

#
# Install all executables to $(DESTDIR)$(BINDIR) (default /usr/local/bin).
# The SoapySDR modules are NOT binaries and must land in the ABI module dir,
# so they are delegated to install-soapy / install-soapy-net — but only when
# they have actually been built, so a viewer/driver-only box installs cleanly
# without them. Runs no sudo: invoke with rights the prefix needs.
#
install: $(BIN_PROGS)
	$(INSTALL) -d "$(DESTDIR)$(BINDIR)"
	$(INSTALL) -m 0755 $(BIN_PROGS) "$(DESTDIR)$(BINDIR)/"
	@echo "installed: $(BIN_PROGS) -> $(DESTDIR)$(BINDIR)"
	@test -f "$(SOAPY_MOD)"    && $(MAKE) install-soapy     || true
	@test -f "$(SOAPYNET_MOD)" && $(MAKE) install-soapy-net || true
	$(MAKE) install-web

#
# websdr's static browser client (index.html/app.js/pcm-worklet.js/style.css)
# -- $(DESTDIR)$(WEBDIR), matching the `root` directive in
# websdr/nginx/websdr.conf's example vhost. Folded into `install` above;
# also callable standalone for a web-assets-only refresh.
#
install-web:
	$(INSTALL) -d "$(DESTDIR)$(WEBDIR)"
	$(INSTALL) -m 0644 websdr/web/index.html websdr/web/app.js \
		websdr/web/pcm-worklet.js websdr/web/style.css "$(DESTDIR)$(WEBDIR)/"
	@echo "installed: websdr/web/* -> $(DESTDIR)$(WEBDIR)"

#
# Reverse `install`. Removes the binaries from $(BINDIR), the modules from
# the Soapy ABI dir if present, and the web assets from $(WEBDIR). Leaves
# the (possibly shared) directories.
#
uninstall:
	rm -f $(addprefix $(DESTDIR)$(BINDIR)/,$(notdir $(BIN_PROGS)))
	@echo "uninstalled binaries from $(DESTDIR)$(BINDIR)"
	@test -n "$(SOAPY_MODDIR)" && { rm -f \
		"$(SOAPY_MODDIR)/$(notdir $(SOAPY_MOD))" \
		"$(SOAPY_MODDIR)/$(notdir $(SOAPYNET_MOD))"; \
		echo "removed any modules from $(SOAPY_MODDIR)"; } || true
	rm -f "$(DESTDIR)$(WEBDIR)"/index.html "$(DESTDIR)$(WEBDIR)"/app.js \
		"$(DESTDIR)$(WEBDIR)"/pcm-worklet.js "$(DESTDIR)$(WEBDIR)"/style.css
	@echo "removed web assets from $(DESTDIR)$(WEBDIR)"


dist: $(DIST_FILES)
	@rm -rf $(DISTNAME)
	@mkdir -p $(DISTNAME)/src $(DISTNAME)/tools $(DISTNAME)/soapy \
	          $(DISTNAME)/soapy-net \
	          $(DISTNAME)/net/include $(DISTNAME)/net/src \
	          $(DISTNAME)/websdr/include $(DISTNAME)/websdr/src \
	          $(DISTNAME)/websdr/web $(DISTNAME)/websdr/nginx \
	          $(DISTNAME)/websdr/systemd \
	          $(DISTNAME)/websdr/test
	@for f in $(DIST_FILES); do \
		mkdir -p $(DISTNAME)/`dirname $$f`; \
		cp $$f $(DISTNAME)/$$f; \
	done
	@if [ -f LICENSE ]; then cp LICENSE $(DISTNAME)/LICENSE; fi
	tar czf $(DISTNAME).tar.gz $(DISTNAME)
	@rm -rf $(DISTNAME)
	@echo "created $(DISTNAME).tar.gz"

clean:
	rm -f $(PKG) $(OBJ) $(HUB) $(HUB_OBJ) $(WEBSDR) $(WEBSDR_OBJ) tools/ftprobe tools/iqcheck tools/iqnet
	rm -f $(SOAPY_MOD) soapy/*.pic.o
	rm -f $(SOAPYNET_MOD) soapy-net/*.pic.o
	rm -f core core.*
	rm -f *.tar.gz
	rm -rf $(DISTNAME)

.PHONY: all soapy install-soapy soapy-net install-soapy-net install uninstall dist clean
