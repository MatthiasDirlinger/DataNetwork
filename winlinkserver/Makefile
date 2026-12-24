CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lm -lrt

all: winlinkserver

winlinkserver: src/winlinkserver.c src/webapi.c src/lzhuf.c src/ax25.c
	$(CC) $(CFLAGS) -o $@ src/winlinkserver.c src/webapi.c src/lzhuf.c src/ax25.c $(LDFLAGS)

clean:
	rm -f winlinkserver

.PHONY: all clean
