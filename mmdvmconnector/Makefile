CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt -lm

all: mmdvmconnector

mmdvmconnector: src/mmdvmconnector.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/mmdvmconnector.c src/webapi.c $(LDFLAGS)

clean:
	rm -f mmdvmconnector

.PHONY: all clean
