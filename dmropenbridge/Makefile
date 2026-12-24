CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: dmropenbridge obpstub

dmropenbridge: src/dmropenbridge.c src/sha1.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/dmropenbridge.c src/sha1.c src/webapi.c $(LDFLAGS)

obpstub: src/obpstub.c src/sha1.c
	$(CC) $(CFLAGS) -o $@ src/obpstub.c src/sha1.c

clean:
	rm -f dmropenbridge obpstub

.PHONY: all clean
