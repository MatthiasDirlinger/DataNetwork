CC      ?= cc
CXX     ?= c++
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_GNU_SOURCE
LDFLAGS ?= -pthread -lrt

MBE      = ../third_party/mbevocoder
MBE_LIB  = $(wildcard $(MBE)/build/libmbevocoder.a)

ifeq ($(MBE_LIB),)
DEFS    =
INC     =
LINKER  = $(CC)
LIBS    =
else
DEFS    = -DHAVE_MBEVOCODER
INC     = -I$(MBE)/include -I$(MBE)/build/include
LINKER  = $(CXX)
LIBS    = $(MBE_LIB) -static-libstdc++ -static-libgcc
endif

OBJS = dstardmrbridge.o ambe.o webapi.o

all: dstardmrbridge

%.o: src/%.c
	$(CC) $(CFLAGS) $(DEFS) $(INC) -c $< -o $@

dstardmrbridge: $(OBJS)
	$(LINKER) -o $@ $(OBJS) $(LIBS) $(LDFLAGS)

clean:
	rm -f $(OBJS) dstardmrbridge

.PHONY: all clean
