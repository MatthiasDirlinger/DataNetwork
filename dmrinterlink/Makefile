CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

all: dmrinterlink

dmrinterlink: src/dmrinterlink.c src/webapi.c src/ambe.c src/ipscvoice.c
	$(CC) $(CFLAGS) -o $@ src/dmrinterlink.c src/webapi.c src/ambe.c src/ipscvoice.c $(LDFLAGS)

clean:
	rm -f dmrinterlink

.PHONY: all clean
