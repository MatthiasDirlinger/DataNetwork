CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: dstarconnector

dstarconnector: src/dstarconnector.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/dstarconnector.c src/webapi.c $(LDFLAGS)

clean:
	rm -f dstarconnector

.PHONY: all clean
