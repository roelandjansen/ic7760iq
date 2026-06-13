CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
LDLIBS  := $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0)
CFLAGS  += $(shell pkg-config --cflags libusb-1.0 2>/dev/null)

all: ic7760iq ftprobe iqread iqcheck

ic7760iq: ic7760iq.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

ftprobe: ftprobe.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

iqread: iqread.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

iqcheck: iqcheck.c
	$(CC) $(CFLAGS) -o $@ $< -lm

clean:
	rm -f ic7760iq ftprobe iqread iqcheck

.PHONY: all clean
