CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?=

all: hyteraserver

hyteraserver: src/hyteraserver.c
	$(CC) $(CFLAGS) -o $@ src/hyteraserver.c $(LDFLAGS)

clean:
	rm -f hyteraserver

.PHONY: all clean
