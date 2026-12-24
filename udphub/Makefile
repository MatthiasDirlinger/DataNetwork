CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: udphub

udphub: src/udphub.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/udphub.c src/webapi.c $(LDFLAGS)

clean:
	rm -f udphub

.PHONY: all clean
