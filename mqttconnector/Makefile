CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt -lm

all: mqttconnector

mqttconnector: src/mqttconnector.c src/webapi.c
	$(CC) $(CFLAGS) -o $@ src/mqttconnector.c src/webapi.c $(LDFLAGS)

clean:
	rm -f mqttconnector

.PHONY: all clean
