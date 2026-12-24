CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -lrt

all: ax25conn

ax25conn: src/ax25conn.c
	$(CC) $(CFLAGS) -o $@ src/ax25conn.c $(LDFLAGS)

clean:
	rm -f ax25conn

.PHONY: all clean
