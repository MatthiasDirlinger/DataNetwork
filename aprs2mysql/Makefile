CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -static

all: aprs2mysql

aprs2mysql: src/aprs2mysql.c
	$(CC) $(CFLAGS) -o $@ src/aprs2mysql.c $(LDFLAGS)

clean:
	rm -f aprs2mysql

.PHONY: all clean
