# The NixOS system (nix/Readme.md), all of it x86-64: its generation, the
# root image that starts it, and the checks of its boots, on made-up
# generations and on the real system. The generation is built by Nix, on a
# Linux host that has it; no default target needs any of this.
NIX_SYSTEM = build/nix/system
NIX_ROOT_IMAGE = $(IMAGES_DIR)/nixos-root.ext2
# More of the configuration, a Nix list of modules by their absolute paths:
# NIX_MODULES='[ /home/me/lab.nix ]'. The root image's size is mke2fs's.
NIX_MODULES = [ ]
NIX_ROOT_SIZE = 4G
# The generation of nix/systemd/console.nix and the disk that boots it.
NIX_CONSOLE = build/nix/console
# The disk that starts the system with its desktop.
NIX_DESKTOP = build/nix/desktop

.PHONY: nix-system nix-root nix-boot-check nix-systemd-check nix-generations-check \
        nix-desktop nix-x86_64
nix-x86_64:
	@[ "$(ARCH)" = x86_64 ] || { echo "nix-system: needs ARCH=x86_64" >&2; exit 2; }

# Nix knows what changed, so it is asked each time. The link keeps the
# generation from its garbage collector.
nix-system: nix-x86_64
	@mkdir -p $(dir $(NIX_SYSTEM))
	nix-build nix/system -A toplevel --arg modules '$(NIX_MODULES)' -o $(NIX_SYSTEM)

# The image is a machine's state once it has booted, so it is written anew
# here and copied to a machine once.
nix-root: nix-system nix-init
	@mkdir -p $(IMAGES_DIR)
	sh nix/boot/mkroot.sh $(ARCH_BUILD)/nix-init/nix-init \
	    "$$(readlink -f $(NIX_SYSTEM))" $(NIX_ROOT_IMAGE) $(NIX_ROOT_SIZE)

# NIX_CASES names some of the cases; all of them run without it.
nix-boot-check: nix-x86_64 nix-init busybox utils rach2 $(E2FSCK_BIN) \
                $(IMAGES_DIR)/installer-test.disk
	python3 -I nix/boot/check.py $(NIX_CASES)

# The disk is written anew when Nix has built another generation than the one
# it holds. NIX_CASES names some of the cases here too.
nix-systemd-check: nix-x86_64 nix-init rach2
	@mkdir -p $(dir $(NIX_CONSOLE))
	nix-build nix/system -A toplevel --arg modules '[ $(CURDIR)/nix/systemd/console.nix ]' \
	    -o $(NIX_CONSOLE)
	new=$$(readlink -f $(NIX_CONSOLE)); \
	[ "$$(cat $(NIX_CONSOLE).made 2>/dev/null)" = "$$new" ] && [ -e $(NIX_CONSOLE).disk ] || { \
	    sh tests/system/systemd/mkdisk.sh $(ARCH_BUILD)/nix-init/nix-init "$$new" \
	        $(NIX_CONSOLE).disk && echo "$$new" > $(NIX_CONSOLE).made; }
	python3 -I tests/system/systemd/check.py $(NIX_CONSOLE).disk $(NIX_CASES)

# The disk of the system with its desktop, which tests/system/installed-desktop
# boots, written anew when Nix has built another generation.
nix-desktop: nix-system nix-init rach2
	new=$$(readlink -f $(NIX_SYSTEM)); \
	[ "$$(cat $(NIX_DESKTOP).made 2>/dev/null)" = "$$new" ] && [ -e $(NIX_DESKTOP).disk ] || { \
	    sh tests/system/systemd/mkdisk.sh $(ARCH_BUILD)/nix-init/nix-init "$$new" \
	        $(NIX_DESKTOP).disk && echo "$$new" > $(NIX_DESKTOP).made; }

# The real system on a disposable installed disk; needs Nix. NIX_CASES as above.
nix-generations-check: nix-x86_64 nix-init rach2 $(E2FSCK_BIN) \
                       $(IMAGES_DIR)/installer-test.disk
	python3 -I tests/system/generations/check.py $(NIX_CASES)
