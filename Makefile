CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
CFLAGS  += $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
LDLIBS  := $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0) -lpthread

OBJ = src/ftdev.o src/civ.o main.o

all: ic7760iq tools/ftprobe tools/iqcheck

ic7760iq: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c src/ftdev.h src/civ.h src/ring.h
	$(CC) $(CFLAGS) -c -o $@ $<

main.o: main.c src/ftdev.h src/civ.h src/ring.h
	$(CC) $(CFLAGS) -c -o $@ $<

tools/ftprobe: tools/ftprobe.c
	$(CC) $(CFLAGS) -o $@ $< $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0)

tools/iqcheck: tools/iqcheck.c
	$(CC) $(CFLAGS) -o $@ $< -lm

clean:
	rm -f ic7760iq $(OBJ) tools/ftprobe tools/iqcheck

.PHONY: all clean
