CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: dstarsserver

dstarsserver: src/dstarsserver.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/dstarsserver.c src/webapi.c $(LDFLAGS)

clean:
	rm -f dstarsserver

.PHONY: all clean
