CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt -lm

SRC = src/main.c src/config.c src/packet.c src/cache.c src/router.c src/net.c src/web.c src/cli.c src/monitor.c
OBJ = $(SRC:.c=.o)

all: datarouter

datarouter: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS)

%.o: %.c src/datarouter.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f datarouter $(OBJ)

.PHONY: all clean
