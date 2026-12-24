CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: dapnetserver

dapnetserver: src/dapnetserver.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/dapnetserver.c src/webapi.c $(LDFLAGS)

clean:
	rm -f dapnetserver

.PHONY: all clean
