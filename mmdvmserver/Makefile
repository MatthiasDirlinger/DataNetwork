CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: mmdvmserver

mmdvmserver: src/mmdvmserver.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/mmdvmserver.c src/webapi.c $(LDFLAGS)

clean:
	rm -f mmdvmserver

.PHONY: all clean
