# SPDX-License-Identifier: GPL-3.0-or-later
# IC-7760 I/Q Linux driver

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
CFLAGS  += $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
LDLIBS  := $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0) -lpthread

PKG     := ic7760iq
VERSION := 0.3.0
DISTNAME := $(PKG)-$(VERSION)

OBJ = src/ftdev.o src/civ.o main.o

# Files that go into a source distribution tarball.
DIST_FILES = \
	README.md ic7760iq-buildplan.md LICENSE.txt Makefile .gitignore \
	main.c \
	src/ftdev.c src/ftdev.h src/civ.c src/civ.h src/ring.h \
	tools/ftprobe.c tools/iqcheck.c

all: $(PKG) tools/ftprobe tools/iqcheck

$(PKG): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c src/ftdev.h src/civ.h src/ring.h
	$(CC) $(CFLAGS) -c -o $@ $<

main.o: main.c src/ftdev.h src/civ.h src/ring.h
	$(CC) $(CFLAGS) -c -o $@ $<

tools/ftprobe: tools/ftprobe.c
	$(CC) $(CFLAGS) -o $@ $< $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0)

tools/iqcheck: tools/iqcheck.c
	$(CC) $(CFLAGS) -o $@ $< -lm

# Source distribution tarball. Includes LICENSE if it has been fetched.
dist: $(DIST_FILES)
	@rm -rf $(DISTNAME)
	@mkdir -p $(DISTNAME)/src $(DISTNAME)/tools
	@for f in $(DIST_FILES); do \
		mkdir -p $(DISTNAME)/`dirname $$f`; \
		cp $$f $(DISTNAME)/$$f; \
	done
	@if [ -f LICENSE ]; then cp LICENSE $(DISTNAME)/LICENSE; fi
	tar czf $(DISTNAME).tar.gz $(DISTNAME)
	@rm -rf $(DISTNAME)
	@echo "created $(DISTNAME).tar.gz"

clean:
	rm -f $(PKG) $(OBJ) tools/ftprobe tools/iqcheck
	rm -f core core.*
	rm -f *.tar.gz
	rm -rf $(DISTNAME)

.PHONY: all dist clean
