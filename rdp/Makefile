# rdp/Makefile: the RDP server, its services and its tools, built for the
# Linux host with the host's compiler, into build/rdp/.
#
# Usage: make -C rdp [all|capture|clean]
#
# `capture` builds the capture interface's library, librdpcapture.a, and
# rdp-capdump, with sources for the installed development libraries.

COMPONENT = rdp
BUILDROOT = $(TOP)/build
include ../mk/build.mk
include ../mk/deps.mk

.DEFAULT_GOAL := all

CC ?= cc
CFLAGS = -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
         -Wformat-security -Werror=implicit-function-declaration $(DEPFLAGS) -I capture -I damage

CAPTURE_SRC = damage/damage.c capture/memory.c capture/registry.c
PKG_CONFIG ?= pkg-config
PIPEWIRE_PKGS = libpipewire-0.3 libdrm
ifeq ($(shell $(PKG_CONFIG) --exists $(PIPEWIRE_PKGS) && echo yes),yes)
CAPTURE_SRC += capture/pipewire.c
CFLAGS += -DRDP_HAVE_PIPEWIRE $(shell $(PKG_CONFIG) --cflags $(PIPEWIRE_PKGS))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PIPEWIRE_PKGS))
endif

WAYLAND_SCANNER ?= wayland-scanner
WAYLAND_XML = capture/wlr-screencopy-unstable-v1.xml
ifeq ($(shell $(PKG_CONFIG) --exists wayland-client && command -v $(WAYLAND_SCANNER)),)
WAYLAND_OBJ =
else
CAPTURE_SRC += capture/wayland.c
WAYLAND_OBJ = $(BUILD)/capture/wlr-screencopy.o
CFLAGS += -DRDP_HAVE_WAYLAND -I$(BUILD)/capture $(shell $(PKG_CONFIG) --cflags wayland-client)
LDLIBS += $(shell $(PKG_CONFIG) --libs wayland-client)

$(BUILD)/capture/wayland.o: $(BUILD)/capture/wlr-screencopy-client.h

$(BUILD)/capture/wlr-screencopy-client.h: $(WAYLAND_XML)
	@mkdir -p $(dir $@)
	$(WAYLAND_SCANNER) client-header $< $@

$(BUILD)/capture/wlr-screencopy.c: $(WAYLAND_XML)
	@mkdir -p $(dir $@)
	$(WAYLAND_SCANNER) private-code $< $@

$(WAYLAND_OBJ): $(BUILD)/capture/wlr-screencopy.c
	$(CC) $(CFLAGS) -c -o $@ $<
endif

CAPTURE_OBJ = $(CAPTURE_SRC:%.c=$(BUILD)/%.o) $(WAYLAND_OBJ)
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
	$(CC) -o $@ $^ $(LDLIBS)

clean:
	rm -rf $(BUILD)

include ../mk/rules.mk
