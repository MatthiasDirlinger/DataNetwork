CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -static

all: aprsbridge

aprsbridge: src/aprsbridge.c
	$(CC) $(CFLAGS) -o $@ src/aprsbridge.c $(LDFLAGS)

clean:
	rm -f aprsbridge

.PHONY: all clean
