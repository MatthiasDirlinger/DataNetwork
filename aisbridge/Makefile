CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: aisbridge

aisbridge: src/aisbridge.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/aisbridge.c src/webapi.c $(LDFLAGS)

clean:
	rm -f aisbridge

.PHONY: all clean
