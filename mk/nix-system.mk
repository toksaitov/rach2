# The NixOS system (nix/Readme.md), all of it x86-64: its generation, the
# root image that starts it, and the checks of its boots and of a release's
# install of it, on made-up generations and on the real system. The generation
# is built by Nix, on a Linux host that has it; no default target needs any of
# this.
NIX_SYSTEM = build/nix/system
NIX_ROOT_IMAGE = $(IMAGES_DIR)/nixos-root.ext2
# More of the configuration, a Nix list of modules by their absolute paths:
# NIX_MODULES='[ /home/me/lab.nix ]'. The root image's size is mke2fs's.
NIX_MODULES = [ ]
NIX_ROOT_SIZE = 4G
# A Nix file of the programs that a release's checks bring beside the system,
# which nix-release builds and lists with it, and the link to its result.
NIX_CHECKS =
NIX_CHECKS_OUT = build/nix/release-checks
# The generation of nix/systemd/console.nix, the same with Docker and
# containerd, and beside each the disk that boots it.
NIX_CONSOLE = build/nix/console
NIX_CONTAINERS = build/nix/containers
# The disks and the cache that the cases of tests/system/generations start
# from.
NIX_GENERATIONS = build/nix/generations
# The installed disk that the cases of tests/system/tailscale/installed start
# from.
NIX_TAILSCALE = build/nix/tailscale
# The disk that starts the system with its desktop, and its size in GiB,
# which a test that installs large programs or games sets larger.
NIX_DESKTOP = build/nix/desktop
NIX_DESKTOP_SIZE = 16
# The same with what its check adds (tests/system/installed-desktop/check.nix).
NIX_DESKTOP_CHECK = build/nix/desktop-check
# The disk and the caches that the cases of tests/system/nix start from.
NIX_PACKAGES = build/nix/packages
# The disks and the client that the cases of tests/system/rdp/clients use.
NIX_RDP = build/nix/rdp

.PHONY: nix-system nix-root nix-release nix-boot-check nix-release-check \
        nix-release-real-check nix-systemd-check nix-containers-check \
        nix-generations-check nix-tailscale-check nix-packages-check nix-desktop \
        nix-desktop-check nix-rdp-check nix-x86_64
nix-x86_64:
	@[ "$(ARCH)" = x86_64 ] || { echo "nix-system: needs ARCH=x86_64" >&2; exit 2; }

# The clone's lists of keys come first, since a system built without them lets
# nobody in over SSH. Nix knows what changed, so it is asked each time. The link
# keeps the generation from its garbage collector.
nix-system: nix-x86_64 | krffs/test_authorized_keys
	@mkdir -p $(dir $(NIX_SYSTEM))
	nix-build nix/system -A toplevel --arg modules '$(NIX_MODULES)' -o $(NIX_SYSTEM)

# The image is a machine's state once it has booted, so it is written anew
# here and copied to a machine once.
nix-root: nix-system nix-init
	@mkdir -p $(IMAGES_DIR)
	sh nix/boot/mkroot.sh $(ARCH_BUILD)/nix-init/nix-init \
	    "$$(readlink -f $(NIX_SYSTEM))" $(NIX_ROOT_IMAGE) $(NIX_ROOT_SIZE)

# What tools/flow/release.sh installs on a machine, of the system that
# NIX_MODULES names: the image with the list of the generation's store paths,
# their sizes and what Nix has of them, with those of NIX_CHECKS's programs,
# whose link keeps them from the collector.
nix-release: nix-root
	$(if $(NIX_CHECKS),nix-build $(NIX_CHECKS) -o $(NIX_CHECKS_OUT))
	sh nix/boot/closure.sh "$$(readlink -f $(NIX_SYSTEM))" $(NIX_ROOT_IMAGE) $(IMAGES_DIR)/nixos \
	    $(if $(NIX_CHECKS),"$$(readlink -f $(NIX_CHECKS_OUT))")

# NIX_CASES names some of the cases; all of them run without it.
nix-boot-check: nix-x86_64 nix-init busybox utils rach2 $(E2FSCK_BIN) \
                $(IMAGES_DIR)/installer-test.disk \
                $(IMAGES_DIR)/installer-root.ext3 $(IMAGES_DIR)/installer-root.ext4
	python3 -I nix/boot/check.py $(NIX_CASES)

# The release's step that installs the system, on a disk of the same kind.
nix-release-check: nix-x86_64 nix-init busybox utils rach2 $(E2FSCK_BIN) \
                   $(IMAGES_DIR)/installer-test.disk $(IMAGES_DIR)/installer-root.ext4
	python3 -I nix/boot/release_check.py $(NIX_CASES)

# The same step with the real system, GNU root and native cases, which the
# check builds as a release does: hours without the GNU layer's stored steps.
nix-release-real-check: nix-x86_64 nix-init busybox utils rach2 $(E2FSCK_BIN) \
                        $(IMAGES_DIR)/installer-test.disk check-dropbearmulti \
                        build/tools/dev/native-deploy build/tools/dev/native-hostpeer
	python3 -I nix/boot/release_check.py --real $(NIX_CASES)

# What the suites nix-systemd, nix-containers, nix-generations, nix-packages,
# installed-tailscale, installed-desktop and installed-rdp start from
# (tests/system/suites.mk). Nix is asked each time, and a disk is written anew
# when Nix has built another generation than the one it holds, or when what
# starts the generation or makes the disk has changed.
ifeq ($(ARCH),x86_64)
NIX_DISK_INPUTS = $(NIXINIT_BIN) nix/boot/mkroot.sh tools/image/extprofile.sh \
                  tests/system/systemd/mkdisk.sh
$(NIX_CONSOLE).disk: NIX_DISK_MODULES = systemd/console.nix
$(NIX_CONTAINERS).disk: NIX_DISK_MODULES = systemd/console.nix containers/default.nix \
    containers/fixture.nix
$(NIX_DESKTOP_CHECK).disk: NIX_DISK_MODULES = compat/example.nix \
    ../tests/system/installed-desktop/check.nix
$(NIX_RDP)/memory.disk: NIX_DISK_MODULES = ../tests/system/rdp/clients/memory.nix
$(NIX_RDP)/xfce.disk: NIX_DISK_MODULES = ../tests/system/rdp/clients/xfce.nix
$(NIX_RDP)/blender.disk: NIX_DISK_MODULES = ../tests/system/rdp/clients/blender.nix
$(NIX_RDP)/lock.disk: NIX_DISK_MODULES = ../tests/system/rdp/clients/lock.nix
NIX_DISKS = $(addsuffix .disk,$(NIX_CONSOLE) $(NIX_CONTAINERS) $(NIX_DESKTOP_CHECK) \
            $(NIX_RDP)/memory $(NIX_RDP)/xfce $(NIX_RDP)/blender $(NIX_RDP)/lock)
$(NIX_DISKS): %.disk: ask-the-sub-make $(NIX_DISK_INPUTS) | krffs/test_authorized_keys
	@mkdir -p $(@D)
	nix-build nix/system -A toplevel -o $* \
	    --arg modules '[ $(addprefix $(CURDIR)/nix/,$(NIX_DISK_MODULES)) ]'
	new=$$(readlink -f $*); made="$$new $$(cat $(NIX_DISK_INPUTS) | cksum)"; \
	[ "$$(cat $*.made 2>/dev/null)" = "$$made" ] && [ -e $@ ] || { \
	    echo unfinished > $*.made; \
	    sh tests/system/systemd/mkdisk.sh $(NIXINIT_BIN) "$$new" $@ && echo "$$made" > $*.made; }

$(NIX_GENERATIONS)/generations.json: ask-the-sub-make $(NIXINIT_BIN) $(E2FSCK_BIN) \
                                     $(IMAGES_DIR)/installer-test.disk \
                                     $(IMAGES_DIR)/installer-root.ext4 | krffs/test_authorized_keys
	python3 -I tests/system/generations/check.py --prepare $(@D)
$(NIX_GENERATIONS)/g1.disk $(NIX_GENERATIONS)/l1.disk: $(NIX_GENERATIONS)/generations.json ;

$(NIX_TAILSCALE)/generations.json: ask-the-sub-make $(NIXINIT_BIN) $(E2FSCK_BIN) \
                                   $(IMAGES_DIR)/installer-test.disk \
                                   $(IMAGES_DIR)/installer-root.ext4 | krffs/test_authorized_keys
	python3 -B -I tests/system/tailscale/installed/check.py --prepare $(@D)
$(NIX_TAILSCALE)/installed.disk: $(NIX_TAILSCALE)/generations.json ;

$(NIX_PACKAGES)/record.json: ask-the-sub-make $(NIXINIT_BIN) | krffs/test_authorized_keys
	python3 -B -I tests/system/nix/check.py --prepare $(@D)
$(NIX_PACKAGES)/nix.disk: $(NIX_PACKAGES)/record.json ;

# The RDP client and the two cases of the capture and the encoders that need
# no desktop, of the server's package. The link rdp-tools keeps what they load.
$(NIX_RDP)/rdp-probe: ask-the-sub-make
	@mkdir -p $(@D)
	nix-build -o $(@D)/rdp -A tools \
	    -E '(import (import ./nix/lock) { system = "x86_64-linux"; }).callPackage ./nix/rdp-server/package.nix { }'
	cp -f $(@D)/rdp-tools/bin/* $(@D)/
$(NIX_RDP)/damage-case $(NIX_RDP)/encoder-case: $(NIX_RDP)/rdp-probe ;
else
# A run of both architectures may ask an i686 make for them. One x86_64 make
# makes all that were asked for, since two would write the same files at once.
NIX_PRODUCTS = $(addsuffix .disk,$(NIX_CONSOLE) $(NIX_CONTAINERS) $(NIX_DESKTOP_CHECK)) \
               $(addprefix $(NIX_RDP)/,memory.disk xfce.disk blender.disk lock.disk rdp-probe \
                   damage-case encoder-case) \
               $(addprefix $(NIX_GENERATIONS)/,generations.json g1.disk l1.disk) \
               $(addprefix $(NIX_TAILSCALE)/,generations.json installed.disk) \
               $(addprefix $(NIX_PACKAGES)/,record.json nix.disk)
.PHONY: nix-products
nix-products:
	+$(MAKE) --no-print-directory ARCH=x86_64 \
	    $(or $(filter $(NIX_PRODUCTS),$(MAKECMDGOALS)),$(NIX_PRODUCTS))
$(NIX_PRODUCTS): nix-products ;
endif

# NIX_CASES names some of the cases here too.
nix-systemd-check: nix-x86_64 rach2 $(NIX_CONSOLE).disk
	python3 -I tests/system/systemd/check.py $(NIX_CONSOLE).disk $(NIX_CASES)

nix-desktop-check: nix-x86_64 rach2 $(NIX_DESKTOP_CHECK).disk
	python3 -I tests/system/installed-desktop/check.py $(NIX_DESKTOP_CHECK).disk $(NIX_CASES)

# Its cases relay and direct, or the one NIX_CASES names; the case gnu needs
# the GNU test disk.
nix-tailscale-check: nix-x86_64 rach2 $(NIX_TAILSCALE)/generations.json \
                     build/tests/system/tailscale/tailnet
	for c in $(or $(NIX_CASES),relay direct); do \
	    python3 -B -I tests/system/tailscale/installed/check.py $(NIX_TAILSCALE) $$c || exit 1; done

nix-containers-check: nix-x86_64 rach2 $(NIX_CONTAINERS).disk
	python3 -I tests/system/containers/check.py $(NIX_CONTAINERS).disk $(NIX_CASES)

nix-rdp-check: nix-x86_64 rach2 $(NIX_RDP)/memory.disk $(NIX_RDP)/xfce.disk \
               $(NIX_RDP)/blender.disk $(NIX_RDP)/lock.disk $(NIX_RDP)/rdp-probe
	python3 -I tests/system/rdp/clients/check.py $(NIX_RDP) $(NIX_CASES)

# The disk of the system with its desktop, which tests/system/installed-desktop
# boots, written anew when its generation, size, boot program or builder
# changes.
nix-desktop: nix-system nix-init rach2 $(NIX_DISK_INPUTS)
	set -e; new=$$(readlink -f $(NIX_SYSTEM)); inputs=$$(cksum $(NIX_DISK_INPUTS)); \
	made="$$new $(NIX_DESKTOP_SIZE) $$inputs"; \
	[ "$$(cat $(NIX_DESKTOP).made 2>/dev/null)" = "$$made" ] && [ -e $(NIX_DESKTOP).disk ] || { \
	    rm -f $(NIX_DESKTOP).made; \
	    sh tests/system/systemd/mkdisk.sh $(NIXINIT_BIN) "$$new" \
	        $(NIX_DESKTOP).disk $(NIX_DESKTOP_SIZE) && printf '%s\n' "$$made" > $(NIX_DESKTOP).made; }

# The package manager for two accounts; needs Nix. NIX_CASES as above.
nix-packages-check: nix-x86_64 rach2 $(NIX_PACKAGES)/record.json
	python3 -B -I tests/system/nix/check.py $(NIX_PACKAGES) $(NIX_CASES)

# The real system on a disposable installed disk; needs Nix. NIX_CASES as above.
nix-generations-check: nix-x86_64 $(NIX_GENERATIONS)/generations.json
	python3 -I tests/system/generations/check.py $(NIX_GENERATIONS) $(NIX_CASES)
