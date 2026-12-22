# rdp/Makefile: the RDP server, its services and its tools, built for the
# Linux host with the host's compiler, into build/rdp/.
#
# Usage: make -C rdp [all|capture|server|probe|clean]
#
# `capture` builds the capture interface's library, librdpcapture.a, and
# rdp-capdump, with the installed capture libraries. `server` builds rdpd,
# rdp-cred, rdp-session, rdp-connection and rdp-udp, with rdp-files where the
# host has libfuse 3 and rdp-login where it has PAM; rdpd and rdp-cred link the
# host's OpenSSL, and rdp-connection the pinned FreeRDP that
# vendor/freerdp/build_freerdp.sh stages under build/vendor/freerdp/.
# `probe` builds rdp-probe and rdp-relay, the client and the slow link of
# tests/system/rdp/tcp/, and ntlm-case and gfx-case, its checks of FreeRDP's
# NTLM server and of the encoder a connection turns to when one fails.

COMPONENT = rdp
BUILDROOT = $(TOP)/build
include ../mk/build.mk
include ../mk/deps.mk

.DEFAULT_GOAL := all

CC ?= cc
CFLAGS = -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
         -Wformat-security -Werror=implicit-function-declaration $(DEPFLAGS) \
         -I capture -I damage -I auth -I session -I input -I tcp -I udp -I redirect -I multisession -I ../term

FREERDP_DIR   = $(BUILDROOT)/vendor/freerdp
FREERDP_STAMP = $(FREERDP_DIR)/.stamp
FREERDP_CFLAGS = -isystem $(FREERDP_DIR)/include/freerdp3 -isystem $(FREERDP_DIR)/include/winpr3
FREERDP_LIBS  = -L $(FREERDP_DIR)/lib -Wl,-rpath,'$$ORIGIN/../vendor/freerdp/lib' \
                -lfreerdp-server3 -lfreerdp3 -lwinpr3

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

ifeq ($(shell $(PKG_CONFIG) --exists xkbcommon && echo yes),yes)
DESKTOP_PROTOCOLS = virtual-keyboard wlr-virtual-pointer wlr-data-control
DESKTOP_OBJ = $(DESKTOP_PROTOCOLS:%=$(BUILD)/session/%.o)
CFLAGS += -DRDP_HAVE_DESKTOP -I$(BUILD)/session $(shell $(PKG_CONFIG) --cflags xkbcommon)
LDLIBS += $(shell $(PKG_CONFIG) --libs xkbcommon)

$(BUILD)/session/desktop.o: $(DESKTOP_PROTOCOLS:%=$(BUILD)/session/%-client.h)

$(BUILD)/session/%-client.h: capture/%-unstable-v1.xml
	@mkdir -p $(dir $@)
	$(WAYLAND_SCANNER) client-header $< $@

$(BUILD)/session/%.c: capture/%-unstable-v1.xml
	@mkdir -p $(dir $@)
	$(WAYLAND_SCANNER) private-code $< $@

$(DESKTOP_OBJ): $(BUILD)/session/%.o: $(BUILD)/session/%.c
	$(CC) $(CFLAGS) -c -o $@ $<
endif
endif

ENCODER_PKGS = libavcodec libavutil libva libdrm egl glesv2 gbm
ifeq ($(shell $(PKG_CONFIG) --exists $(ENCODER_PKGS) && echo yes),yes)
CAPTURE_SRC += vaapi/encoder.c vaapi/headers.c vaapi/convert.c vaapi/vpp.c vaapi/egl.c vaapi/qprate.c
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

# What follows needs the host's libfuse, libpng and libpam, and is left out
# where they are not installed: the client's files in the session, pictures on
# the clipboard, and sessions known to logind.
ifeq ($(shell $(PKG_CONFIG) --exists fuse3 && echo yes),yes)
EXTRA_PROGRAMS += $(BUILD)/rdp-files
FILES_OBJ = $(BUILD)/redirect/files.o $(BUILD)/redirect/cache.o $(BUILD)/redirect/local.o
$(BUILD)/redirect/files.o: CFLAGS += $(shell $(PKG_CONFIG) --cflags fuse3)
$(BUILD)/rdp-files: $(FILES_OBJ) $(BUILD)/session/proto.o
	$(CC) -o $@ $^ $(shell $(PKG_CONFIG) --libs fuse3) -lpthread

.PHONY: lost-write-case
lost-write-case: $(BUILD)/lost-write-case
	$<

$(BUILD)/redirect/lost-write-case.o: CFLAGS += $(shell $(PKG_CONFIG) --cflags fuse3)
$(BUILD)/lost-write-case: $(BUILD)/redirect/lost-write-case.o $(filter-out $(BUILD)/redirect/files.o,$(FILES_OBJ)) $(BUILD)/session/proto.o
	$(CC) -o $@ $^ $(shell $(PKG_CONFIG) --libs fuse3) -lpthread
endif
ifeq ($(shell $(PKG_CONFIG) --exists libpng && echo yes),yes)
$(BUILD)/channels/image.o: CFLAGS += -DRDP_HAVE_PNG $(shell $(PKG_CONFIG) --cflags libpng)
IMAGE_LIBS = $(shell $(PKG_CONFIG) --libs libpng)
endif
ifeq ($(shell $(PKG_CONFIG) --exists pam && echo yes),yes)
EXTRA_PROGRAMS += $(BUILD)/rdp-login
LOGIN_OBJ = $(BUILD)/multisession/login.o $(BUILD)/multisession/clean.o \
            $(BUILD)/multisession/become.o
$(BUILD)/rdp-login: $(LOGIN_OBJ)
	$(CC) -o $@ $^ $(shell $(PKG_CONFIG) --libs pam)
endif

CAPTURE_OBJ = $(CAPTURE_SRC:%.c=$(BUILD)/%.o) $(WAYLAND_OBJ)
CAPTURE_LIB = $(BUILD)/librdpcapture.a

PROTO_OBJ = $(BUILD)/session/proto.o
AUTH_OBJ  = $(BUILD)/auth/ntlm.o $(BUILD)/auth/creds.o
RDPD_OBJ  = $(BUILD)/server/rdpd.o $(BUILD)/tcp/tcp.o $(BUILD)/udp/listen.o \
            $(BUILD)/udp/choice.o $(BUILD)/multisession/become.o $(PROTO_OBJ) $(AUTH_OBJ)
RELAY_OBJ = $(BUILD)/udp/relay.o $(BUILD)/udp/syn.o $(PROTO_OBJ)
CRED_OBJ  = $(BUILD)/auth/rdp-cred.o $(AUTH_OBJ)
SESSION_OBJ = $(BUILD)/session/session.o $(BUILD)/session/desktop.o $(BUILD)/session/memdesk.o \
              $(BUILD)/session/cliptypes.o $(BUILD)/redirect/start.o \
              $(BUILD)/input/keymap.o $(BUILD)/term/unifont.o $(PROTO_OBJ) $(DESKTOP_OBJ)
CONN_SRC  = server/connection.c graphics/frame.c graphics/gfx.c \
            channels/clip.c channels/clipfiles.c channels/image.c channels/sound.c \
            channels/disp.c redirect/redirect.c \
            multitransport/link.c multitransport/coreinput.c
CONN_OBJ  = $(CONN_SRC:%.c=$(BUILD)/%.o) $(BUILD)/tcp/tcp.o $(PROTO_OBJ)

PROGRAMS = $(BUILD)/rdpd $(BUILD)/rdp-cred $(BUILD)/rdp-session $(BUILD)/rdp-connection \
           $(BUILD)/rdp-udp $(EXTRA_PROGRAMS)

GRAPHICS_CASES = ../tests/system/rdp/graphics

# The two of them that need no desktop are the suite installed-rdp's.
.PHONY: graphics-cases headless-cases

graphics-cases: headless-cases $(BUILD)/desktop-case $(BUILD)/ring-hang

headless-cases: $(BUILD)/damage-case $(BUILD)/encoder-case

$(BUILD)/damage-case: $(GRAPHICS_CASES)/damage.c $(CAPTURE_LIB)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/encoder-case: $(GRAPHICS_CASES)/encoder.c $(CAPTURE_LIB)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS) -lm

$(BUILD)/desktop-case: $(GRAPHICS_CASES)/desktop.c $(CAPTURE_LIB)
	$(CC) $(CFLAGS) -I ../tests/graphics/screencast -o $@ $^ $(LDLIBS)

$(BUILD)/ring-hang: $(GRAPHICS_CASES)/ringhang.c
	$(CC) $(CFLAGS) $(shell $(PKG_CONFIG) --cflags libdrm) -o $@ $<

OBJECTS = $(CAPTURE_OBJ) $(BUILD)/capture/capdump.o $(RDPD_OBJ) $(RELAY_OBJ) $(CRED_OBJ) $(SESSION_OBJ) \
          $(CONN_OBJ) $(TOOL_OBJ) $(FILES_OBJ) $(LOGIN_OBJ)

PROBE_SRC = ../tests/system/rdp/tcp/rdp-probe.c ../tests/system/rdp/tcp/probe-clip.c
RELAY_SRC = ../tests/system/rdp/tcp/rdp-relay.c
NTLM_CASE_SRC = ../tests/system/rdp/tcp/ntlm-case.c
GFX_CASE_SRC = ../tests/system/rdp/tcp/gfx-case.c

.PHONY: all capture server probe freerdp clean

all: capture server probe

capture: $(CAPTURE_LIB) $(BUILD)/rdp-capdump $(TOOLS)

server: $(PROGRAMS)

probe: $(BUILD)/rdp-probe $(BUILD)/rdp-relay $(BUILD)/ntlm-case $(BUILD)/gfx-case

freerdp: $(FREERDP_STAMP)

# The script removes the stage first, so the stamp is written after it.
ifneq ($(FREERDP_STAMP),)
$(FREERDP_STAMP): ../vendor/freerdp/build_freerdp.sh ../vendor/freerdp/ntlm-session-key.patch \
                  ../vendor/freerdp/ntlm-negotiate-flags.patch ../vendor/freerdp/openh264-skip.patch \
                  ../vendor/freerdp/channel-length.patch ../vendor/freerdp/avc444v2-width.patch \
                  ../vendor/freerdp/udp-offer.patch ../vendor/gnu/sources-extra.txt
	sh ../vendor/freerdp/build_freerdp.sh
	touch $@
endif

$(CAPTURE_LIB): $(CAPTURE_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/rdp-capdump: $(BUILD)/capture/capdump.o $(CAPTURE_LIB)
	$(CC) -o $@ $^ $(LDLIBS)

$(BUILD)/rdp-encodebench: $(BUILD)/capture/encodebench.o $(CAPTURE_LIB)
	$(CC) -o $@ $^ $(LDLIBS)

$(BUILD)/rdpd: $(RDPD_OBJ)
	$(CC) -o $@ $^ -lcrypto

$(BUILD)/rdp-udp: $(RELAY_OBJ)
	$(CC) -o $@ $^

$(BUILD)/rdp-cred: $(CRED_OBJ)
	$(CC) -o $@ $^ -lcrypto

$(BUILD)/rdp-session: $(SESSION_OBJ) $(CAPTURE_LIB)
	$(CC) -o $@ $^ $(LDLIBS) -lm

$(BUILD)/rdp-connection: $(CONN_OBJ) $(CAPTURE_LIB) $(FREERDP_STAMP)
	$(CC) -o $@ $(CONN_OBJ) $(CAPTURE_LIB) $(FREERDP_LIBS) $(IMAGE_LIBS) $(LDLIBS) -lm

$(BUILD)/rdp-probe: $(PROBE_SRC) ../tests/system/rdp/tcp/probe.h $(FREERDP_STAMP)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) $(FREERDP_CFLAGS) -o $@ $(PROBE_SRC) \
	    -L $(FREERDP_DIR)/lib -Wl,-rpath,'$$ORIGIN/../vendor/freerdp/lib' -lfreerdp-client3 -lfreerdp3 \
	    -lwinpr3 -lpthread

$(BUILD)/ntlm-case: $(NTLM_CASE_SRC) $(BUILD)/auth/ntlm.o auth/auth.h $(FREERDP_STAMP)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) $(FREERDP_CFLAGS) -o $@ $(NTLM_CASE_SRC) \
	    $(BUILD)/auth/ntlm.o -L $(FREERDP_DIR)/lib -Wl,-rpath,'$$ORIGIN/../vendor/freerdp/lib' \
	    -lwinpr3 -lcrypto

$(BUILD)/gfx-case: $(GFX_CASE_SRC) $(BUILD)/graphics/gfx.o server/conn.h capture/capture.h $(FREERDP_STAMP)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) $(FREERDP_CFLAGS) -I server -o $@ $(GFX_CASE_SRC) \
	    $(BUILD)/graphics/gfx.o $(FREERDP_LIBS)

$(BUILD)/rdp-relay: $(RELAY_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MF $(BUILD)/rdp-relay.d -o $@ $(RELAY_SRC)

$(BUILD)/term/unifont.o: ../term/unifont.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(CONN_SRC:%.c=$(BUILD)/%.o): CFLAGS += $(FREERDP_CFLAGS) -I graphics -I channels -I server
$(CONN_SRC:%.c=$(BUILD)/%.o): $(FREERDP_STAMP)

clean:
	rm -rf $(BUILD)

include ../mk/rules.mk
