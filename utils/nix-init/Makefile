# utils/nix-init/Makefile: build nix-init (Readme.md), the first program of a
# NixOS root, into build/x86_64/nix-init/.
#
# It is x86-64 alone, since NixOS's generations here are x86_64-linux: `make
# ARCH=x86_64 nix-init` in the top directory, or `make ARCH=x86_64` here. The
# link is the one utils/Makefile makes: a static program against the ported
# musl, with musl's crt1.o and crti.o, the program, then libc.a, the
# compiler's libgcc and crtn.o. Its build tree is its own and not under
# build/x86_64/utils/, whose configuration check would take it for a stale
# product of that component and remove it.
TOP = ../..
include $(TOP)/mk/toolchain.mk
include $(TOP)/mk/deps.mk
include $(TOP)/mk/build.mk
CC := $(CROSS_CC)

ifneq ($(ARCH),x86_64)
ifneq ($(filter-out clean,$(or $(MAKECMDGOALS),all)),)
$(error nix-init: x86-64 only: make ARCH=x86_64 nix-init)
endif
endif

# The ported musl's install tree: its headers, libc.a and crt objects.
PREFIX  := $(TOP)/$(ARCH_MUSL)
LIBGCC  := $(shell $(CC) $(ARCH_CFLAGS) -print-libgcc-file-name)
CRT1    := $(PREFIX)/lib/crt1.o
CRTI    := $(PREFIX)/lib/crti.o
CRTN    := $(PREFIX)/lib/crtn.o

CFLAGS  = $(ARCH_CFLAGS) -static -nostdlib -nostartfiles -isystem $(PREFIX)/include \
          -O2 -Wall -Wextra $(DEPFLAGS)
# Flags an analysis adds from the command line (tools/verify/analyze.sh).
EXTRA ?=
CFLAGS += $(EXTRA)
LINK_PRE  = $(CRT1) $(CRTI)
LINK_POST = $(PREFIX)/lib/libc.a $(LIBGCC) $(CRTN) -Wl,-z,noexecstack $(ARCH_LDFLAGS)

# A changed flag, link input or compiler rebuilds it (mk/fingerprint.mk).
CONFIG_TEXT = $(CC) $(CFLAGS) $(LINK_PRE) $(LINK_POST)
include $(TOP)/mk/fingerprint.mk

.PHONY: all clean libc-check

all: $(BUILD)/nix-init

# Fail early with a clear message if the ported libc has not been built.
libc-check:
	@test -f "$(PREFIX)/lib/libc.a" || { \
	    echo "nix-init: $(PREFIX)/lib/libc.a not found; run make ARCH=x86_64 musl in the top directory first" >&2; \
	    exit 1; }

# Compiled and linked in one step, with GCC's .d file beside the program.
$(BUILD)/nix-init: nix-init.c $(CONFIG) $(CRT1) $(CRTI) $(PREFIX)/lib/libc.a $(LIBGCC) $(CRTN) \
    | libc-check
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MF $(BUILD)/nix-init.d -o $@ $(LINK_PRE) nix-init.c $(LINK_POST)

-include $(BUILD)/nix-init.d

clean:
	rm -rf $(BUILD)
