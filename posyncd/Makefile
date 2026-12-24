CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lm -lrt -static

all: posyncd

posyncd: src/posyncd.c src/lzhuf.c
	$(CC) $(CFLAGS) -o $@ src/posyncd.c src/lzhuf.c $(LDFLAGS)

clean:
	rm -f posyncd

.PHONY: all clean
