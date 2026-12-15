# rdp/Makefile: the RDP server, its services and its tools, built for the
# Linux host with the host's compiler, into build/rdp/.
#
# Usage: make -C rdp [all|capture|clean]
#
# `capture` builds the capture interface's library, librdpcapture.a, and
# rdp-capdump, which need nothing but the C library. The server links the
# pinned FreeRDP that vendor/freerdp/ builds.

COMPONENT = rdp
BUILDROOT = $(TOP)/build
include ../mk/build.mk
include ../mk/deps.mk

CC ?= cc
CFLAGS = -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
         -Wformat-security -Werror=implicit-function-declaration $(DEPFLAGS) -I capture

CAPTURE_SRC = capture/memory.c capture/registry.c
CAPTURE_OBJ = $(CAPTURE_SRC:%.c=$(BUILD)/%.o)
CAPTURE_LIB = $(BUILD)/librdpcapture.a

OBJECTS = $(CAPTURE_OBJ) $(BUILD)/capture/capdump.o

.PHONY: all capture clean

all: capture

capture: $(CAPTURE_LIB) $(BUILD)/rdp-capdump

$(CAPTURE_LIB): $(CAPTURE_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/rdp-capdump: $(BUILD)/capture/capdump.o $(CAPTURE_LIB)
	$(CC) -o $@ $^

clean:
	rm -rf $(BUILD)

include ../mk/rules.mk
