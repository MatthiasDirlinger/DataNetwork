CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt -lm

all: mqttserver

mqttserver: src/mqttserver.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/mqttserver.c src/webapi.c $(LDFLAGS)

clean:
	rm -f mqttserver

.PHONY: all clean
