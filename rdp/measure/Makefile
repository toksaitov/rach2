# rdp/measure/Makefile: rdp-measure, the client that times a remote desktop,
# and the clip it watches, built for the host into build/rdp/measure/.
#
# Usage: make -C rdp/measure [all|clip|check|clean]
#
# The client needs FreeRDP 3's libraries through pkg-config. On a machine
# with Nix, `nix-build rdp/measure` builds it on the pinned nixpkgs instead.
# `clip` needs ffmpeg. `check` runs the reading of markers, text and motion
# on pictures it draws itself, and needs nothing but the C library.

TOP = ../..
COMPONENT = rdp/measure
BUILDROOT = $(TOP)/build
include ../../mk/build.mk
include ../../mk/deps.mk

CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS = -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
         -Wformat-security -Werror=implicit-function-declaration $(DEPFLAGS)
FREERDP = freerdp-client3 freerdp3 winpr3

READ_OBJ = $(BUILD)/picture.o $(BUILD)/series.o
MEASURE_OBJ = $(BUILD)/measure.o $(BUILD)/work.o $(BUILD)/view.o $(READ_OBJ)
OBJECTS = $(MEASURE_OBJ) $(BUILD)/clip.o $(BUILD)/check.o

.PHONY: all clip check clean

all: $(BUILD)/rdp-measure $(BUILD)/rdp-clip

$(BUILD)/view.o: CFLAGS += $(shell $(PKG_CONFIG) --cflags $(FREERDP))

$(BUILD)/rdp-measure: $(MEASURE_OBJ)
	$(CC) -o $@ $^ $(shell $(PKG_CONFIG) --libs $(FREERDP)) -lpthread -lm

$(BUILD)/rdp-clip: $(BUILD)/clip.o $(READ_OBJ)
	$(CC) -o $@ $^ -lm

clip: $(BUILD)/clip.mp4

$(BUILD)/clip.mp4: $(BUILD)/rdp-clip
	$(BUILD)/rdp-clip 60 | ffmpeg -v error -y -i - -c:v libx264 -profile:v high \
	    -pix_fmt yuv420p -b:v 4M -g 60 -movflags +faststart $@.tmp.mp4
	mv $@.tmp.mp4 $@

$(BUILD)/measure-check: $(BUILD)/check.o $(READ_OBJ)
	$(CC) -o $@ $^ -lm

check: $(BUILD)/measure-check
	$(BUILD)/measure-check

clean:
	rm -rf $(BUILD)

include ../../mk/rules.mk
