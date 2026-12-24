CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt
LDLIBS  ?= -lm

all: aprsserver

aprsserver: src/aprsserver.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/aprsserver.c src/webapi.c $(LDFLAGS) $(LDLIBS)

clean:
	rm -f aprsserver

.PHONY: all clean
