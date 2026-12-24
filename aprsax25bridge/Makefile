CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: aprsax25bridge

aprsax25bridge: src/aprsax25bridge.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/aprsax25bridge.c src/webapi.c $(LDFLAGS)

clean:
	rm -f aprsax25bridge

.PHONY: all clean
