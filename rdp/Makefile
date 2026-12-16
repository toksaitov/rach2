# rdp/Makefile: the RDP server, its services and its tools, built for the
# Linux host with the host's compiler, into build/rdp/.
#
# Usage: make -C rdp [all|capture|server|probe|clean]
#
# `capture` builds the capture interface's library, librdpcapture.a, and
# rdp-capdump, which need nothing but the C library. `server` builds rdpd,
# rdp-cred, rdp-session and rdp-connection; rdpd and rdp-cred link the
# host's OpenSSL, and rdp-connection the pinned FreeRDP that
# vendor/freerdp/build_freerdp.sh stages under build/vendor/freerdp/.
# `probe` builds rdp-probe and rdp-relay, the client and the slow link of
# tests/system/rdp/tcp/.

COMPONENT = rdp
BUILDROOT = $(TOP)/build
include ../mk/build.mk
include ../mk/deps.mk

CC ?= cc
CFLAGS = -std=gnu11 -O2 -g -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
         -Wformat-security -Werror=implicit-function-declaration $(DEPFLAGS) \
         -I capture -I auth -I session -I input -I tcp -I ../term

FREERDP_DIR   = $(BUILDROOT)/vendor/freerdp
FREERDP_STAMP = $(FREERDP_DIR)/.stamp
FREERDP_CFLAGS = -isystem $(FREERDP_DIR)/include/freerdp3 -isystem $(FREERDP_DIR)/include/winpr3
FREERDP_LIBS  = -L $(FREERDP_DIR)/lib -Wl,-rpath,'$$ORIGIN/../vendor/freerdp/lib' \
                -lfreerdp-server3 -lfreerdp3 -lwinpr3

CAPTURE_SRC = capture/memory.c capture/registry.c
CAPTURE_OBJ = $(CAPTURE_SRC:%.c=$(BUILD)/%.o)
CAPTURE_LIB = $(BUILD)/librdpcapture.a

PROTO_OBJ = $(BUILD)/session/proto.o
AUTH_OBJ  = $(BUILD)/auth/ntlm.o $(BUILD)/auth/creds.o
RDPD_OBJ  = $(BUILD)/server/rdpd.o $(BUILD)/tcp/tcp.o $(PROTO_OBJ) $(AUTH_OBJ)
CRED_OBJ  = $(BUILD)/auth/rdp-cred.o $(AUTH_OBJ)
SESSION_OBJ = $(BUILD)/session/session.o $(BUILD)/session/memdesk.o \
              $(BUILD)/input/keymap.o $(BUILD)/term/unifont.o $(PROTO_OBJ)
CONN_SRC  = server/connection.c graphics/frame.c graphics/gfx.c \
            channels/clip.c channels/sound.c channels/disp.c
CONN_OBJ  = $(CONN_SRC:%.c=$(BUILD)/%.o) $(BUILD)/tcp/tcp.o $(PROTO_OBJ)

PROGRAMS = $(BUILD)/rdpd $(BUILD)/rdp-cred $(BUILD)/rdp-session $(BUILD)/rdp-connection

OBJECTS = $(CAPTURE_OBJ) $(BUILD)/capture/capdump.o $(RDPD_OBJ) $(CRED_OBJ) $(SESSION_OBJ) \
          $(CONN_OBJ)

PROBE_SRC = ../tests/system/rdp/tcp/rdp-probe.c
RELAY_SRC = ../tests/system/rdp/tcp/rdp-relay.c

.PHONY: all capture server probe freerdp clean

all: capture server probe

capture: $(CAPTURE_LIB) $(BUILD)/rdp-capdump

server: $(PROGRAMS)

probe: $(BUILD)/rdp-probe $(BUILD)/rdp-relay

freerdp: $(FREERDP_STAMP)

# The script removes the stage first, so the stamp is written after it.
ifneq ($(FREERDP_STAMP),)
$(FREERDP_STAMP): ../vendor/freerdp/build_freerdp.sh ../vendor/freerdp/ntlm-session-key.patch \
                  ../vendor/freerdp/openh264-skip.patch ../vendor/freerdp/channel-length.patch \
                  ../vendor/freerdp/avc444v2-width.patch ../vendor/gnu/sources-extra.txt
	sh ../vendor/freerdp/build_freerdp.sh
	touch $@
endif

$(CAPTURE_LIB): $(CAPTURE_OBJ)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/rdp-capdump: $(BUILD)/capture/capdump.o $(CAPTURE_LIB)
	$(CC) -o $@ $^

$(BUILD)/rdpd: $(RDPD_OBJ)
	$(CC) -o $@ $^ -lcrypto

$(BUILD)/rdp-cred: $(CRED_OBJ)
	$(CC) -o $@ $^ -lcrypto

$(BUILD)/rdp-session: $(SESSION_OBJ) $(CAPTURE_LIB)
	$(CC) -o $@ $^ -lm

$(BUILD)/rdp-connection: $(CONN_OBJ) $(CAPTURE_LIB) $(FREERDP_STAMP)
	$(CC) -o $@ $(CONN_OBJ) $(CAPTURE_LIB) $(FREERDP_LIBS) -lm

$(BUILD)/rdp-probe: $(PROBE_SRC) $(FREERDP_STAMP)
	$(CC) $(CFLAGS) $(FREERDP_CFLAGS) -MF $(BUILD)/rdp-probe.d -o $@ $(PROBE_SRC) \
	    -L $(FREERDP_DIR)/lib -Wl,-rpath,'$$ORIGIN/../vendor/freerdp/lib' -lfreerdp-client3 -lfreerdp3 \
	    -lwinpr3 -lpthread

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
