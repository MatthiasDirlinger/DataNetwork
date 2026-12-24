CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -lrt

all: ax25bridge

ax25bridge: src/ax25bridge.c
	$(CC) $(CFLAGS) -o $@ src/ax25bridge.c $(LDFLAGS)

clean:
	rm -f ax25bridge

.PHONY: all clean
