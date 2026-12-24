CC      ?= cc
CXX     ?= c++
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
MBE      = ../third_party/mbevocoder
MBE_LIB  = $(MBE)/build/libmbevocoder.a

all: dstarcall dstarrecv dsdecode

dstarcall: src/dstarcall.c $(MBE_LIB)
	$(CC) $(CFLAGS) -I$(MBE)/include -I$(MBE)/build/include -c $< -o $@.o
	$(CXX) -o $@ $@.o $(MBE_LIB) -static-libstdc++ -static-libgcc -lm

dstarrecv: src/dstarrecv.c $(MBE_LIB)
	$(CC) $(CFLAGS) -I$(MBE)/include -I$(MBE)/build/include -c $< -o $@.o
	$(CXX) -o $@ $@.o $(MBE_LIB) -static-libstdc++ -static-libgcc -lm

# statisch fuer den Zielserver (Debian 9, aeltere glibc)
static: src/dstarrecv.c src/dstarcall.c $(MBE_LIB)
	$(CC) $(CFLAGS) -I$(MBE)/include -I$(MBE)/build/include -c src/dstarrecv.c -o /tmp/recv_static.o
	$(CXX) -static -o dstarrecv.static /tmp/recv_static.o $(MBE_LIB) -lm -pthread
	$(CC) $(CFLAGS) -I$(MBE)/include -I$(MBE)/build/include -c src/dstarcall.c -o /tmp/call_static.o
	$(CXX) -static -o dstarcall.static /tmp/call_static.o $(MBE_LIB) -lm -pthread

dsdecode: src/dsdecode.c $(MBE_LIB)
	$(CC) $(CFLAGS) -I$(MBE)/include -I$(MBE)/build/include -c $< -o $@.o
	$(CXX) -o $@ $@.o $(MBE_LIB) -static-libstdc++ -static-libgcc -lm

clean:
	rm -f dstarcall dstarcall.o dstarrecv dstarrecv.o dsdecode dsdecode.o dstarrecv.static dstarcall.static

.PHONY: all clean
