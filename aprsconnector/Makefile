CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt -lm

all: aprsconnector

aprsconnector: src/aprsconnector.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/aprsconnector.c src/webapi.c $(LDFLAGS)

clean:
	rm -f aprsconnector

.PHONY: all clean
