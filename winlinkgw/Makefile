CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?=

all: winlinkgw

winlinkgw: src/winlinkgw.c
	$(CC) $(CFLAGS) -o $@ src/winlinkgw.c $(LDFLAGS)

clean:
	rm -f winlinkgw

test: winlinkgw
	python3 tests/smoke_test.py $(CURDIR)/winlinkgw

.PHONY: all clean test
