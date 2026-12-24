CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt -lm

all: dapnetconnector

dapnetconnector: src/dapnetconnector.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/dapnetconnector.c src/webapi.c $(LDFLAGS)

clean:
	rm -f dapnetconnector

.PHONY: all clean
