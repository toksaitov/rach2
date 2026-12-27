# mk/gnu-image.mk: the GNU system's root (vendor/gnu/Readme.md), the os-real
# system of krffs/manifests/os-real-gnu.manifest with the GNU layer installed
# over it by vendor/gnu/install_root.sh, as an ext4 volume the kernel boots
# with rach2.root=ext2, the name of the driver of all three types. It is not
# part of `all`. 16384 MiB: the desktop, Proton and WebGL sources share the
# root with the compiler and ports, with room for profiles and shader caches.
# The root has the agents GNU_AGENTS names (mk/gnu-agents.mk);
# os-real-gnu-agents.ext2, the root of `tests/run agents`, has every package
# the layer has.
#
# On an x86-64 Linux host the image is built where the GNU layer is. Its
# prerequisites are those of os-real's ext2 image, less Dropbear, with the
# overlay, the list with the CA bundle's digest, the stamps of the
# layer, and the list and the stamps of the agents' packages it has. On any
# other host, or wherever GNU_TOOLING is set to a word, the layer and the
# image are built in etude's tooling machine by vendor/gnu/tooling_image.sh,
# on a disk that keeps the layer's build tree between its jobs. There the
# stamps are on that disk, where only the machine's make reads them, so the
# image depends on what they depend on instead: the sources of each stamp,
# ports.link, and the recipe of each agents' package it has. The host builds
# the products the manifest stages, etude, which runs the machine, and the
# digest tool that checks the image the machine sends back.
#
# os-real-gnu.ext2 for x86-64 made on that host also has IGT's tests and
# VK-GL-CTS (mk/gnu-extra.mk), which install_root.sh stages when GNU_IGT and
# GNU_VK_GL_CTS are 1, and so does gnu-test.ext2, the volume of the disk the
# machine cases boot, the igt suite's among them, which removes it
# (tests/system/suites.mk); the tooling machine cannot run the builder guest,
# so an image it makes has neither. Both have the rebuilt Weston on that
# host (gnu-weston), which install_games.sh stages when GNU_WESTON is 1.
# The x86-64 root, the gnu-test image and the agents' root have the i386
# layer (vendor/gnu/Readme.md, The i386 layer) unless GNU_I386 is 0, which
# makes the root of the pure 64-bit profile; the i686 root has none to leave
# out. GNU_I386_OPTION holds the choice, rewritten only when it changes, so
# that an image made the other way is made again.
GNU_I386 ?= 1
GNU_I386_ON = $(if $(filter x86_64,$(ARCH)),$(filter 1,$(GNU_I386)))
GNU_I386_OPTION = $(IMAGES_DIR)/gnu-i386.option
.PHONY: gnu-i386-check
$(GNU_I386_OPTION): gnu-i386-check
	@case "$(GNU_I386)" in 0 | 1) ;; *) echo "gnu: GNU_I386=$(GNU_I386): not 0 or 1" >&2; exit 1 ;; esac
	@mkdir -p $(@D)
	@echo "$(if $(GNU_I386_ON),1,0)" > $@.new
	@if cmp -s $@.new $@; then rm -f $@.new; else mv $@.new $@; fi
# The desktops (vendor/gnu/desktops/Readme.md): every root has each directory
# of vendor/gnu/desktops and the session services' tree
# vendor/gnu/desktop/root, with the apps layer's tree vendor/gnu/apps/root
# when GNU_APPS names a package, and on x86-64 the games' desktop entries of
# vendor/gnu/games/applications, which install_games.sh installs. Once
# mk/gnu-desktops.mk defines GNU_DESKTOPS_STAMP, the desktops closure,
# debian/desktops, is installed too, and GNU_APPS_ON names the apps.
# GNU_DESKTOP_DEFAULT names the desktop the supervisor starts when nobody has
# chosen one, and GNU_DESKTOP_AUTOSTART, 0 or 1, whether a boot starts it
# when nobody has said, 1 by default; a boot with rach2.desktop=console on
# its command line starts none. GNU_DESKTOP_ENV gives install_root.sh all
# four, and GNU_PORTAL_WLR, 1 where the root takes the rebuilt
# xdg-desktop-portal-wlr (vendor/gnu/portal-wlr) in place of the desktops
# closure's: on x86-64, where the builder guest runs or the package it built
# is given, as below; GNU_XFW, the same for the rebuilt libxfce4windowing
# (vendor/gnu/libxfce4windowing); and GNU_GLIB, the same on both architectures
# for the rebuilt libgio (vendor/gnu/glib), in every root.
# GNU_DESKTOP_OPTION holds the two, the apps and the list of the trees'
# files, rewritten only when one of them changes, so that a root made with
# other choices, or before a file of the trees was added or removed, is made
# again.
GNU_DESKTOP_DEFAULT ?= xfce
GNU_DESKTOP_AUTOSTART ?= 1
GNU_DESKTOP_FILES := $(shell find vendor/gnu/desktops vendor/gnu/desktop/root vendor/gnu/apps/root \
                                 vendor/gnu/games/applications ! -type d 2>/dev/null | LC_ALL=C sort)
GNU_DESKTOP_OPTION = $(IMAGES_DIR)/gnu-desktop.option
GNU_DESKTOPS_ON = $(if $(GNU_DESKTOPS_STAMP),desktops)
GNU_DESKTOP_ENV = GNU_DESKTOPS=$(GNU_DESKTOPS_ON) GNU_APPS="$(GNU_APPS_ON)" \
                  GNU_DESKTOP_DEFAULT="$(GNU_DESKTOP_DEFAULT)" GNU_DESKTOP_AUTOSTART="$(GNU_DESKTOP_AUTOSTART)" \
                  GNU_PORTAL_WLR=$(GNU_PORTAL_WLR_ON) GNU_XFW=$(GNU_XFW_ON) \
                  GNU_GLIB=$(GNU_GLIB_ON)
.PHONY: gnu-desktop-check
$(GNU_DESKTOP_OPTION): gnu-desktop-check
	@case "$(GNU_DESKTOP_AUTOSTART)" in 0 | 1) ;; *) echo "gnu: GNU_DESKTOP_AUTOSTART=$(GNU_DESKTOP_AUTOSTART): not 0 or 1" >&2; exit 1 ;; esac
	@mkdir -p $(@D)
	@printf '%s\n' "default $(GNU_DESKTOP_DEFAULT)" "autostart $(GNU_DESKTOP_AUTOSTART)" "apps $(GNU_APPS_ON)" \
	    $(GNU_DESKTOP_FILES) > $@.new
	@if cmp -s $@.new $@; then rm -f $@.new; else mv $@.new $@; fi
GNU_TOOLING ?= $(if $(filter Linux_x86_64,$(shell uname -s)_$(shell uname -m)),,yes)
# The type of os-real-gnu.ext2, the machine's root, whatever the file is
# called: ext2, ext3 or ext4. An update writes this image over a machine's
# partition 3, which has its type from then on.
GNU_ROOT_TYPE = ext4
OS_REAL_GNU_EXT2 = $(IMAGES_DIR)/os-real-gnu.ext2
OS_REAL_GNU_AGENTS_EXT2 = $(IMAGES_DIR)/os-real-gnu-agents.ext2
GNU_TEST_EXT2 = $(IMAGES_DIR)/gnu-test.ext2
GNU_IMAGE_STAMPS = $(GNU_PORTS_STAMP) $(GNU_NATIVE_STAMP) $(GNU_GDB_STAMP) \
                   $(GNU_JS_STAMP) $(GNU_DEBIAN_STAMP) $(GNU_PROTON_STAMP) $(GNU_WEBGL_STAMP) \
                   $(GNU_VENUS_STAMP) $(GNU_VA_STAMP) $(GNU_GAMES_STAMP) $(if $(GNU_I386_ON),$(GNU_I386_STAMP)) \
                   $(if $(filter x86_64,$(ARCH)),$(GNU_KVM_STAMP)) $(GNU_DESKTOPS_STAMP) $(GNU_APPS_STAMP)
# The native games' replays, which install_games.sh copies into the root.
GNU_GAMES_REPLAYS = $(shell find vendor/gnu/games/replays -type f 2>/dev/null)
GNU_IMAGE_DEPS = mk/gnu-image.mk $(GNU_I386_OPTION) $(GNU_DESKTOP_OPTION) $(GNU_DESKTOP_FILES) $(DEMO_CREDS) \
                 tools/image/mkext2.sh vendor/gnu/install_root.sh vendor/gnu/fetch.sh \
                 $(wildcard vendor/gnu/desktop/*) $(wildcard vendor/gnu/games/*.sh) \
                 $(wildcard vendor/gnu/games/*.sha256) $(GNU_GAMES_REPLAYS) vendor/gnu/kvm/install_kvm.sh \
                 $(wildcard vendor/gnu/games/applications/*.desktop) \
                 tests/system/fakeapi/native/wsclient.c tests/cases/host/products.mk bed/vtestrelay.c \
                 bed/ivshmemd.c rach2/sys/virtio/vgpushm.h \
                 vendor/gnu/sources-extra.txt $(GNU_IMAGE_STAMPS) $(IMAGE_TOOLS) $(MAN_ALL)
# LOGINS names a directory of logins laid out from the machine's root, as
# tools/dev/machine_logins.sh pull writes one, such as
# ~/Desktop/rach2-agent-creds: os-real-gnu.ext2, the machine's root, and no
# test image, has its root/ staged in /root by tools/image/stage_logins.sh.
# The stamp holds that script's digest of what it stages, `none` without
# LOGINS, and is rewritten only when it changes, so that a root staged with
# other logins, or with none, is made again.
LOGINS ?=
GNU_LOGINS_STAMP = $(IMAGES_DIR)/os-real-gnu.logins
GNU_STAGE_LOGINS = $(if $(LOGINS),sh tools/image/stage_logins.sh $@ "$(LOGINS)")
# The phony prerequisite runs the comparison at every make.
.PHONY: gnu-logins-check
$(GNU_LOGINS_STAMP): gnu-logins-check
	@mkdir -p $(@D)
	@sh tools/image/stage_logins.sh --digest "$(LOGINS)" > $@.new
	@if cmp -s $@.new $@; then rm -f $@.new; else mv $@.new $@; fi
GNU_IMAGE_ORDER = sox_ng kbd preflight krffs rach2 utils check-busybox check-tcc check-pdpmake check-setid \
                  tailscale check-e2fsck tools/etude/guest ports/doom term unifont

# A layer built in this copy is removed before any of its stamps is built
# (mk/gnu.mk); every fragment has added its stamps by now.
ifneq ($(GNU_IN_COPY),)
$(GNU_STEP_STAMPS) $(GNU_AGENTS_ALL_STAMPS): gnu-in-copy
endif

.PHONY: gnu-image os-real-gnu-ext2 os-real-gnu-agents-ext2
gnu-image: os-real-gnu-ext2
# gnu-test.ext2 is staged from os-real-gnu.manifest less the lines of /src:
# the sources of the kernel, the utilities, ish and term, from which an
# installed machine builds its own, and which no case that boots the image
# reads. With them, every change to the kernel's sources would make the image
# again. The filtered manifest is rewritten only when it changes. It keeps
# the root's name, by which the set-id guard finds its declarations
# (tools/inspect/setid.allow), where the files of /src are optional.
GNU_ROOT_MANIFEST = krffs/manifests/os-real-gnu.manifest
GNU_TEST_MANIFEST = $(IMAGES_DIR)/gnu-test/os-real-gnu.manifest
GNU_TEST_MANIFEST_FILTER = awk '$$1 !~ /^\#/ && ($$3 == "/src" || index($$3, "/src/") == 1) { next } { print }'
MANIFEST_DEPS_gnu_test := $(shell $(GNU_TEST_MANIFEST_FILTER) $(GNU_ROOT_MANIFEST) | $(MANIFEST_DEPS) -)
GNU_ROOT_MANIFEST_DEPS = $(GNU_ROOT_MANIFEST) $(MANIFEST_DEPS_os_real_gnu)
GNU_TEST_MANIFEST_DEPS = $(GNU_TEST_MANIFEST) $(MANIFEST_DEPS_gnu_test)
$(GNU_TEST_MANIFEST): $(GNU_ROOT_MANIFEST) mk/gnu-image.mk
	@mkdir -p $(@D)
	@$(GNU_TEST_MANIFEST_FILTER) $(GNU_ROOT_MANIFEST) > $@.new
	@if cmp -s $@.new $@; then rm -f $@.new; else mv $@.new $@; fi

# Nor are the helper's products (mk/gnu-host-products.mk), the cases' compiled
# controllers, etude and the KRFFS tools, or the GNU host checks of the x86-64
# helper (mk/gnu-host-checks.mk), which compile the kernel's sources and every
# case's: both change with ordinary work. gnu-host-products.tar holds
# the files of the products' directory, and gnu-host-checks.tar the checks'
# directory, host-checks; the cases that read them attach each as a raw disk
# and unpack it into /host-products (tests/cases/host/Readme.md). The image
# has only fstool there, which install_root.sh compiles from its one source.
GNU_HOST_PRODUCTS_TAR = $(IMAGES_DIR)/gnu-host-products.tar
GNU_HOST_CHECKS_TAR = $(IMAGES_DIR)/gnu-host-checks.tar

os-real-gnu-ext2: $(OS_REAL_GNU_EXT2)
os-real-gnu-agents-ext2: $(OS_REAL_GNU_AGENTS_EXT2)

ifeq ($(GNU_TOOLING),)
# The builder guest that makes IGT, VK-GL-CTS and Weston runs under QEMU: a
# Linux host without it, such as the Windows collection machine, makes the
# images without them, as the tooling machine does.
GNU_BUILDER_ON ?= $(if $(filter x86_64,$(ARCH)),$(if $(shell command -v qemu-system-x86_64 2>/dev/null),1))
GNU_IGT_ON = $(GNU_BUILDER_ON)
# Every x86-64 root with the desktops closure takes the rebuilt portal-wlr
# there; without the guest, one takes it when vendor/gnu/downloads has the
# package a build made there, which the step stages, and keeps Debian's
# otherwise.
GNU_PORTAL_WLR_GIVEN = $(if $(GNU_BUILDER_ON),,$(if $(filter x86_64,$(ARCH)),$(wildcard $(GNU_PORTAL_WLR_DEB))))
GNU_PORTAL_WLR_ON = $(if $(GNU_DESKTOPS_STAMP),$(if $(GNU_BUILDER_ON)$(GNU_PORTAL_WLR_GIVEN),1))
GNU_IMAGE_STAMPS += $(if $(GNU_PORTAL_WLR_ON),$(GNU_PORTAL_WLR_STAMP))
ifneq ($(GNU_PORTAL_WLR_GIVEN),)
GNU_PORTAL_WLR_STAGE = stage vendor/gnu/downloads
$(GNU_PORTAL_WLR_STAMP): $(GNU_PORTAL_WLR_DEB)
endif
# The rebuilt libxfce4windowing, in the same way.
GNU_XFW_GIVEN = $(if $(GNU_BUILDER_ON),,$(if $(filter x86_64,$(ARCH)),$(wildcard $(GNU_XFW_DEB))))
GNU_XFW_ON = $(if $(GNU_DESKTOPS_STAMP),$(if $(GNU_BUILDER_ON)$(GNU_XFW_GIVEN),1))
GNU_IMAGE_STAMPS += $(if $(GNU_XFW_ON),$(GNU_XFW_STAMP))
ifneq ($(GNU_XFW_GIVEN),)
GNU_XFW_STAGE = stage vendor/gnu/downloads
$(GNU_XFW_STAMP): $(GNU_XFW_DEB)
endif
# The rebuilt libgio, in the same way in every root of both architectures.
GNU_GLIB_BUILD = $(shell command -v qemu-system-x86_64 2>/dev/null)
GNU_GLIB_GIVEN = $(if $(GNU_GLIB_BUILD),,$(if $(filter-out $(wildcard $(GNU_GLIB_LIBS)),$(GNU_GLIB_LIBS)),,1))
GNU_GLIB_ON = $(if $(GNU_GLIB_BUILD)$(GNU_GLIB_GIVEN),1)
GNU_IMAGE_STAMPS += $(if $(GNU_GLIB_ON),$(GNU_GLIB_STAMP))
ifneq ($(GNU_GLIB_GIVEN),)
GNU_GLIB_STAGE = stage vendor/gnu/downloads
$(GNU_GLIB_STAMP): $(GNU_GLIB_LIBS)
endif
$(GNU_TEST_EXT2): $(GNU_IMAGE_DEPS) $(GNU_TEST_MANIFEST_DEPS) $(GNU_AGENTS_LIST) $(GNU_AGENTS_STAMPS) \
    $(GNU_SANITIZERS_STAMP) $(GNU_FSTOOLS_STAMP) tests/cases/host/fstool.c \
    $(if $(GNU_IGT_ON),$(GNU_IGT_STAMP) $(GNU_VK_GL_CTS_STAMP) $(GNU_WESTON_STAMP)) | $(GNU_IMAGE_ORDER)
	RACH2_ARCH=$(ARCH) GNU_AGENTS="$(GNU_AGENTS_ON)" $(GNU_DESKTOP_ENV) GNU_TEST_PRODUCTS=1 GNU_I386=$(GNU_I386_ON) \
	    GNU_IGT=$(GNU_IGT_ON) GNU_VK_GL_CTS=$(GNU_IGT_ON) GNU_WESTON=$(GNU_IGT_ON) \
	    sh tools/image/mkext2.sh --overlay vendor/gnu/install_root.sh \
	    $(GNU_TEST_MANIFEST) $@ 24576

$(OS_REAL_GNU_EXT2): $(GNU_IMAGE_DEPS) $(GNU_ROOT_MANIFEST_DEPS) $(GNU_AGENTS_LIST) $(GNU_AGENTS_STAMPS) $(GNU_LOGINS_STAMP) \
                     $(if $(GNU_IGT_ON),$(GNU_IGT_STAMP) $(GNU_VK_GL_CTS_STAMP) $(GNU_WESTON_STAMP)) tools/image/stage_logins.sh | $(GNU_IMAGE_ORDER)
	RACH2_ARCH=$(ARCH) GNU_AGENTS="$(GNU_AGENTS_ON)" $(GNU_DESKTOP_ENV) GNU_IGT=$(GNU_IGT_ON) GNU_VK_GL_CTS=$(GNU_IGT_ON) GNU_WESTON=$(GNU_IGT_ON) \
	    GNU_I386=$(GNU_I386_ON) sh tools/image/mkext2.sh --type $(GNU_ROOT_TYPE) \
	    --overlay vendor/gnu/install_root.sh krffs/manifests/os-real-gnu.manifest $@ 16384
	$(GNU_STAGE_LOGINS)

$(OS_REAL_GNU_AGENTS_EXT2): $(GNU_IMAGE_DEPS) $(GNU_ROOT_MANIFEST_DEPS) $(GNU_AGENTS_ALL_LIST) $(GNU_AGENTS_ALL_STAMPS) | $(GNU_IMAGE_ORDER)
	RACH2_ARCH=$(ARCH) GNU_AGENTS="$(GNU_AGENTS_ALL)" $(GNU_DESKTOP_ENV) GNU_APPS= GNU_I386=$(GNU_I386_ON) sh tools/image/mkext2.sh \
	    --overlay vendor/gnu/install_root.sh krffs/manifests/os-real-gnu.manifest $@ 16384

# Each directory is a link into the step store; the archive takes what it
# names, the store's own links kept as links, as cp -a kept them in the root.
$(GNU_HOST_PRODUCTS_TAR): $(GNU_HOST_PRODUCTS_STAMP)
	@mkdir -p $(@D)
	rm -f $@.tmp
	out=$$(pwd)/$@.tmp && cd $(GNU_OUT)/host-products/ && tar --format=ustar -cf "$$out" -- *
	mv $@.tmp $@

$(GNU_HOST_CHECKS_TAR): $(GNU_HOST_CHECKS_STAMP)
	@mkdir -p $(@D)
	rm -f $@.tmp
	dir=$$(readlink -f $(GNU_OUT)/host-checks) && \
	    tar --format=ustar -C "$$(dirname "$$dir")" -cf $@.tmp "$$(basename "$$dir")"
	mv $@.tmp $@
else
# The tooling machine runs no builder guest, so an x86-64 root with the
# desktops closure takes the rebuilt portal-wlr as the package a build made
# where the guest runs, copied to vendor/gnu/downloads, which
# tooling_image.sh gives the job.
GNU_PORTAL_WLR_ON = $(if $(GNU_DESKTOPS_STAMP),$(if $(filter x86_64,$(ARCH)),1))
GNU_PORTAL_WLR_INPUTS = $(if $(GNU_PORTAL_WLR_ON),$(GNU_PORTAL_WLR_DEB) vendor/gnu/portal-wlr/build_portal_wlr.sh \
                            vendor/gnu/portal-wlr/debs.sha256)
$(GNU_PORTAL_WLR_DEB):
	@echo "gnu: portal-wlr: no $@, the rebuilt portal the x86-64 desktops take; copy" \
	    "build/x86_64/vendor/gnu/work/portal-wlr/debs/$(@F) here from a clone on an x86-64 Linux host" \
	    "that ran make ARCH=x86_64 gnu-portal-wlr" >&2
	@exit 1
# The rebuilt libxfce4windowing, in the same way.
GNU_XFW_ON = $(if $(GNU_DESKTOPS_STAMP),$(if $(filter x86_64,$(ARCH)),1))
GNU_XFW_INPUTS = $(if $(GNU_XFW_ON),$(GNU_XFW_DEB) vendor/gnu/libxfce4windowing/build_libxfce4windowing.sh \
                     vendor/gnu/libxfce4windowing/debs.sha256)
$(GNU_XFW_DEB):
	@echo "gnu: libxfce4windowing: no $@, the rebuilt library the x86-64 Xfce takes; copy" \
	    "build/x86_64/vendor/gnu/work/libxfce4windowing/debs/$(@F) here from a clone on an x86-64 Linux host" \
	    "that ran make ARCH=x86_64 gnu-libxfce4windowing" >&2
	@exit 1
# The rebuilt libgio, when vendor/gnu/downloads has both libraries, copied from
# build/x86_64/vendor/gnu/work/glib/libs of such a clone; without them the root
# keeps Debian's.
GNU_GLIB_ON = $(if $(filter-out $(wildcard $(GNU_GLIB_LIBS)),$(GNU_GLIB_LIBS)),,1)
GNU_GLIB_INPUTS = $(if $(GNU_GLIB_ON),$(GNU_GLIB_LIBS) vendor/gnu/glib/build_glib.sh vendor/gnu/glib/libs.sha256)
GNU_TOOLING_DEPS = $(filter-out $(GNU_IMAGE_STAMPS),$(GNU_IMAGE_DEPS)) \
                   $(sort $(GNU_TOOLCHAIN_SOURCES) $(GNU_PORTS_SOURCES) $(GNU_NATIVE_SOURCES) \
                          $(GNU_GDB_SOURCES) $(GNU_JS_SOURCES) $(GNU_DEBIAN_SOURCES) $(GNU_PROTON_SOURCES) \
                          $(GNU_WEBGL_SOURCES) $(GNU_VENUS_SOURCES) $(GNU_VA_SOURCES) $(GNU_GAMES_SOURCES) $(if $(GNU_I386_ON),$(GNU_I386_SOURCES)) \
                          $(if $(filter x86_64,$(ARCH)),$(GNU_KVM_SOURCES)) $(GNU_DESKTOPS_SOURCES) \
                          $(GNU_APPS_SOURCES)) \
                   $(GNU_PORTS_LINK) vendor/gnu/tooling_image.sh vendor/gnu/tooling_job.sh \
                   tools/setup/elfwrap.sh
GNU_TOOLING_ORDER = $(GNU_IMAGE_ORDER) $(ETUDE) $(SHA256TOOL)
GNU_AGENTS_RECIPES = $(patsubst %,vendor/gnu/agents/packages/%.sh,$(filter $(GNU_AGENTS_ALL),$(GNU_AGENTS_ON)))
GNU_AGENTS_ALL_RECIPES = $(patsubst %,vendor/gnu/agents/packages/%.sh,$(GNU_AGENTS_ALL))

$(GNU_TEST_EXT2): $(GNU_TOOLING_DEPS) $(GNU_TEST_MANIFEST_DEPS) $(GNU_AGENTS_LIST) $(GNU_AGENTS_RECIPES) \
    $(GNU_SANITIZER_SOURCES) $(GNU_FSTOOLS_SOURCES) tests/cases/host/fstool.c $(GNU_PORTAL_WLR_INPUTS) $(GNU_XFW_INPUTS) $(GNU_GLIB_INPUTS) \
    $(if $(GNU_AGENTS_RECIPES),$(GNU_AGENTS_SOURCES)) | $(GNU_TOOLING_ORDER)
	RACH2_ARCH=$(ARCH) GNU_AGENTS="$(GNU_AGENTS_ON)" $(GNU_DESKTOP_ENV) GNU_LINK="$(GNU_LINK)" GNU_I386=$(GNU_I386_ON) \
	    GNU_TEST_PRODUCTS=1 GNU_MANIFEST=$(GNU_TEST_MANIFEST) MUSL_CRYPT_SRC=$(MUSL_CRYPT_SRC) \
	    sh vendor/gnu/tooling_image.sh $@ 24576

# The tooling machine writes each archive to a disk of the size given, and the
# rest of the file is zeros, past the archive's end.
$(GNU_HOST_PRODUCTS_TAR): $(GNU_TOOLING_DEPS) $(GNU_AGENTS_LIST) $(GNU_AGENTS_RECIPES) \
    $(GNU_SANITIZER_SOURCES) $(GNU_HOST_PRODUCTS_SOURCES) \
    $(if $(GNU_AGENTS_RECIPES),$(GNU_AGENTS_SOURCES)) | $(GNU_TOOLING_ORDER)
	RACH2_ARCH=$(ARCH) GNU_AGENTS="$(GNU_AGENTS_ON)" GNU_LINK="$(GNU_LINK)" GNU_I386=$(GNU_I386_ON) \
	    GNU_TEST_PRODUCTS=1 MUSL_CRYPT_SRC=$(MUSL_CRYPT_SRC) \
	    sh vendor/gnu/tooling_image.sh $@ 256

$(GNU_HOST_CHECKS_TAR): $(GNU_TOOLING_DEPS) $(GNU_AGENTS_LIST) $(GNU_AGENTS_RECIPES) \
    $(GNU_SANITIZER_SOURCES) $(GNU_HOST_PRODUCTS_SOURCES) $(GNU_HOST_CHECKS_SOURCES) \
    build/tests/host-suite/tools/exfat_external/exfat_external.img \
    $(if $(GNU_AGENTS_RECIPES),$(GNU_AGENTS_SOURCES)) | $(GNU_TOOLING_ORDER)
	RACH2_ARCH=$(ARCH) GNU_AGENTS="$(GNU_AGENTS_ON)" GNU_LINK="$(GNU_LINK)" GNU_I386=$(GNU_I386_ON) \
	    GNU_TEST_PRODUCTS=1 MUSL_CRYPT_SRC=$(MUSL_CRYPT_SRC) \
	    sh vendor/gnu/tooling_image.sh $@ 2048

$(OS_REAL_GNU_EXT2): $(GNU_TOOLING_DEPS) $(GNU_ROOT_MANIFEST_DEPS) $(GNU_AGENTS_LIST) $(GNU_AGENTS_RECIPES) \
                     $(if $(GNU_AGENTS_RECIPES),$(GNU_AGENTS_SOURCES)) $(GNU_LOGINS_STAMP) \
                     tools/image/stage_logins.sh $(GNU_PORTAL_WLR_INPUTS) $(GNU_XFW_INPUTS) $(GNU_GLIB_INPUTS) | $(GNU_TOOLING_ORDER)
	RACH2_ARCH=$(ARCH) GNU_AGENTS="$(GNU_AGENTS_ON)" $(GNU_DESKTOP_ENV) GNU_LINK="$(GNU_LINK)" GNU_I386=$(GNU_I386_ON) \
	    GNU_ROOT_TYPE=$(GNU_ROOT_TYPE) MUSL_CRYPT_SRC=$(MUSL_CRYPT_SRC) sh vendor/gnu/tooling_image.sh $@ 16384
	$(GNU_STAGE_LOGINS)

$(OS_REAL_GNU_AGENTS_EXT2): $(GNU_TOOLING_DEPS) $(GNU_ROOT_MANIFEST_DEPS) $(GNU_AGENTS_ALL_LIST) $(GNU_AGENTS_ALL_RECIPES) \
                            $(GNU_AGENTS_SOURCES) $(GNU_PORTAL_WLR_INPUTS) $(GNU_XFW_INPUTS) $(GNU_GLIB_INPUTS) | $(GNU_TOOLING_ORDER)
	RACH2_ARCH=$(ARCH) GNU_AGENTS="$(GNU_AGENTS_ALL)" $(GNU_DESKTOP_ENV) GNU_APPS= GNU_LINK="$(GNU_LINK)" GNU_I386=$(GNU_I386_ON) \
	    MUSL_CRYPT_SRC=$(MUSL_CRYPT_SRC) sh vendor/gnu/tooling_image.sh $@ 16384
endif

# `make machine`: everything an installed machine is given, in one target, so
# that no part of it is left from an older build: the kernel, the recovery
# kernel with its checks, the recovery image with this tree's key in it, and
# the GNU root. `all` builds neither recovery part, so a machine given `all`'s
# products could have a recovery system older than its kernel. The key is
# minted by a make of its own, because make reads the recovery image's name,
# which says whether it has a key, when it starts. The GNU root is built as
# the rules above say, with LOGINS staged in it when given.
.PHONY: machine
machine:
	$(MAKE) --no-print-directory recovery-key
	$(MAKE) --no-print-directory rach2 rach2-recovery rach2-recovery-image os-real-gnu-ext2
