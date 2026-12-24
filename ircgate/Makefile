CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: ircgate

ircgate: src/ircgate.c src/ax25.c src/ax25.h
	$(CC) $(CFLAGS) -o $@ src/ircgate.c src/ax25.c $(LDFLAGS)

clean:
	rm -f ircgate

.PHONY: all clean
