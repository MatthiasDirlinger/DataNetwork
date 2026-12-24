CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -lrt

all: dmrparrot

dmrparrot: src/dmrparrot.c
	$(CC) $(CFLAGS) -o $@ src/dmrparrot.c $(LDFLAGS)

clean:
	rm -f dmrparrot

.PHONY: all clean
