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

ENCODER_PKGS = libavcodec libavutil libva libdrm egl glesv2 gbm
ifeq ($(shell $(PKG_CONFIG) --exists $(ENCODER_PKGS) && echo yes),yes)
CAPTURE_SRC += vaapi/encoder.c vaapi/convert.c vaapi/vpp.c vaapi/egl.c
CFLAGS += -DRDP_HAVE_ENCODERS -I vaapi $(shell $(PKG_CONFIG) --cflags $(ENCODER_PKGS))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(ENCODER_PKGS))
TOOLS += $(BUILD)/rdp-encodebench
TOOL_OBJ += $(BUILD)/capture/encodebench.o
endif

ifeq ($(shell $(PKG_CONFIG) --exists gio-unix-2.0 && echo yes),yes)
TOOLS += $(BUILD)/rdp-portal
TOOL_OBJ += $(BUILD)/capture/portal.o
$(BUILD)/capture/portal.o: CFLAGS += $(shell $(PKG_CONFIG) --cflags gio-unix-2.0)
$(BUILD)/rdp-portal: $(BUILD)/capture/portal.o
	$(CC) -o $@ $^ $(shell $(PKG_CONFIG) --libs gio-unix-2.0)
endif

CAPTURE_OBJ = $(CAPTURE_SRC:%.c=$(BUILD)/%.o) $(WAYLAND_OBJ)
CAPTURE_LIB = $(BUILD)/librdpcapture.a

OBJECTS = $(CAPTURE_OBJ) $(BUILD)/capture/capdump.o $(TOOL_OBJ)

GRAPHICS_CASES = ../tests/system/rdp/graphics

.PHONY: all capture clean graphics-cases

graphics-cases: $(BUILD)/damage-case $(BUILD)/encoder-case $(BUILD)/desktop-case

$(BUILD)/damage-case: $(GRAPHICS_CASES)/damage.c $(CAPTURE_LIB)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/encoder-case: $(GRAPHICS_CASES)/encoder.c $(CAPTURE_LIB)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/desktop-case: $(GRAPHICS_CASES)/desktop.c $(CAPTURE_LIB)
	$(CC) $(CFLAGS) -I ../tests/graphics/screencast -o $@ $^ $(LDLIBS)

all: capture

capture: $(CAPTURE_LIB) $(BUILD)/rdp-capdump $(TOOLS)

$(CAPTURE_LIB): $(CAPTURE_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/rdp-capdump: $(BUILD)/capture/capdump.o $(CAPTURE_LIB)
	$(CC) -o $@ $^ $(LDLIBS)

$(BUILD)/rdp-encodebench: $(BUILD)/capture/encodebench.o $(CAPTURE_LIB)
	$(CC) -o $@ $^ $(LDLIBS)

clean:
	rm -rf $(BUILD)

include ../mk/rules.mk
