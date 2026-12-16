# mk/images.mk: the products that are not RAM images.
#
# The root Makefile includes this file after it has named the kernels and the
# RAM images, and before the test include: every rule here makes something the
# machine or a stick carries, so it is the build's and not a suite's, and a
# suite that needs one of these names it as a prerequisite.
# The style check refuses a rule under tests/ that makes a product.
#
# The tools the disk and stick scripts run are named in the root Makefile, which
# needs them before this point: the MBR and GUID table writers, which
# krffs/mkdisk.sh and tools/image/mkdisk_grub.sh ask make for when run alone;
# the stick image's judge, linked with the kernel's own MBR reader so the rules
# it applies are the kernel's; and the exFAT builder and reader, which the exfat
# suite uses too and which the sticks' volume is written with. What builds them
# is here.
$(MKMBR): tools/image/mkmbr.c tools/image/host_io.h
	@mkdir -p $(dir $@)
	$(HOST_LINK)
$(MKGPT): tools/image/mkgpt.c tools/image/host_io.h
	@mkdir -p $(dir $@)
	$(HOST_LINK)
$(FATCHAINS): tools/image/fatchains.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)
$(GRUBEMBED): tools/image/grubembed.c utils/grubslot.c utils/grubslot.h utils/bootslot.h
	@mkdir -p $(dir $@)
	$(HOST_LINK)
$(STICKCHECK): tools/image/stickcheck.c rach2/sys/block/mbr.c rach2/sys/block/mbr.h
	@mkdir -p $(dir $@)
	$(HOST_LINK) -I rach2/sys -I rach2/sys/lib
$(MKEXFATFIXTURE): tests/host/mkexfatfixture.c tests/host/exfat_upcase.inc tools/image/host_io.h \
                   tools/etude/include/etude/args.h
	@mkdir -p $(dir $@)
	$(HOST_LINK)

# The bootable ISOs of the metal and recovery images (tools/image/mkiso.sh):
# each embeds its kernel and RAM image as GRUB modules under the pinned GRUB
# artifacts. The recovery ISO takes the recovery image's name, with the key
# tag when this tree has a key.
$(IMAGES_DIR)/rach2-metal.iso: $(METAL_KERNEL) $(METAL_IMAGE) tools/image/mkiso.sh $(GRUB_FILES) \
                               $(BINFIND) $(SHA256TOOL)
	RACH2_ARCH=$(ARCH) sh tools/image/mkiso.sh rach2-metal
$(IMAGES_DIR)/rach2-term.iso: $(METAL_KERNEL) $(TERM_IMAGE) tools/image/mkiso.sh $(GRUB_FILES) \
                              $(BINFIND) $(SHA256TOOL)
	RACH2_ARCH=$(ARCH) sh tools/image/mkiso.sh rach2-term
$(RECOVERY_ISO): $(RECOVERY_KERNEL) $(RECOVERY_IMAGE) tools/image/mkiso.sh tools/image/keyname.sh \
                 $(GRUB_FILES) $(BINFIND) $(SHA256TOOL)
	@sh tools/image/keyname.sh $@
	RACH2_ARCH=$(ARCH) sh tools/image/mkiso.sh $(RECOVERY_NAME)

# The stick image (tools/image/mkstick.sh): the metal hybrid ISO followed by
# an exFAT volume, judged whole by stickcheck and walked by mkexfatfixture.
STICK_IMAGE = $(IMAGES_DIR)/rach2-stick.img
rach2-stick-image: $(STICK_IMAGE)
$(STICK_IMAGE): $(IMAGES_DIR)/rach2-metal.iso tools/image/mkstick.sh $(MKEXFATFIXTURE) $(MKMBR) $(STICKCHECK)
	sh tools/image/mkstick.sh $(IMAGES_DIR)/rach2-metal.iso $@ $(MKEXFATFIXTURE) $(MKMBR) $(STICKCHECK)

# The term stick: the same layout around the term ISO, whose system is the
# metal one with term as its console, its font, Doom and the WAD in RAM. Its
# SHA-256 is written beside it, for the check after it is written to a stick.
TERM_STICK = $(IMAGES_DIR)/rach2-term-stick.img
rach2-term-stick: $(TERM_STICK)
$(TERM_STICK): $(IMAGES_DIR)/rach2-term.iso tools/image/mkstick.sh $(MKEXFATFIXTURE) $(MKMBR) $(STICKCHECK) \
               $(SHA256TOOL)
	sh tools/image/mkstick.sh $(IMAGES_DIR)/rach2-term.iso $@ $(MKEXFATFIXTURE) $(MKMBR) $(STICKCHECK)
	cd $(dir $@) && $(abspath $(SHA256TOOL)) $(notdir $@) > $(notdir $@).sha256

# The install stick (tools/image/mkinstallstick.sh): the recovery ISO followed
# by an exFAT volume with the sealed disk, its manifest, the root update image
# and 256 MiB for metadata and saved sectors. The stick
# takes the recovery ISO's name with it: a stick whose recovery answers this
# tree's key is not the stick anybody else runs.
INSTALL_STICK = $(IMAGES_DIR)/rach2-install-stick$(RECOVERY_KEY_TAG).img
rach2-install-stick: $(INSTALL_STICK)
$(INSTALL_STICK): $(RECOVERY_ISO) $(SEALED_DISK) $(SEALED_EXT2) mk/images.mk tools/image/mkinstallstick.sh \
                  $(MKEXFATFIXTURE) $(MKMBR) $(STICKCHECK) $(SHA256TOOL)
	@sh tools/image/keyname.sh $@
	sh tools/image/mkinstallstick.sh $(RECOVERY_ISO) $(SEALED_DISK) $@ \
	    $(MKEXFATFIXTURE) $(MKMBR) $(STICKCHECK) $(SEALED_EXT2) 256
.PHONY: rach2-stick-image rach2-term-stick rach2-install-stick

# Tailscale's own static programs (vendor/tailscale/Readme.md), a package
# for either architecture that an image selects. The step downloads the
# vendor's archive, checks it, and stages the programs, plain and compressed,
# with the notices and the CA bundle.
TAILSCALE_STAMP = $(ARCH_BUILD)/vendor-work/tailscale/.stamp
TAILSCALE_STAGE = $(VENDOR_STAGE)/tailscale
TAILSCALE_OUTPUTS = $(addprefix $(TAILSCALE_STAGE)/,tailscaled tailscale tailscale.tar.xz LICENSE PATENTS \
                      third-party.txt ca-certificates.crt released)
$(TAILSCALE_STAMP): vendor/tailscale/build_tailscale.sh vendor/tailscale/LICENSE vendor/tailscale/PATENTS \
                    vendor/tailscale/third-party.txt vendor/gnu/fetch.sh vendor/gnu/sources-extra.txt mk/arch.sh \
                    | preflight $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(TAILSCALE_OUTPUTS)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else \
	    $(STEP) -n tailscale -t $@ $(STEP_INPUTS) -o $(TAILSCALE_STAGE) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/tailscale/build_tailscale.sh'; fi
	@for f in $(TAILSCALE_OUTPUTS); do test -s "$$f" || { echo "tailscale: missing output: $$f" >&2; exit 1; }; done
tailscale: $(TAILSCALE_STAMP)

# The runc project's own static runc (vendor/runc/Readme.md), which the check
# of tests/system/containers/runtime/ stages in its root. The step downloads
# the program, checks it, and stages it with its notices.
RUNC_STAMP = $(ARCH_BUILD)/vendor-work/runc/.stamp
RUNC_STAGE = $(VENDOR_STAGE)/runc
RUNC_OUTPUTS = $(addprefix $(RUNC_STAGE)/,runc LICENSE NOTICE)
$(RUNC_STAMP): vendor/runc/build_runc.sh vendor/runc/LICENSE vendor/runc/NOTICE mk/arch.sh \
               | preflight $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(RUNC_OUTPUTS)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else \
	    $(STEP) -n runc -t $@ $(STEP_INPUTS) -o $(RUNC_STAGE) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/runc/build_runc.sh'; fi
	@for f in $(RUNC_OUTPUTS); do test -s "$$f" || { echo "runc: missing output: $$f" >&2; exit 1; }; done
runc: $(RUNC_STAMP)

# The metal RAM image with Tailscale in userspace mode: the metal manifest
# with vendor/tailscale/tailscale.manifest after it, which any other RAM
# image takes in the same way. The joined manifest keeps the metal one's
# name, by which the set-id guard finds its declarations. The image is 48 MiB,
# under the 64 the kernel maps, and keeps the room the metal image does.
TAILSCALE_MANIFEST = $(IMAGES_DIR)/rach2-tailscale/rach2-metal.manifest
TAILSCALE_IMAGE = $(IMAGES_DIR)/rach2-tailscale.krffs
MANIFEST_DEPS_tailscale := $(shell $(MANIFEST_DEPS) vendor/tailscale/tailscale.manifest)
$(TAILSCALE_MANIFEST): krffs/manifests/rach2-metal.manifest vendor/tailscale/tailscale.manifest
	@mkdir -p $(@D)
	@cat $^ > $@.new && mv $@.new $@
$(TAILSCALE_IMAGE): mk/images.mk $(DEMO_CREDS) $(TAILSCALE_MANIFEST) $(MANIFEST_DEPS_rach2_metal) $(MANIFEST_DEPS_tailscale) \
                    $(TAILSCALE_STAMP) $(IMAGE_TOOLS) | kbd preflight krffs rach2 rach2-metal utils sox_ng check-busybox check-setid check-dropbearmulti
	$(MKIMAGE) $(TAILSCALE_MANIFEST) $@ 48 6144
rach2-tailscale-image: $(TAILSCALE_IMAGE)
$(IMAGES_DIR)/rach2-tailscale.iso: $(METAL_KERNEL) $(TAILSCALE_IMAGE) tools/image/mkiso.sh $(GRUB_FILES) \
                                   $(BINFIND) $(SHA256TOOL)
	RACH2_ARCH=$(ARCH) sh tools/image/mkiso.sh rach2-tailscale
rach2-tailscale-iso: $(IMAGES_DIR)/rach2-tailscale.iso
# The stick: the ISO and an empty volume labelled RACH2, where the node finds
# and keeps its identity.
TAILSCALE_STICK = $(IMAGES_DIR)/rach2-tailscale-stick.img
rach2-tailscale-stick: $(TAILSCALE_STICK)
$(TAILSCALE_STICK): $(IMAGES_DIR)/rach2-tailscale.iso tools/image/mkstick.sh $(MKEXFATFIXTURE) $(MKMBR) $(STICKCHECK)
	sh tools/image/mkstick.sh $(IMAGES_DIR)/rach2-tailscale.iso $@ $(MKEXFATFIXTURE) $(MKMBR) $(STICKCHECK) empty
.PHONY: tailscale runc rach2-tailscale-image rach2-tailscale-iso rach2-tailscale-stick
