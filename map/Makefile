CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
# -lrt: clock_gettime braucht auf aelteren glibc-Versionen librt
LDFLAGS ?= -lm -pthread -lrt

all: map

map: src/map.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/map.c src/webapi.c $(LDFLAGS)

clean:
	rm -f map

.PHONY: all clean
