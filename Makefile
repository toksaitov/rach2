# Makefile: the build of Rach2, from the kernel and the guest programs to the
# images a machine or an emulator boots.
#
# The RAM-disk images are files of their own under build/images/: `test`, the
# test programs the suites run; `os-simple`, a small Unix of this project's
# own login, shell and tools; and `os-real`, the same jobs done by the
# programs a real system ships: BusyBox, Dropbear, Doom, and TinyCC with
# pdpmake to drive it. os-real is also built as an ext2 volume.
#
# The build checks its own tools; `sh tools/setup/doctor.sh` reports on the
# wider machine.
#   make            the kernel, the host tools, the guest programs, the
#                   vendored userland, Doom, the three RAM images and os-real's
#                   ext2 volume. The first build compiles the six vendored
#                   projects and takes minutes; later ones rebuild only what
#                   changed.
#   make ARCH=x86_64  the same for x86-64, into build/x86_64/; ARCH is i686,
#                   into build/, when it is not given (mk/arch.mk).
#   make test       the style checks, the host tests and the core tier of
#                   suites.
#   tests/run NAME  one named suite (style, host, ssh, all, ...).
#   make isos       a bootable ISO of each image, for real hardware (needs
#                   xorriso).
#   make clean      the in-house build products under build/ and the images.
#   make distclean  that and the builds of the vendored projects.

# rach2/run.sh <test|os-simple|os-real> boots a built image; the build runs no
# QEMU.

# An enrolled site's installed launcher reserves the whole temporary run,
# including recursive builds, before any ordinary rule is read or executed.
ETUDE_SITE_FILE := $(if $(ETUDE_SITE),$(ETUDE_SITE),/etc/rach2/etude-site)
ETUDE_WRAP := $(if $(filter $(ETUDE_SITE_FILE),$(ETUDE_ADMITTED)),,$(or $(wildcard $(ETUDE_SITE_FILE)),$(if $(filter undefined,$(origin ETUDE_SITE)),,$(ETUDE_SITE_FILE))))
ifeq ($(MAKECMDGOALS),test)
ETUDE_WRAP :=
endif
ifneq ($(ETUDE_WRAP),)
.DEFAULT_GOAL := etude-admitted
.PHONY: etude-admitted $(MAKECMDGOALS)
$(MAKECMDGOALS): etude-admitted ;
etude-admitted:
	+@launcher=$$(sed -n 's/^launcher //p' "$(ETUDE_SITE_FILE)") && \
	    test -n "$$launcher" && test -x "$$launcher" && \
	    exec "$$launcher" build $(MAKE) $(MAKECMDGOALS)
else

# Source data must not be rebuilt by make's built-in .sh-to-program rule.
# In particular, tools/ci/site is configuration, not a copy of site.sh.
%: %.sh

# The architecture (mk/arch.mk): ARCH, and the paths of its build tree
# (ARCH_BUILD) and of its ported musl (ARCH_MUSL). The host programs under
# build/tools and build/krffs serve both architectures and keep their paths.
include mk/arch.mk

# --- components (each builds via its own sub-make) ---
BASE_DIRS = krffs rach2 tests ish utils tools/etude/guest
FULL_DIRS = ports/doom

# --- The vendored projects. Each is built by its own build_*.sh script with
#     its upstream build system, behind a stamp file, so a clean clone builds
#     them with no script run by hand, and each is built again only when its
#     tarball, build script or configuration changes. Each architecture has
#     its own stamps, extracted trees and staged files: an i686 port's work is
#     under vendor/NAME/, an x86-64 port's under build/x86_64/vendor-work/NAME/
#     (ARCH_VENDOR), and the scripts take the architecture from RACH2_ARCH
#     (mk/arch.sh). ---
LIBC_STAMP     = $(ARCH_VENDOR)/musl/.stamp
BUSYBOX_STAMP  = $(ARCH_VENDOR)/busybox/.stamp
DROPBEAR_STAMP = $(ARCH_VENDOR)/dropbear/.stamp
TCC_STAMP      = $(ARCH_VENDOR)/tcc/.stamp
PDPMAKE_STAMP  = $(ARCH_VENDOR)/pdpmake/.stamp
SOX_NG_STAMP = $(ARCH_BUILD)/vendor-work/sox_ng/.stamp
OPENSSL_STAMP = $(ARCH_BUILD)/vendor-work/openssl/.stamp
LIBNL_STAMP = $(ARCH_BUILD)/vendor-work/libnl/.stamp
HOSTAP_STAMP = $(ARCH_BUILD)/vendor-work/hostap/.stamp
IW_STAMP = $(ARCH_BUILD)/vendor-work/iw/.stamp
KBD_STAMP = $(ARCH_BUILD)/vendor-work/kbd/.stamp
E2FSPROGS_STAMP = $(ARCH_VENDOR)/e2fsprogs/.stamp
LIBTSM_STAMP   = $(ARCH_VENDOR)/libtsm/.stamp
# libtsm is built for the host too, for term -H (mk/term.mk); its tree and
# stage are under build/host/, which serves both architectures.
LIBTSM_HOST_STAMP = build/host/vendor-work/libtsm/.stamp
LIBC_OUTPUTS_LIST = $(ARCH_VENDOR)/musl/.outputs
TCC_OUTPUTS_LIST  = $(ARCH_VENDOR)/tcc/.outputs
TCC_VALIDATED     = $(ARCH_VENDOR)/tcc/.validated
PDPMAKE_VALIDATED = $(ARCH_VENDOR)/pdpmake/.validated
# What each port's build script and its stamp rule share: the wrapper every
# port but musl compiles through, and the architecture table both read.
VENDOR_COMMON = vendor/musl/muslgcc mk/arch.sh

# The binaries the build_*.sh scripts stage under build/vendor/, or
# build/x86_64/vendor/, one directory for each project. `make clean` leaves
# build/vendor alone, and only `make distclean` removes it. These files, and
# not the stamps, are the prerequisites of os-real (see the check targets
# below), since a stamp says only that its build ran.
VENDOR_STAGE = $(ARCH_BUILD)/vendor
BUSYBOX_STAGE = $(VENDOR_STAGE)/busybox
TCC_STAGE    = $(VENDOR_STAGE)/tcc
DROPBEAR_STAGE = $(VENDOR_STAGE)/dropbear
PDPMAKE_STAGE = $(VENDOR_STAGE)/pdpmake
SOX_NG_STAGE = $(VENDOR_STAGE)/sox_ng
SOX_NG_OUTPUTS = $(addprefix $(SOX_NG_STAGE)/,sox mode sh COPYING)
# The libraries the Wi-Fi tools link, and the tools.
OPENSSL_STAGE = $(VENDOR_STAGE)/openssl
OPENSSL_OUTPUTS = $(addprefix $(OPENSSL_STAGE)/,lib/libcrypto.a lib/libssl.a LICENSE.txt)
LIBNL_STAGE = $(VENDOR_STAGE)/libnl
LIBNL_OUTPUTS = $(addprefix $(LIBNL_STAGE)/,lib/libnl-3.a lib/libnl-genl-3.a COPYING)
HOSTAP_STAGE = $(VENDOR_STAGE)/hostap
HOSTAP_PROGRAMS = wpa_supplicant wpa_cli wpa_passphrase hostapd hostapd_cli
HOSTAP_OUTPUTS = $(addprefix $(HOSTAP_STAGE)/,$(HOSTAP_PROGRAMS) COPYING)
IW_STAGE = $(VENDOR_STAGE)/iw
IW_OUTPUTS = $(addprefix $(IW_STAGE)/,iw COPYING)
KBD_STAGE = $(VENDOR_STAGE)/kbd
KBD_PROGRAMS = loadkeys dumpkeys setleds kbdrate showkey kbd_mode
KBD_BINS = $(addprefix $(KBD_STAGE)/,$(KBD_PROGRAMS))
E2FSPROGS_STAGE = $(VENDOR_STAGE)/e2fsprogs
LIBTSM_STAGE = $(VENDOR_STAGE)/libtsm
LIBTSM_HOST_STAGE = build/host/vendor/libtsm
# The patched tree the host build extracts, which the host tests compile.
LIBTSM_HOST_TREE = build/host/libtsm-4.8.0
BUSYBOX_BIN  = $(BUSYBOX_STAGE)/busybox
BUSYBOX_SUID_BIN = $(BUSYBOX_STAGE)/busybox-suid
DROPBEAR_BIN = $(VENDOR_STAGE)/dropbear/dropbearmulti
TCC_BIN      = $(TCC_STAGE)/tcc
PDPMAKE_BIN  = $(VENDOR_STAGE)/pdpmake/make
E2FSCK_BIN   = $(VENDOR_STAGE)/e2fsprogs/e2fsck
RESIZE2FS_BIN = $(VENDOR_STAGE)/e2fsprogs/resize2fs
MKE2FS_BIN   = $(VENDOR_STAGE)/e2fsprogs/mke2fs
TUNE2FS_BIN  = $(VENDOR_STAGE)/e2fsprogs/tune2fs
DUMPE2FS_BIN = $(VENDOR_STAGE)/e2fsprogs/dumpe2fs
DEBUGFS_BIN = $(VENDOR_STAGE)/e2fsprogs/debugfs
LIBTSM_A     = $(LIBTSM_STAGE)/lib/libtsm.a
# The archive of libtsm's patched sources, staged for term's guest build.
LIBTSM_SRC_ARCHIVE = $(LIBTSM_STAGE)/libtsm.tar.bz2
LIBTSM_HOST_A = $(LIBTSM_HOST_STAGE)/lib/libtsm.a

# The pinned source tarballs, by the names the build_*.sh scripts check by
# SHA-256. They are named here and not found with $(wildcard), which would drop
# a deleted tarball from the prerequisites and leave its stamp up to date; and
# `distclean` derives the extracted source directories from them.
SOX_NG_TARBALLS = vendor/sox_ng/sox_ng-14.8.1.tar.gz vendor/sox_ng/flac-1.5.0.tar.xz
# OpenSSL's tarball is the GNU layer's download, which build_openssl.sh pins.
LIBNL_TARBALL = vendor/libnl/libnl-3.12.0.tar.gz
LIBNL_UAPI = $(addprefix vendor/libnl/linux-uapi/,asm/byteorder.h asm/errno.h asm/swab.h \
             asm-generic/errno.h asm-generic/errno-base.h linux/bpf_common.h \
             linux/errqueue.h linux/filter.h linux/time_types.h)
HOSTAP_TARBALLS = vendor/hostap/wpa_supplicant-2.12.tar.gz vendor/hostap/hostapd-2.12.tar.gz
IW_TARBALL = vendor/iw/iw-6.17.tar.xz
KBD_TARBALL = vendor/kbd/kbd-2.10.0.tar.xz
KBD_PATCHES = vendor/kbd/patches/series $(wildcard vendor/kbd/patches/*.patch)
LIBC_TARBALL     = vendor/musl/musl-1.2.5.tar.gz
BUSYBOX_TARBALL  = vendor/busybox/busybox-1.36.1.tar.bz2
DROPBEAR_TARBALL = vendor/dropbear/dropbear-2022.83.tar.bz2
TCC_TARBALL      = vendor/tcc/tcc-0.9.27.tar.bz2
PDPMAKE_TARBALL  = vendor/pdpmake/pdpmake-2.0.4.tgz
PDPMAKE_PATCHES  = vendor/pdpmake/patches/0001-platform-macros.patch
E2FSPROGS_TARBALL = vendor/e2fsprogs/e2fsprogs-1.47.4.tar.gz
E2FSPROGS_PATCHES = vendor/e2fsprogs/patches/series $(wildcard vendor/e2fsprogs/patches/*.patch)
LIBTSM_TARBALL   = vendor/libtsm/libtsm-4.8.0.tar.gz
LIBTSM_PATCHES   = vendor/libtsm/patches/series $(wildcard vendor/libtsm/patches/*.patch)

# The two musl artifacts consumers depend on: the installed static libc the
# cross-compiled userland links against, at a fixed path under the install
# directory, and the extracted source of the SHA-512 crypt, whose path comes
# from the tarball name so the pinned version is written once. The
# host-compiled mkhash and its host test read that source, which is the same
# file in either architecture's tree, so krffs takes it from the tree of the
# architecture being built.
LIBC_A         = $(ARCH_MUSL)/lib/libc.a
MUSL_CRYPT_SRC = $(ARCH_VENDOR)/musl/$(notdir $(LIBC_TARBALL:.tar.gz=))/src/crypt/crypt_sha512.c

# The kernel and the images of this architecture.
KERNEL          = $(ARCH_BUILD)/rach2/kernel
IMAGES_DIR      = $(ARCH_BUILD)/images
TEST_IMAGE      = $(IMAGES_DIR)/test.krffs
OS_SIMPLE_IMAGE = $(IMAGES_DIR)/os-simple.krffs
OS_REAL_IMAGE   = $(IMAGES_DIR)/os-real.krffs
# The type of the os-real system's volume, ext2, ext3 or ext4. The volume's
# name says it, and the GRUB disk's too when it is another than ext2.
ROOT_TYPE       = ext2
ROOT_TYPE_TAG   = $(patsubst %,-%,$(filter-out ext2,$(ROOT_TYPE)))
OS_REAL_EXT2    = $(IMAGES_DIR)/os-real.$(ROOT_TYPE)
METAL_IMAGE     = $(IMAGES_DIR)/rach2-metal.krffs
TERM_IMAGE      = $(IMAGES_DIR)/rach2-term.krffs
OS_REAL_DISK    = $(IMAGES_DIR)/os-real.disk
OS_REAL_GRUB_DISK = $(IMAGES_DIR)/os-real-grub$(ROOT_TYPE_TAG)$(RECOVERY_KEY_TAG).disk
ETUDE_DISK      = $(IMAGES_DIR)/etude-disk.disk
MKIMAGE         = krffs/mkimage.sh
BINFIND         = build/tools/inspect/binfind
CHECKRECOVERY   = build/tools/inspect/check_recovery
ELFCHECK        = build/tools/inspect/elfcheck
SETIDCHECK      = build/tools/inspect/setidcheck
CFGCHECK        = build/tools/inspect/cfgcheck
PROSECHECK      = build/tools/verify/prosecheck
SIZECHECK       = build/tools/verify/sizecheck
ETUDE           = build/tools/etude/etude
GUESTCHECK      = build/tools/verify/guestcheck
SHA256TOOL      = build/tools/verify/sha256
MKDISK          = krffs/mkdisk.sh

# The store of step outputs that every copy on the host shares
# (tools/etude/Readme.md, The step store): /var/cache/rach2-store where that
# directory exists, and none where it does not or where RACH2_STORE is set
# empty. Each stamped step runs through `etude build`: the vendored projects
# here, and the GNU layer in mk/gnu*.mk.
# STEP_INPUTS gives it the rule's prerequisites, a stamp of another step with
# -d and every other file with -i; order-only prerequisites are not inputs,
# nor is gnu-in-copy, the phony target mk/gnu.mk gives to rebuild a step.
RACH2_STORE ?= $(wildcard /var/cache/rach2-store)
STEP            = $(ETUDE) build -s '$(RACH2_STORE)' -a $(ARCH)
STEP_INPUTS     = $(foreach f,$(filter-out gnu-in-copy,$^),$(if $(filter %.stamp,$f),-d,-i) $f)

.PHONY: all clean distclean images musl-programs test preflight check-sources \
        test-image os-simple-image os-real-image os-real-disk \
        rach2-metal rach2-metal-image rach2-term-image \
        rach2-sealed-disk rach2-recovery rach2-recovery-image rach2-lockdep \
        isos test-iso os-simple-iso os-real-iso rach2-metal-iso \
        check-busybox check-setid check-dropbearmulti check-libc check-tcc \
        check-pdpmake check-e2fsck \
        musl busybox dropbear sox_ng openssl libnl hostap iw tcc pdpmake kbd e2fsprogs libtsm \
        libtsm-host $(BASE_DIRS) $(FULL_DIRS)

# The default goal: the images, which bring in the kernel, the guest programs,
# the vendored userland and Doom through their prerequisites, and the host
# tools, the validators that judge the images among them with the programs
# the suites drive machines with. The fixtures, the variant kernels and the
# images only one suite boots are in tests/system/suites.mk, and each suite
# target builds what it uses.
all: images host-tools

# The cached tool check (tools/setup/preflight.sh): a missing build tool fails
# here, named, and a changed one makes the check run again. It is an
# order-only prerequisite of the build entry points, so under `make -j` a host
# tool can compile beside it; what it guards is the compilation that needs the
# cross toolchain. clean and distclean never run it.
preflight:
	@RACH2_ARCH=$(ARCH) ./tools/setup/preflight.sh

all images $(BASE_DIRS) $(FULL_DIRS): | preflight
$(LIBC_STAMP) $(BUSYBOX_STAMP) $(DROPBEAR_STAMP) $(TCC_STAMP) $(PDPMAKE_STAMP) \
    $(E2FSPROGS_STAMP) $(LIBTSM_STAMP) $(SOX_NG_STAMP) $(OPENSSL_STAMP) $(LIBNL_STAMP) \
    $(HOSTAP_STAMP) $(IW_STAMP): | preflight

# A name for each vendored project's stamp.
musl: $(LIBC_STAMP)
busybox: $(BUSYBOX_STAMP)
dropbear: $(DROPBEAR_STAMP)
sox_ng: $(SOX_NG_STAMP)
openssl: $(OPENSSL_STAMP)
libnl: $(LIBNL_STAMP)
hostap: $(HOSTAP_STAMP)
iw: $(IW_STAMP)
tcc: $(TCC_STAMP)
pdpmake: $(PDPMAKE_STAMP)
kbd: $(KBD_STAMP)
e2fsprogs: $(E2FSPROGS_STAMP)
libtsm: $(LIBTSM_STAMP)
libtsm-host: $(LIBTSM_HOST_STAMP)

include mk/dryrun.mk

# --- The stamp rules. Each removes the stamp and the binary it expects,
#     runs its build script through `etude build`, which takes the outputs
#     from the store instead when it has them and writes the stamp, and then
#     requires a binary that is not empty. The command `etude build` runs
#     checks that binary too, so that the store takes no build without it.
#     With the binary gone first, a script that exits 0 without staging one
#     cannot pass on an old one; with the stamp gone first, any failure leaves
#     no stamp, so the next make tries again. .DELETE_ON_ERROR removes a
#     stamp whose last check fails. Each step's key counts the cross compiler
#     and the host's, which builds the projects' own tools. ---
.DELETE_ON_ERROR:

# build_libc.sh applies the patches patches/series names after the extract,
# so the series file and the patches are prerequisites: without them a tree
# whose stamp predates a series edit would keep linking every program against
# the old libc, and an edit to one patch would never be built. The series
# file covers a patch added or removed; the wildcard an edit to one that
# exists.
LIBC_PATCHES = vendor/musl/patches/series $(wildcard vendor/musl/patches/*.patch)

$(LIBC_STAMP): vendor/musl/build_libc.sh mk/arch.sh $(LIBC_TARBALL) $(LIBC_PATCHES) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(LIBC_A)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else t0=$$(date +%s); \
	    $(STEP) -n libc -t $@ -c $(CROSS_PREFIX)gcc -c cc $(STEP_INPUTS) \
	        -o $(ARCH_MUSL) -o $(MUSL_CRYPT_SRC) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/musl/build_libc.sh && test -s $(LIBC_A)' && \
	    echo "libc: result: done in $$(($$(date +%s)-t0))s"; fi
	@test -s $(LIBC_A) || { echo "libc: build produced no libc.a" >&2; exit 1; }
	@{ find $(ARCH_MUSL) -type f | sort; echo $(MUSL_CRYPT_SRC); } > $(LIBC_OUTPUTS_LIST)

# The patches are a prerequisite for the same reason musl's are:
# `build_busybox.sh` applies everything under vendor/busybox/patches/ after it
# extracts, so a stamp that did not depend on them would keep shipping a binary
# built from the patch before the edit. The directory is a prerequisite beside
# the wildcard: the wildcard notices an edit to a patch that exists, and the
# directory's own timestamp notices one being added or taken away, including the
# last one.
BUSYBOX_PATCHES = vendor/busybox/patches $(wildcard vendor/busybox/patches/*.patch)

$(BUSYBOX_STAMP): vendor/busybox/build_busybox.sh vendor/busybox/rach2.config \
                  vendor/busybox/rach2-suid.config $(VENDOR_COMMON) \
                  $(BUSYBOX_TARBALL) $(BUSYBOX_PATCHES) $(LIBC_STAMP) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(BUSYBOX_BIN) $(BUSYBOX_SUID_BIN) \
	    $(BUSYBOX_STAGE)/applet_tables-main.h \
	    $(BUSYBOX_STAGE)/applet_tables-suid.h \
	    $(BUSYBOX_STAGE)/config-main \
	    $(BUSYBOX_STAGE)/config-suid
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else t0=$$(date +%s); \
	    $(STEP) -n busybox -t $@ -c $(CROSS_PREFIX)gcc -c cc $(STEP_INPUTS) -o $(BUSYBOX_STAGE) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/busybox/build_busybox.sh && test -s $(BUSYBOX_BIN)' && \
	    echo "busybox: result: done in $$(($$(date +%s)-t0))s"; fi
	@test -s $(BUSYBOX_BIN) || { echo "busybox: build produced no $(BUSYBOX_BIN)" >&2; exit 1; }

$(TCC_STAMP): vendor/tcc/build_tcc.sh $(wildcard vendor/tcc/rach2-*.patch) \
              $(VENDOR_COMMON) $(TCC_TARBALL) $(LIBC_STAMP) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(TCC_BIN) $(TCC_STAGE)/libtcc1.a \
	    $(TCC_STAGE)/include/stdarg.h
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else t0=$$(date +%s); \
	    $(STEP) -n tcc -t $@ -c $(CROSS_PREFIX)gcc -c cc $(STEP_INPUTS) -o $(TCC_STAGE) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/tcc/build_tcc.sh && test -s $(TCC_BIN)' && \
	    echo "tcc: result: done in $$(($$(date +%s)-t0))s"; fi
	@test -s $(TCC_BIN) || { echo "tcc: build produced no $(TCC_BIN)" >&2; exit 1; }
	@find $(TCC_STAGE) -type f | sort > $(TCC_OUTPUTS_LIST)

# pdpmake, the make that runs on Rach2. Its patches are prerequisites for
# the reason musl's are: they are applied at extraction, so a stamp that
# predates one would keep a make whose built-in rules name a compiler this image
# does not have and whose default link this system's compiler refuses.
$(PDPMAKE_STAMP): vendor/pdpmake/build_pdpmake.sh $(PDPMAKE_PATCHES) \
                  $(VENDOR_COMMON) $(PDPMAKE_TARBALL) $(LIBC_STAMP) | $(SHA256TOOL) $(ELFCHECK) $(ETUDE)
	@rm -f $@ $(PDPMAKE_BIN)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else t0=$$(date +%s); \
	    $(STEP) -n pdpmake -t $@ -c $(CROSS_PREFIX)gcc -c cc $(STEP_INPUTS) -o $(PDPMAKE_STAGE) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/pdpmake/build_pdpmake.sh && test -s $(PDPMAKE_BIN)' && \
	    echo "pdpmake: result: done in $$(($$(date +%s)-t0))s"; fi
	@test -s $(PDPMAKE_BIN) || { echo "pdpmake: build produced no $(PDPMAKE_BIN)" >&2; exit 1; }

# kbd's six console keyboard tools, built with the same musl as init.
$(KBD_STAMP): vendor/kbd/build_kbd.sh $(KBD_TARBALL) $(KBD_PATCHES) $(VENDOR_COMMON) $(LIBC_STAMP) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(KBD_BINS)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else \
	    $(STEP) -n kbd -t $@ -c $(CROSS_PREFIX)gcc -c cc $(STEP_INPUTS) -o $(KBD_STAGE) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/kbd/build_kbd.sh'; fi
	@for f in $(KBD_BINS); do test -s $$f || exit 1; done

# e2fsprogs, of which the images stage e2fsck, resize2fs, mke2fs, tune2fs
# and dumpe2fs. The patch manifest is a prerequisite as Dropbear's is below,
# and mke2fs.conf is one because mke2fs compiles it in as its defaults. The
# library sources of the extracted tree are an output as well, less the
# objects and the makefiles, since two host tests compile its unix_io.c with
# the configuration the build wrote (tests/host/Readme.md).
E2FSPROGS_LIB = $(ARCH_VENDOR)/e2fsprogs/$(notdir $(E2FSPROGS_TARBALL:.tar.gz=))/lib
$(E2FSPROGS_STAMP): vendor/e2fsprogs/build_e2fsprogs.sh $(VENDOR_COMMON) \
                    vendor/e2fsprogs/mke2fs.conf \
                    $(E2FSPROGS_PATCHES) $(E2FSPROGS_TARBALL) $(LIBC_STAMP) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(E2FSCK_BIN) $(RESIZE2FS_BIN) $(MKE2FS_BIN) $(TUNE2FS_BIN) $(DUMPE2FS_BIN) $(DEBUGFS_BIN)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else t0=$$(date +%s); \
	    $(STEP) -n e2fsprogs -t $@ -c $(CROSS_PREFIX)gcc -c cc $(STEP_INPUTS) \
	        -o $(E2FSPROGS_STAGE) -o $(E2FSPROGS_LIB) -x Makefile -x '*.o' -x '*.a' \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/e2fsprogs/build_e2fsprogs.sh && test -s $(E2FSCK_BIN)' && \
	    echo "e2fsprogs: result: done in $$(($$(date +%s)-t0))s"; fi
	@test -s $(E2FSCK_BIN) || { echo "e2fsprogs: build produced no $(E2FSCK_BIN)" >&2; exit 1; }
	@test -s $(RESIZE2FS_BIN) || { echo "e2fsprogs: build produced no $(RESIZE2FS_BIN)" >&2; exit 1; }
	@test -s $(MKE2FS_BIN) || { echo "e2fsprogs: build produced no $(MKE2FS_BIN)" >&2; exit 1; }
	@test -s $(TUNE2FS_BIN) || { echo "e2fsprogs: build produced no $(TUNE2FS_BIN)" >&2; exit 1; }
	@test -s $(DUMPE2FS_BIN) || { echo "e2fsprogs: build produced no $(DUMPE2FS_BIN)" >&2; exit 1; }

# libtsm, the terminal's state machine that term links, as a static library
# and its header, for the architecture and, by `build_libtsm.sh --host`, for
# the host. The series and the patches are prerequisites for the reason
# musl's are, and so is Rach2's hash table, which the script puts in place of
# libtsm's. The host's step is keyed by the host compiler alone.
LIBTSM_INPUTS = vendor/libtsm/build_libtsm.sh vendor/libtsm/sources.mk vendor/libtsm/shl-htable.c \
                vendor/libtsm/shl-htable.h $(LIBTSM_PATCHES) $(LIBTSM_TARBALL)
$(LIBTSM_STAMP): $(LIBTSM_INPUTS) $(VENDOR_COMMON) $(LIBC_STAMP) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(LIBTSM_A)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else t0=$$(date +%s); \
	    $(STEP) -n libtsm -t $@ -c $(CROSS_PREFIX)gcc $(STEP_INPUTS) -o $(LIBTSM_STAGE) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/libtsm/build_libtsm.sh && test -s $(LIBTSM_A)' && \
	    echo "libtsm: result: done in $$(($$(date +%s)-t0))s"; fi
	@test -s $(LIBTSM_A) || { echo "libtsm: build produced no $(LIBTSM_A)" >&2; exit 1; }

$(LIBTSM_HOST_STAMP): $(LIBTSM_INPUTS) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(LIBTSM_HOST_A)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else t0=$$(date +%s); \
	    $(ETUDE) build -s '$(RACH2_STORE)' -a host -n libtsm-host -t $@ -c $(HOSTCC) \
	        $(STEP_INPUTS) -o $(LIBTSM_HOST_STAGE) -o $(LIBTSM_HOST_TREE) \
	        -- sh -c 'HOSTCC=$(HOSTCC) ./vendor/libtsm/build_libtsm.sh --host && test -s $(LIBTSM_HOST_A)' && \
	    echo "libtsm-host: result: done in $$(($$(date +%s)-t0))s"; fi
	@test -s $(LIBTSM_HOST_A) || { echo "libtsm-host: build produced no $(LIBTSM_HOST_A)" >&2; exit 1; }

# The patch manifest is a prerequisite for the reason musl's is: the script
# applies what patches/series names, so a series edit or a patch edit makes
# the stamp out of date.
DROPBEAR_PATCHES = vendor/dropbear/patches/series $(wildcard vendor/dropbear/patches/*.patch)

$(DROPBEAR_STAMP): vendor/dropbear/build_dropbear.sh vendor/dropbear/localoptions.h $(VENDOR_COMMON) \
                   $(DROPBEAR_PATCHES) $(DROPBEAR_TARBALL) $(LIBC_STAMP) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(DROPBEAR_BIN)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else t0=$$(date +%s); \
	    $(STEP) -n dropbear -t $@ -c $(CROSS_PREFIX)gcc -c cc $(STEP_INPUTS) -o $(DROPBEAR_STAGE) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/dropbear/build_dropbear.sh && test -s $(DROPBEAR_BIN)' && \
	    echo "dropbear: result: done in $$(($$(date +%s)-t0))s"; fi
	@test -s $(DROPBEAR_BIN) || { echo "dropbear: build produced no $(DROPBEAR_BIN)" >&2; exit 1; }

# WAV and OSS are built in, and FLAC through libFLAC, whose tarball is
# beside sox_ng's; the other entry points select modes of sox.
$(SOX_NG_STAMP): vendor/sox_ng/build_sox_ng.sh $(VENDOR_COMMON) $(SOX_NG_TARBALLS) \
                  vendor/sox_ng/mode.c \
                  $(LIBC_STAMP) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@ $(SOX_NG_OUTPUTS)
	+@if [ -n "$(DRY_RUN)" ]; then echo "$@: dry run"; else t0=$$(date +%s); \
	    $(STEP) -n sox_ng -t $@ -c $(CROSS_PREFIX)gcc -c cc $(STEP_INPUTS) -o $(SOX_NG_STAGE) \
	        -- sh -c 'RACH2_ARCH=$(ARCH) ./vendor/sox_ng/build_sox_ng.sh && for f in $(SOX_NG_OUTPUTS); do test -s "$$f" || exit 1; done' && \
	    echo "sox_ng: result: done in $$(($$(date +%s)-t0))s"; fi
	@for f in $(SOX_NG_OUTPUTS); do test -s "$$f" || { echo "sox_ng: missing output: $$f" >&2; exit 1; }; done

_ := $(shell [ ! -f $(SOX_NG_STAMP) ] || \
        for f in $(SOX_NG_OUTPUTS); do [ -s "$$f" ] || { rm -f $(SOX_NG_STAMP); break; }; done)

# The Wi-Fi tools: OpenSSL and libnl, static libraries, then wpa_supplicant
# and hostapd, which link both, and iw, which links libnl. Each rule is
# sox_ng's with its own name, outputs and inputs.
define WIFI_STEP
$$($(1)_STAMP): vendor/$(2)/build_$(2).sh $$(VENDOR_COMMON) $(3) $$(LIBC_STAMP) | $$(SHA256TOOL) $$(ETUDE)
	@rm -f $$@ $$($(1)_OUTPUTS)
	+@if [ -n "$$(DRY_RUN)" ]; then echo "$$@: dry run"; else t0=$$$$(date +%s); \
	    $$(STEP) -n $(2) -t $$@ -c $$(CROSS_PREFIX)gcc -c cc $$(STEP_INPUTS) -o $$($(1)_STAGE) \
	        -- sh -c 'RACH2_ARCH=$$(ARCH) ./vendor/$(2)/build_$(2).sh && for f in $$($(1)_OUTPUTS); do test -s "$$$$f" || exit 1; done' && \
	    echo "$(2): result: done in $$$$(($$$$(date +%s)-t0))s"; fi
	@for f in $$($(1)_OUTPUTS); do test -s "$$$$f" || { echo "$(2): missing output: $$$$f" >&2; exit 1; }; done

$$($(1)_OUTPUTS): $$($(1)_STAMP)
_ := $$(shell [ ! -f $$($(1)_STAMP) ] || \
        for f in $$($(1)_OUTPUTS); do [ -s "$$$$f" ] || { rm -f $$($(1)_STAMP); break; }; done)
endef
$(eval $(call WIFI_STEP,OPENSSL,openssl,))
$(eval $(call WIFI_STEP,LIBNL,libnl,$(LIBNL_TARBALL) $(LIBNL_UAPI)))
$(eval $(call WIFI_STEP,HOSTAP,hostap,$(HOSTAP_TARBALLS) vendor/hostap/wpa_supplicant.config \
    vendor/hostap/hostapd.config vendor/hostap/connection-failed-rescan.patch \
    vendor/hostap/ctrl-iface-wait-fromlen.patch $(OPENSSL_STAMP) $(LIBNL_STAMP)))
$(eval $(call WIFI_STEP,IW,iw,$(IW_TARBALL) $(LIBNL_STAMP)))

_ := $(shell [ ! -f $(KBD_STAMP) ] || { for f in $(KBD_BINS); do [ -s "$$f" ] || { rm -f $(KBD_STAMP); break; }; done; })

# --- Missing vendored outputs. A stamp says its script ran; the rules use
#     the files the script staged. When one of those files is gone, the
#     lines below remove its project's stamp as make reads this file, so the
#     stamp rule rebuilds the project and everything that depends on it in
#     the same run. A sub-make run from a recipe could not, since make has
#     already read the stamp's time. The rules with no recipe further down
#     make each output a known target ordered behind its stamp. musl and
#     TinyCC list their whole staged trees in the .outputs files their stamp
#     recipes write. ---
MUSL_OUTPUTS = $(shell cat $(LIBC_OUTPUTS_LIST) 2>/dev/null)
TCC_OUTPUTS = $(shell cat $(TCC_OUTPUTS_LIST) 2>/dev/null)
BUSYBOX_OUTPUTS = $(BUSYBOX_BIN) $(BUSYBOX_SUID_BIN) \
                  $(BUSYBOX_STAGE)/applet_tables-main.h \
                  $(BUSYBOX_STAGE)/applet_tables-suid.h \
                  $(BUSYBOX_STAGE)/config-main \
                  $(BUSYBOX_STAGE)/config-suid

_ := $(shell [ ! -f $(LIBC_STAMP) ] || [ ! -f $(LIBC_OUTPUTS_LIST) ] || \
        while IFS= read -r f; do [ -e "$$f" ] || { rm -f $(LIBC_STAMP); break; }; done \
            < $(LIBC_OUTPUTS_LIST))
_ := $(shell [ ! -f $(TCC_STAMP) ] || [ ! -f $(TCC_OUTPUTS_LIST) ] || \
        while IFS= read -r f; do [ -e "$$f" ] || { rm -f $(TCC_STAMP); break; }; done \
            < $(TCC_OUTPUTS_LIST))
_ := $(shell [ ! -f $(BUSYBOX_STAMP) ] || \
        for f in $(BUSYBOX_OUTPUTS); do [ -e "$$f" ] || { rm -f $(BUSYBOX_STAMP); break; }; done)
_ := $(shell [ ! -f $(DROPBEAR_STAMP) ] || [ -s $(DROPBEAR_BIN) ] || rm -f $(DROPBEAR_STAMP))
_ := $(shell [ ! -f $(PDPMAKE_STAMP) ] || [ -s $(PDPMAKE_BIN) ] || rm -f $(PDPMAKE_STAMP))
_ := $(shell [ ! -f $(LIBTSM_STAMP) ] || { [ -s $(LIBTSM_A) ] && [ -s $(LIBTSM_SRC_ARCHIVE) ]; } || rm -f $(LIBTSM_STAMP))
_ := $(shell [ ! -f $(LIBTSM_HOST_STAMP) ] || [ -s $(LIBTSM_HOST_A) ] || rm -f $(LIBTSM_HOST_STAMP))
_ := $(shell [ ! -f $(E2FSPROGS_STAMP) ] || { [ -s $(E2FSCK_BIN) ] && [ -s $(RESIZE2FS_BIN) ] && [ -s $(MKE2FS_BIN) ] && [ -s $(TUNE2FS_BIN) ] && [ -s $(DUMPE2FS_BIN) ]; } || rm -f $(E2FSPROGS_STAMP))

# The tree lists above are tested for existence only, since musl installs
# several empty headers. The binaries that are never empty are tested for
# size as well, so a truncated one rebuilds its project instead of failing a
# check later.
_ := $(shell [ ! -f $(LIBC_STAMP) ] || [ -s $(LIBC_A) ] || rm -f $(LIBC_STAMP))
_ := $(shell [ ! -f $(TCC_STAMP) ] || [ -s $(TCC_BIN) ] || rm -f $(TCC_STAMP))
_ := $(shell [ ! -f $(BUSYBOX_STAMP) ] || { [ -s $(BUSYBOX_BIN) ] && [ -s $(BUSYBOX_SUID_BIN) ]; } || rm -f $(BUSYBOX_STAMP))

# The files each manifest stages, read once here and used by every rule that
# builds an image from that manifest. Before the first build there is no
# .outputs list, yet the manifests name staged files as prerequisites of the
# images, and a parallel make from a clean tree could reach an image before
# the stamp and stop with no rule for libc.a. The staged files are therefore
# read from the manifests, so they are known targets from the first make on.
# Their rules have no recipe: a rule with one, even an empty one, marks the
# file remade whenever the stamp is newer, and the stamp is always newer than
# what it staged, so every make would restage every image.
#
# A manifest names its host files by their i686 paths, build/... and
# vendor/musl/install/..., and so does the set-id allowlist that judges it, so
# one manifest describes the image of either architecture. For x86-64 the
# stager, the set-id guard and manifest_deps.sh read each such path from the
# x86-64 tree instead, by the prefixes RACH2_PATH_MAP lists in order, the
# first that matches taking the path. The manual's pages and the suites'
# fixtures under build/tests/system are host files and stay where they are.
# The map is exported to the recipes and given by name to the parse-time
# reads below, since whether $(shell) sees an exported variable has differed
# between versions of GNU Make. An i686 build reads every path as written and
# takes no map from its caller, which may be an x86-64 make that builds an
# i686 helper.
ifneq ($(ARCH_SUFFIX),)
RACH2_PATH_MAP = build/man/=build/man/ build/tests/system/=build/tests/system/ \
                 build/=$(ARCH_BUILD)/ vendor/musl/install/=$(ARCH_MUSL)/
export RACH2_PATH_MAP
else
override RACH2_PATH_MAP :=
unexport RACH2_PATH_MAP
endif
MANIFEST_DEPS = RACH2_PATH_MAP='$(RACH2_PATH_MAP)' sh krffs/manifest_deps.sh
MANIFEST_DEPS_test := $(shell $(MANIFEST_DEPS) krffs/manifests/test.manifest)
MANIFEST_DEPS_os_simple := $(shell $(MANIFEST_DEPS) krffs/manifests/os-simple.manifest)
MANIFEST_DEPS_os_real := $(shell $(MANIFEST_DEPS) krffs/manifests/os-real.manifest)
MANIFEST_DEPS_os_real_gnu := $(shell $(MANIFEST_DEPS) krffs/manifests/os-real-gnu.manifest)
MANIFEST_DEPS_rach2_metal := $(shell $(MANIFEST_DEPS) krffs/manifests/rach2-metal.manifest)
MANIFEST_DEPS_rach2_term := $(shell $(MANIFEST_DEPS) krffs/manifests/rach2-term.manifest)
MANIFEST_DEPS_rach2_recovery := $(shell $(MANIFEST_DEPS) krffs/manifests/rach2-recovery.manifest)
MANIFEST_DEPS_rach2_metal_disk := $(shell $(MANIFEST_DEPS) krffs/manifests/rach2-metal-disk.manifest)
MANIFEST_DEPS_grub_test := $(shell $(MANIFEST_DEPS) krffs/manifests/grub-test.manifest)
MANIFEST_DEPS_etude_disk := $(shell $(MANIFEST_DEPS) krffs/manifests/etude-disk.manifest)
MANIFEST_DEPS_shutdown_test := $(shell $(MANIFEST_DEPS) krffs/manifests/shutdown-test.manifest)
MANIFEST_DEPS_disk_test := $(shell $(MANIFEST_DEPS) krffs/manifests/disk-test.manifest)
MANIFEST_DEPS_persist_test := $(shell $(MANIFEST_DEPS) krffs/manifests/persist-test.manifest)
MANIFEST_DEPS_doom_test := $(shell $(MANIFEST_DEPS) krffs/manifests/doom-test.manifest)
# The targets that build what os-real's manifest stages, and grub-test's,
# which is os-real's with two more files. Every rule that stages either names
# them as prerequisites, order-only in the rule of a file, so that a tree with
# nothing built yet can stage it.
MANIFEST_PARTS_os_real = sox_ng hostap iw kbd libtsm utils check-busybox check-tcc check-pdpmake check-setid \
                         check-dropbearmulti check-e2fsck tools/etude/guest ports/doom $(MAN_ALL) \
                         $(SRC_README_ARCHIVE)
# The Readmes of the trees that os-real stages under /src, as one archive
# which the image has as /src/Readme.tar.bz2 in their place, a quarter of
# their size: `tar -xjf Readme.tar.bz2` in /src puts each beside its sources.
# The names are in sorted order, so one tree makes one list, and the files
# are root's, as /src is.
SRC_READMES := $(shell find utils rach2 ish term -name '.*' -prune -o -type f -name '*.md' -print | LC_ALL=C sort)
SRC_README_ARCHIVE = $(ARCH_BUILD)/src/Readme.tar.bz2
$(SRC_README_ARCHIVE): $(SRC_READMES)
	@mkdir -p $(@D)
	@printf '%s\n' $(SRC_READMES) > $@.list
	case "$$(tar --version 2>/dev/null)" in \
	    *bsdtar*) root='--uid 0 --gid 0 --no-xattrs --no-mac-metadata' ;; \
	    *) root='--owner=0 --group=0 --numeric-owner' ;; \
	esac; COPYFILE_DISABLE=1 tar -c -f $@.tar $$root -T $@.list
	bzip2 -9 -f $@.tar
	mv -f $@.tar.bz2 $@
MANIFEST_INPUTS = $(sort $(MANIFEST_DEPS_test) $(MANIFEST_DEPS_os_simple) \
    $(MANIFEST_DEPS_os_real) $(MANIFEST_DEPS_os_real_gnu) $(MANIFEST_DEPS_rach2_metal) \
    $(MANIFEST_DEPS_rach2_term) $(MANIFEST_DEPS_rach2_recovery) $(MANIFEST_DEPS_rach2_metal_disk) $(MANIFEST_DEPS_grub_test) \
    $(MANIFEST_DEPS_etude_disk) $(MANIFEST_DEPS_shutdown_test) $(MANIFEST_DEPS_disk_test) \
    $(MANIFEST_DEPS_persist_test) $(MANIFEST_DEPS_doom_test))
STAGED_IN_MANIFESTS = $(filter $(ARCH_MUSL)/% $(TCC_STAGE)/%,$(MANIFEST_INPUTS))
MUSL_KNOWN = $(sort $(MUSL_OUTPUTS) $(filter $(ARCH_MUSL)/%,$(STAGED_IN_MANIFESTS)))
TCC_KNOWN = $(sort $(TCC_OUTPUTS) $(filter $(TCC_STAGE)/%,$(STAGED_IN_MANIFESTS)))
ifneq ($(MUSL_KNOWN),)
$(MUSL_KNOWN): $(LIBC_STAMP)
endif
ifneq ($(TCC_KNOWN),)
$(TCC_KNOWN): $(TCC_STAMP)
endif
$(BUSYBOX_OUTPUTS): $(BUSYBOX_STAMP)
$(KBD_BINS): $(KBD_STAMP)
$(SOX_NG_OUTPUTS): $(SOX_NG_STAMP)
$(DROPBEAR_BIN): $(DROPBEAR_STAMP)
$(PDPMAKE_BIN): $(PDPMAKE_STAMP)
$(LIBTSM_A) $(LIBTSM_SRC_ARCHIVE): $(LIBTSM_STAMP)
$(LIBTSM_HOST_A): $(LIBTSM_HOST_STAMP)
$(E2FSCK_BIN) $(RESIZE2FS_BIN) $(MKE2FS_BIN) $(TUNE2FS_BIN) $(DUMPE2FS_BIN) $(DEBUGFS_BIN): $(E2FSPROGS_STAMP)

# --- The component files the root rules name. Each has a rule that runs its
#     component's sub-make: without one, a deleted kernel beside its kernel.o
#     would match make's built-in link rule and be linked by the host cc. ---
# The kernels and the other component files are built by sub-makes that track
# their own dependencies. These rules depend on a phony target and nothing
# else, so they run the sub-make on every invocation and let it decide: it
# relinks only when a source changed, which moves the file's time only then,
# so an image that names the file is rebuilt when the kernel changed and not
# otherwise. A rule that ran only when the file was missing would let an image
# carry a kernel older than the tree.
.PHONY: ask-the-sub-make
ask-the-sub-make:

$(KERNEL): ask-the-sub-make
	@$(MAKE) --no-print-directory -C rach2
# The same link writes kernel.debug, the kernel with every symbol, which a
# case that reads symbols names among its prepared files. The sub-make
# repairs a missing debug file before it releases either output's consumers.
$(KERNEL).debug: $(KERNEL)
	@test -f $@
$(ARCH_BUILD)/ish/ish: ask-the-sub-make
	@$(MAKE) --no-print-directory -C ish
# An image's dependency file names the shell by its absolute path
# (krffs/mkimage.sh), with no recipe. That path waits for the sub-make here,
# since without a recipe of its own it would match the built-in rule that
# links build/ish/ish.o with the host cc.
$(CURDIR)/$(ARCH_BUILD)/ish/ish: $(ARCH_BUILD)/ish/ish
	+@:
# One KRFFS tool runs the sub-make and the other tools wait for
# it. A rule with several targets is a rule for each target, so one rule for
# all of them would run several sub-makes of one directory at once in a clean
# build.
build/krffs/mkfs.krffs: ask-the-sub-make | check-libc
	@$(MAKE) --no-print-directory -C krffs
build/krffs/stageimage.krffs build/krffs/fsck.krffs build/krffs/readfile.krffs \
build/krffs/defrag.krffs build/krffs/edfs.krffs build/krffs/fsviz.krffs \
build/krffs/mkhash.krffs: build/krffs/mkfs.krffs
	@:

# A staged file waits for its component, then make reads its time again.
# Each component still runs once, even when several images stage its files.
# The empty recipes run under -n too, without claiming a file has changed.
# The boot inventory also needs two probes before a manifest can find them,
# and the OOM pressure and watchdog images three that their rules name.
$(sort $(patsubst %,$(ARCH_BUILD)/tests/%,hello rngprobe memprobe watchdogprobe pstoreprobe) \
    $(filter-out $(ARCH_BUILD)/tests/musl/%,$(filter $(ARCH_BUILD)/tests/%,$(MANIFEST_INPUTS)))): tests
	+@:
$(filter $(ARCH_BUILD)/tests/musl/%,$(MANIFEST_INPUTS)): musl-programs
	+@:
$(filter $(ARCH_BUILD)/utils/%,$(MANIFEST_INPUTS)): utils
	+@:
$(filter $(ARCH_BUILD)/ports/doom/%,$(MANIFEST_INPUTS)): ports/doom
	+@:
$(filter $(ARCH_BUILD)/tools/etude/guest/%,$(MANIFEST_INPUTS)): tools/etude/guest
	+@:

# The byte searcher (tools/inspect/binfind.c) the TinyCC policy check runs.
$(BINFIND): tools/inspect/binfind.c tools/image/host_io.h
	@mkdir -p $(dir $@)
	$(HOST_LINK)

$(CHECKRECOVERY): tools/inspect/check_recovery.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)

# The ELF validator (tools/inspect/elfcheck.c): user executables against the
# loader and the static-only policy, kernels against the multiboot loaders.
$(ELFCHECK): tools/inspect/elfcheck.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)

# The set-id guard (tools/inspect/setidcheck.c), reading its declarations from
# tools/inspect/setid.allow.
$(SETIDCHECK): tools/inspect/setidcheck.c tools/etude/include/etude/args.h
	@mkdir -p $(dir $@)
	$(HOST_LINK) $(CHECKER_FILE_FLAGS)

# The configuration checkers (tools/inspect/cfgcheck.c): the GRUB core's
# embedded configuration and the sealed disk's fixed address.
$(CFGCHECK): tools/inspect/cfgcheck.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)

# The prose checks (tools/verify/prosecheck.c): comment width, the banned
# vocabulary, the phrase counts the report tabulates, and the dev-log index.
$(PROSECHECK): tools/verify/prosecheck.c tools/etude/include/etude/args.h
	@mkdir -p $(dir $@)
	$(HOST_LINK) $(CHECKER_FILE_FLAGS)

# The size limits (tools/verify/sizecheck.c): function lines, parameters,
# nesting, and the complexity pmccabe measures, judged against the ceilings
# in tools/verify/sizes.reasons.
$(SIZECHECK): tools/verify/sizecheck.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)

# etude (tools/etude/etude.c), the test runner's one command, which `make`
# compiles under the host flags: every verb on Linux and macOS, and those with
# a Windows implementation on Windows, with etude-volume beside it, which
# makes and reads the tooling machine's volumes for `etude provision tooling`.
# Etude is hosted C99. sources.mk lists the sources of etude, for this build
# and for a cached version's.
ETUDE_LINK = $(HOST_LINK)
ETUDE_THREAD_FLAGS = -pthread
include tools/etude/sources.mk
ifeq ($(OS),Windows_NT)
ETUDE_SRC = $(ETUDE_WIN_SRC)
ETUDE_THREAD_FLAGS =
ETUDE_CASE_LIB_SRC = $(ETUDE_CASE_LIB_WIN_SRC)
ETUDE_HOSTCASE_SRC = $(ETUDE_HOSTCASE_WIN_SRC)
ETUDECC ?= /ucrt64/bin/gcc
ETUDE_LINK = sh tools/etude/compile.sh $(ETUDECC) $@ $(HOSTCFLAGS) $(ETUDE_PLATFORM_FLAGS) $(filter %.c,$^) $(ETUDE_PLATFORM_LIBS)
ETUDE_PLATFORM_FLAGS = -D_WIN32_WINNT=0x0A00 -static
ETUDE_PLATFORM_LIBS = -lws2_32 -lbcrypt
ETUDE_VOLUME_FILE_SRC = $(ETUDE_WIN_FILE_SRC)
ETUDE_VOLUME_FILE_FLAGS = -Itools/etude/include -Iutils
endif
# Native source checkers need files and paths, not a process supervisor.
ifeq ($(OS),Windows_NT)
CHECKER_FILE_SRC = tools/etude/win/files.c tools/etude/win/winsys.c \
                   tools/etude/win/winfmt.c
CHECKER_FILE_FLAGS = $(ETUDE_PLATFORM_FLAGS) $(ETUDE_PLATFORM_LIBS)
$(SETIDCHECK) $(PROSECHECK): $(CHECKER_FILE_SRC) tools/host_files.h \
                           $(wildcard tools/etude/win/*.h)
endif
ETUDEVOLUME = build/tools/etude/etude-volume
ETUDE_HDRS = $(wildcard tools/etude/*.h tools/etude/include/etude/*.h tools/etude/posix/*.h \
                        tools/etude/guest/*.h tools/etude/volume/*.h) utils/sha256.h \
                        tests/cases/host/host_script_inventory.h
include tests/cases/host/scripts.mk
include tests/cases/host/family.mk
$(ETUDE): $(ETUDE_SRC) $(ETUDE_HDRS) | $(ETUDEVOLUME)
	@mkdir -p $(dir $@)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Iutils $(ETUDE_THREAD_FLAGS)
$(ETUDEVOLUME): $(ETUDE_VOLUME_SRC) $(ETUDE_VOLUME_FILE_SRC) tools/etude/volume/volume.h \
                tools/etude/include/etude/args.h
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 $(ETUDE_VOLUME_FILE_FLAGS)

# The independent exFAT fixture is produced during preparation. Runtime
# checks read its image, manifest and expected files without mounting a volume.
.PHONY: build/tests/host/exfat_writer
build/tests/host/exfat_writer: tests/host/mkexfat_external.sh | $(ETUDE)
	@mkdir -p $(@D)
	$(ETUDE) prepare -H --only external-exfat tools $@

# This target denotes the complete independent fixture, not just its record.
build/tests/host-suite/tools/exfat_external/exfat_external.img: build/tests/host/exfat_writer
	@test -f $@ && test -f $(@D)/exfat_external.manifest

# The tooling machine itself, for the host suite's scripted checks that run a
# program the host lacks in it (tests/system/tooling_ready.sh): the scripts
# case's preparation names it, and it runs every time for the same reason.
.PHONY: build/tests/host/tooling_machine
build/tests/host/tooling_machine: tests/system/tooling_ready.sh | $(ETUDE)
	@mkdir -p $(@D)
	sh tests/system/tooling_ready.sh $@
# The stand-in for a command that a Windows host runs in the tooling machine
# (tools/etude/collection-windows.sh).
build/tools/etude/image-command: tools/etude/win/image_command.c tools/etude/win/hold.c \
                               tools/etude/win/winfmt.c tools/etude/hold.h tools/etude/win/winfmt.h \
                               tools/etude/include/etude/args.h
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99

# A native scenario combines each group's native and declared GNU checks.
build/tests/cases/host/host_checks_scenario: tests/cases/host/host_checks_scenario.c \
    $(ETUDE_HOSTCASE_SRC) $(ETUDE_CASE_LIB_SRC) $(ETUDE_HDRS) \
    tests/cases/host/sanitizer_tool.h tests/cases/host/host_script_inventory.h
	@mkdir -p $(@D)
	$(filter-out tests/cases/host/host.c,$(ETUDE_LINK)) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Iutils $(ETUDE_PLATFORM_FLAGS) $(ETUDE_PLATFORM_LIBS)

# Host checks are compiled during preparation and executed by a native driver.
# The inventory builder hashes every binary and input and never runs a check.
build/tests/cases/host/host: $(ETUDE_HOSTCASE_SRC) $(ETUDE_HDRS) tests/cases/host/sanitizer_tool.h \
    tests/cases/host/host_script_inventory.h
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Iutils $(ETUDE_PLATFORM_FLAGS) $(ETUDE_PLATFORM_LIBS)

build/tests/cases/host/style: tests/cases/host/style.c tests/cases/host/source_snapshot.c \
    tests/cases/host/source_snapshot.h tools/etude/include/etude/args.h tools/etude/json.c \
    utils/sha256.c $(if $(filter Windows_NT,$(OS)),$(ETUDE_WIN_EXEC_SRC))
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Iutils $(ETUDE_PLATFORM_FLAGS) $(ETUDE_PLATFORM_LIBS)

# Compiler and source checks run during preparation. The native style case
# verifies the complete source digest and every declared assertion at runtime.
include mk/source-tools.mk

STYLE_PREP_TOOLS = build/tests/cases/host/style $(ETUDE) build/tools/verify/asciiscan \
    build/tools/verify/guestcheck build/tools/verify/prosecheck build/tools/verify/sizecheck \
    build/tools/inspect/elfcheck build/tools/inspect/cfgcheck build/tools/etude/win/pecheck
.PHONY: style-evidence-force
style-evidence-force:
build/tests/style/%.json: tests/cases/host/style.sh \
    tests/cases/host.style.json $(STYLE_PREP_TOOLS) style-evidence-force
	$(ETUDE) prepare -H --arch $(ARCH) --only $* style $@
build/x86_64/tests/style/%.json: tests/cases/host/style.sh \
    tests/cases/host.style.json $(STYLE_PREP_TOOLS) style-evidence-force
	$(ETUDE) prepare -H --arch x86_64 --only $* style $@
build/tests/style/abi.json: $(LIBC_STAMP)
build/x86_64/tests/style/abi.json: $(LIBC_STAMP)
build/tests/style/sizes.json build/x86_64/tests/style/sizes.json: host-pmccabe
build/tests/style/manual.json build/x86_64/tests/style/manual.json: host-mandoc
ifneq ($(OS),Windows_NT)
build/tests/style/manual.json build/x86_64/tests/style/manual.json: $(BUSYBOX_STAMP)
endif

build/tests/host-suite/tests/usbstamp_hosttest: tests/host/usbstamp_hosttest.c \
    host-inventory-force | $(ETUDE)
	CC="$(HOSTCC)" $(ETUDE) prepare -H --only usbstamp tests build/tests/host-suite/tests.inventory.json

.PHONY: host-sanitizer-force
host-sanitizer-force:
build/tests/host-suite/sanitizer/tools.json: host-sanitizer-force | $(ETUDE)
	$(ETUDE) prepare -H --only sanitizer tools $(@D)

# Programs an inventory names, one for both architectures.
build/tests/host-suite/scripts.inventory.json \
build/x86_64/tests/host-suite/scripts.inventory.json: build/tests/system/fakeapi_test
build/tests/host-suite/etude.inventory.json \
build/x86_64/tests/host-suite/etude.inventory.json: $(ETUDE) build/tests/cases/host/host

# The libtsm and term host tests, and the compilation database that lists
# them, compile the host build's patched libtsm tree. Windows runs those
# tests in the GNU helper, whose image builds the tree.
ifneq ($(OS),Windows_NT)
build/tests/host-suite/tests.inventory.json \
build/x86_64/tests/host-suite/tests.inventory.json \
build/tests/style/sources.json build/x86_64/tests/style/sources.json: $(LIBTSM_HOST_STAMP)
endif

# The ACPI resource check includes ACPICA's headers, the same for both
# architectures, from i686's extracted tree (vendor/acpica/build_acpica.sh).
HOST_ACPICA_STAMP = build/vendor/acpica/.stamp
$(HOST_ACPICA_STAMP): vendor/acpica/build_acpica.sh vendor/acpica/rach2-acenv.patch \
    vendor/acpica/acpica-unix-20260930.tar.gz mk/arch.sh
	RACH2_ARCH=i686 sh vendor/acpica/build_acpica.sh
ifneq ($(OS),Windows_NT)
build/tests/host-suite/tests.inventory.json \
build/x86_64/tests/host-suite/tests.inventory.json \
build/tests/style/sources.json build/x86_64/tests/style/sources.json: $(HOST_ACPICA_STAMP)
endif

# The native exFAT check uses one architecture-independent prepared volume.
# Windows runs that check in the GNU helper, whose image builds it separately.
ifneq ($(OS),Windows_NT)
build/tests/host-suite/tests.inventory.json \
build/x86_64/tests/host-suite/tests.inventory.json: build/tests/host/exfat_writer
# The alignment check includes its architecture's configured e2fsprogs tree.
ifeq ($(ARCH),x86_64)
build/x86_64/tests/host-suite/tests.inventory.json: $(E2FSPROGS_STAMP)
else
build/tests/host-suite/tests.inventory.json: $(E2FSPROGS_STAMP)
endif
endif

# Runtime inputs of the native QEMU checks, built before their inventory.
HOST_BOOT_SCHEMA_SOURCES = $(wildcard tools/etude/schemas/*.schema.json)
HOST_BOOT_SCHEMAS = $(patsubst tools/etude/schemas/%,build/tests/host-suite/schemas/%,$(HOST_BOOT_SCHEMA_SOURCES))
build/tests/host-suite/schemas/%: tools/etude/schemas/%
	@mkdir -p $(@D)
	cp $< $@.tmp && mv $@.tmp $@
build/tests/host-suite/boots.inventory.json: $(ETUDE) $(HOST_BOOT_SCHEMAS) \
    build/rach2/kernel build/images/test.krffs build/images/host-etude-scenario.disk \
    build/tests/hello build/tests/rngprobe build/tools/etude/guest/etude-guest
build/x86_64/tests/host-suite/boots.inventory.json: $(ETUDE) $(HOST_BOOT_SCHEMAS) \
    build/x86_64/rach2/kernel build/x86_64/images/test.krffs \
    build/x86_64/images/host-etude-scenario.disk build/x86_64/tests/hello \
    build/x86_64/tests/rngprobe build/x86_64/tools/etude/guest/etude-guest

# The desktop's own Git and tar, which the native platform check runs.
# Preparation copies each into build/tests/host-suite/tools, or links one of
# macOS's sealed system volume, and records the file the link resolves to; the
# GNU helper names its own directory instead.
HOST_PREPARED_TOOLS = build/tests/host-suite/prepared-tools
.PHONY: host-inventory-force host-prepared-tools
host-inventory-force:
host-prepared-tools:
	@mkdir -p $(HOST_PREPARED_TOOLS)
	@for tool in git tar; do \
	    path=$$(command -v $$tool) || { echo "host preparation: no $$tool on PATH" >&2; exit 1; }; \
	    ln -sf "$$path" $(HOST_PREPARED_TOOLS)/$$tool || exit 1; \
	done
build/tests/host-suite/%.inventory.json: tests/cases/host/host.list \
    tests/cases/host/adapters.json tests/cases/host.host.json host-inventory-force \
    | $(ETUDE) host-prepared-tools
	HOST_TEST_PREPARED_TOOLS=$(HOST_PREPARED_TOOLS) CC="$(HOSTCC)" \
	    $(ETUDE) prepare -H --arch $(ARCH) $* $@
build/x86_64/tests/host-suite/%.inventory.json: tests/cases/host/host.list \
    tests/cases/host/adapters.json tests/cases/host.host.json host-inventory-force \
    | $(ETUDE) host-prepared-tools
	HOST_TEST_PREPARED_TOOLS=$(HOST_PREPARED_TOOLS) CC="$(HOSTCC)" \
	    $(ETUDE) prepare -H --arch x86_64 $* $@

# The programs of etude's host cases (tests/cases/host), which the cases'
# preparation names, one for both architectures.
build/tests/cases/host/%: tests/cases/host/%.sh
	@mkdir -p $(@D)
	cp $< $@.tmp && chmod 755 $@.tmp && mv $@.tmp $@

# The keys and passwords of the demo and test accounts that etude's machine
# cases use as artifacts, such as the password of
# tests/cases/machine.diskrate.json: copies readable by their owner alone,
# since krffs/rach2_demo_password and its companion are made by
# gen_demo_password.sh beside krffs/shadow.
CASE_KEYS = build/tests/cases/credentials/rach2_demo_ed25519 \
            build/tests/cases/credentials/rach2_test_ed25519
CASE_PASSWORDS = build/tests/cases/credentials/rach2_demo_password \
                 build/tests/cases/credentials/rach2_test_password
$(CASE_KEYS): build/tests/cases/credentials/%: krffs/%
	@mkdir -p $(@D)
	cp $< $@.tmp && chmod 600 $@.tmp && mv $@.tmp $@
$(CASE_PASSWORDS): build/tests/cases/credentials/%: krffs/shadow
	@mkdir -p $(@D)
	cp krffs/$* $@.tmp && chmod 600 $@.tmp && mv $@.tmp $@

# The host scripts of etude's machine cases (tests/cases/machine), copied as
# the host cases' programs are.
build/tests/cases/machine/%: tests/cases/machine/%.sh
	@mkdir -p $(@D)
	cp $< $@.tmp && chmod 755 $@.tmp && mv $@.tmp $@

# The passwords of the images' root and test accounts, as artifacts that the
# machine scenarios which log in type at the console. The rule of krffs/shadow
# makes the plain-text files of the source tree that these copy.
build/tests/cases/machine/root-password: krffs/shadow
	@mkdir -p $(@D)
	cp krffs/rach2_demo_password $@
build/tests/cases/machine/test-password: krffs/shadow
	@mkdir -p $(@D)
	cp krffs/rach2_test_password $@

# The SSDTs that the acpi suite's video and battery cases give QEMU, compiled
# from tests/cases/machine/acpi_video.asl and acpi_battery.asl by the pinned
# ACPICA's iasl and kept beside them, since the build has no iasl of its own.
build/tests/cases/machine/acpi_video.aml: tests/cases/machine/acpi_video.aml
	@mkdir -p $(@D)
	cp $< $@
build/tests/cases/machine/acpi_battery.aml: tests/cases/machine/acpi_battery.aml
	@mkdir -p $(@D)
	cp $< $@

# The byte scanner (tools/verify/asciiscan.c) the text checks run and the TCP
# transfer measurer (tools/dev/machine_net.c). They are built here so that
# `make` compiles them under the host flags and the compilation database lists
# them.
ASCIISCAN  = build/tools/verify/asciiscan

# The machine scenarios of etude's cases (tests/cases/machine/), each linked
# with libetude-case, the library that gives it its `main`. They are host
# programs, the same for both architectures, which a case's `prepare` names
# as tests/cases/machine/NAME. The lifecycle scenarios, and those of the
# ACPI, audio, Doom, hvc, krffsmount, loop device, mount, partition, disk
# arrangement, console, boot line, selfbuild and etude cases, also link
# tests/cases/machine/lifecycle.c, which they share.
LIFECYCLE_SCENARIOS = build/tests/cases/machine/acpi_scenario \
                      build/tests/cases/machine/acpid_scenario \
                      build/tests/cases/machine/audio_scenario \
                      build/tests/cases/machine/bootline_scenario \
                      build/tests/cases/machine/bootorder_scenario \
                      build/tests/cases/machine/bus_scenario \
                      build/tests/cases/machine/clock_scenario \
                      build/tests/cases/machine/conload_scenario \
                      build/tests/cases/machine/console_scenario \
                      build/tests/cases/machine/crash_scenario \
                      build/tests/cases/machine/default_scenario \
                      build/tests/cases/machine/doom_scenario \
                      build/tests/cases/machine/etudeexec_scenario \
                      build/tests/cases/machine/exitline_scenario \
                      build/tests/cases/machine/ext2_scenario \
                      build/tests/cases/machine/ext2stop_scenario \
                      build/tests/cases/machine/fswrite_scenario \
                      build/tests/cases/machine/hvc_scenario \
                      build/tests/cases/machine/krffsmount_scenario \
                      build/tests/cases/machine/large_scenario \
                      build/tests/cases/machine/loopdev_scenario \
                      build/tests/cases/machine/man_scenario \
                      build/tests/cases/machine/memory_scenario \
                      build/tests/cases/machine/oompressure_scenario \
                      build/tests/cases/machine/mempressure_scenario \
                      build/tests/cases/machine/levels_scenario \
                      build/tests/cases/machine/mixerkept_scenario \
                      build/tests/cases/machine/mount_scenario \
                      build/tests/cases/machine/nixinit_scenario \
                      build/tests/cases/machine/panic_scenario \
                      build/tests/cases/machine/parts_scenario \
                      build/tests/cases/machine/punch_scenario \
                      build/tests/cases/machine/reset_scenario \
                      build/tests/cases/machine/sb16dsp_scenario \
                      build/tests/cases/machine/screen_scenario \
                      build/tests/cases/machine/selfbuild_scenario \
                      build/tests/cases/machine/servicelog_scenario \
                      build/tests/cases/machine/shutdown_scenario \
                      build/tests/cases/machine/soleinit_scenario \
                      build/tests/cases/machine/stall_scenario \
                      build/tests/cases/machine/vblk_scenario \
                      build/tests/cases/machine/watchdog_scenario \
                      build/tests/cases/machine/smp_scenario
DISK_SCENARIOS = build/tests/cases/machine/diskpolicy_scenario \
                 build/tests/cases/machine/diskrate_scenario
MACHINE_SCENARIOS = $(LIFECYCLE_SCENARIOS) $(DISK_SCENARIOS)
# A file of tests/native that the native run of a case stages, which the
# case's prepare names as tests/native/NAME.
build/tests/native/%: tests/native/%
	@mkdir -p $(@D)
	cp $< $@
ETUDE_CASE_LIB_HDRS = tools/etude/include/etude/scenario.h tools/etude/include/etude/contract.h \
                      tools/etude/include/etude/args.h \
                      tools/etude/include/etude/qemu.h tools/etude/include/etude/exec.h \
                      tools/etude/include/etude/artifact.h tools/etude/include/etude/processor.h \
                      tools/etude/include/etude/report.h tools/etude/posix/posix.h tools/etude/posix/store.h tools/etude/serial.h \
                      tools/etude/capture.h tools/etude/history_json.h utils/sha256.h
$(LIFECYCLE_SCENARIOS): build/tests/cases/machine/%: tests/cases/machine/%.c \
                        tests/cases/machine/lifecycle.c tests/cases/machine/lifecycle.h \
                        $(ETUDE_CASE_LIB_SRC) $(ETUDE_CASE_LIB_HDRS)
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Iutils
# The selfbuild scenario pads the kernel to the slot utils/bootslot.h sets.
build/tests/cases/machine/selfbuild_scenario: utils/bootslot.h
$(DISK_SCENARIOS): build/tests/cases/machine/%: tests/cases/machine/%.c \
                   tests/cases/machine/fileio.c tests/cases/machine/fileio.h \
                   tools/image/host_io.h \
                   $(ETUDE_CASE_LIB_SRC) $(ETUDE_CASE_LIB_HDRS)
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Iutils

# The machine scenarios that also link the reader of a probe's report on the
# console (tests/cases/machine/console_report.c), for the cases whose probe
# runs inside the machine and reports there.
PROBE_SCENARIOS = build/tests/cases/machine/dgram_scenario \
                  build/tests/cases/machine/load_scenario \
                  build/tests/cases/machine/persist_scenario \
                  build/tests/cases/machine/raw_scenario \
                  build/tests/cases/machine/socket_scenario
$(PROBE_SCENARIOS): build/tests/cases/machine/%: tests/cases/machine/%.c \
                    tests/cases/machine/console_report.c tests/cases/machine/console_report.h \
                    $(ETUDE_CASE_LIB_SRC) $(ETUDE_CASE_LIB_HDRS)
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Itools/etude/guest -Iutils

# The network scenarios share netcase.c, and so do the scenarios of the GRUB
# disks and the development tools' scenario, which log in and type at the
# console as they do.
NET_SCENARIOS = build/tests/cases/machine/d3d_scenario build/tests/cases/machine/games_scenario \
                build/tests/cases/machine/saveupdate_scenario \
                build/tests/cases/machine/bedforward_scenario \
                build/tests/cases/machine/browser_scenario \
                build/tests/cases/machine/gameswm_scenario \
                build/tests/cases/machine/desktop_scenario \
                build/tests/cases/machine/desktops_scenario \
                build/tests/cases/machine/camera_scenario \
                build/tests/cases/machine/zoom_scenario \
                build/tests/cases/machine/obs_scenario \
                build/tests/cases/machine/steam_scenario \
                build/tests/cases/machine/tailscale_scenario \
                build/tests/cases/machine/i915fake_scenario \
                build/tests/cases/machine/diskdiag_scenario \
                build/tests/cases/machine/ssh_scenario build/tests/cases/machine/e1000_scenario \
                build/tests/cases/machine/metal_scenario build/tests/cases/machine/netconsole_scenario \
                build/tests/cases/machine/devtools_scenario \
                build/tests/cases/machine/dhcp_scenario build/tests/cases/machine/gnu_scenario \
                build/tests/cases/machine/graphics_scenario \
                build/tests/cases/machine/keyboard_scenario \
                build/tests/cases/machine/kvm_scenario \
                build/tests/cases/machine/bed_vtest_scenario \
                build/tests/cases/machine/bed_shm_scenario \
                build/tests/cases/machine/assign_scenario \
                build/tests/cases/machine/netguest_scenario \
                build/tests/cases/machine/menu_scenario \
                build/tests/cases/machine/seabios_scenario \
                build/tests/cases/machine/termconsole_scenario \
                build/tests/cases/machine/drill_scenario \
                build/tests/cases/machine/install_scenario \
                build/tests/cases/machine/sealed_scenario \
                build/tests/cases/machine/grub_scenario \
                build/tests/cases/machine/agents_scenario \
                build/tests/cases/machine/agentapi_scenario \
                build/tests/cases/machine/uefi_scenario \
                build/tests/cases/machine/wifi_scenario
$(NET_SCENARIOS): build/tests/cases/machine/%: tests/cases/machine/%.c \
                  tests/cases/machine/netcase.c tests/cases/machine/netcase.h \
                  $(ETUDE_CASE_LIB_SRC) $(ETUDE_CASE_LIB_HDRS)
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Itools/etude/guest -Iutils

build/tests/cases/machine/agents_scenario build/tests/cases/machine/agentapi_scenario: tests/cases/machine/agent_native.c tests/cases/machine/agent_native.h
build/tests/cases/machine/agents_scenario: tests/cases/machine/agent_accept.c tests/cases/machine/agent_accept.h tests/cases/machine/agent_terminal.h

# The fake API and SNTP services are compiled portable helpers.
include tests/system/fakeapi/native.mk

# The network, process and disk scenarios that read a probe's console
# report.
NETPROBE_SCENARIOS = build/tests/cases/machine/netif_scenario \
                     build/tests/cases/machine/virtionet_scenario \
                     build/tests/cases/machine/login_scenario build/tests/cases/machine/account_scenario \
                     build/tests/cases/machine/procfiles_scenario build/tests/cases/machine/credpersist_scenario \
                     build/tests/cases/machine/bootpart_scenario
$(NETPROBE_SCENARIOS): build/tests/cases/machine/%: tests/cases/machine/%.c \
                       tests/cases/machine/netcase.c tests/cases/machine/netcase.h \
                       tests/cases/machine/console_report.c tests/cases/machine/console_report.h \
                       $(ETUDE_CASE_LIB_SRC) $(ETUDE_CASE_LIB_HDRS)
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Itools/etude/guest -Iutils

build/tests/cases/machine/credpersist_scenario: tests/creddisk_rows.h

# The USB scenarios, and the input one, share usbcase.c.
USB_SCENARIOS = build/tests/cases/machine/usb_scenario build/tests/cases/machine/usbdisk_scenario \
                build/tests/cases/machine/input_scenario
$(USB_SCENARIOS): build/tests/cases/machine/%: tests/cases/machine/%.c \
                  tests/cases/machine/fileio.c tests/cases/machine/fileio.h \
                  tools/image/host_io.h \
                  tests/system/checkers/records.c tests/system/checkers/records.h \
                  tests/cases/machine/usbcase.c tests/cases/machine/usbcase.h \
                  $(ETUDE_CASE_LIB_SRC) $(ETUDE_CASE_LIB_HDRS)
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Itools/etude/guest -Iutils

build/tests/cases/machine/grow_measured: tests/system/checkers/records.c \
    tests/system/checkers/records.h

build/tests/cases/machine/metal_scenario: tests/cases/machine/metal_accept.c \
    tests/cases/machine/metal_accept.h tests/cases/machine/fileio.c tests/cases/machine/fileio.h \
    tools/image/host_io.h

build/tests/cases/host/usbchecks: tests/cases/host/usbchecks.c \
    tests/cases/host/sanitizer_tool.h \
    tests/host/compat/sanitizer_env_host.h \
    tests/system/checkers/records.c tests/system/checkers/records.h \
    $(filter-out tests/cases/host/host.c,$(ETUDE_HOSTCASE_SRC))
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Iutils $(ETUDE_PLATFORM_FLAGS) $(ETUDE_PLATFORM_LIBS)

build/tests/cases/host/krffscheck: tests/cases/host/krffscheck.c \
    tests/cases/host/native.c tests/cases/host/native.h \
    $(filter-out tests/cases/host/host.c tests/cases/host/sanitizer_tool.c tools/etude/json.c utils/sha256.c,$(ETUDE_HOSTCASE_SRC))
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    $(ETUDE_PLATFORM_FLAGS) $(ETUDE_PLATFORM_LIBS)

# host.host.pure64's program, which reads the kernel built with IA32=0
# beside the default one.
build/tests/cases/host/pure64check: tests/cases/host/pure64check.c \
    tests/cases/host/native.c tests/cases/host/native.h \
    $(filter-out tests/cases/host/host.c tests/cases/host/sanitizer_tool.c tools/etude/json.c utils/sha256.c,$(ETUDE_HOSTCASE_SRC))
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    $(ETUDE_PLATFORM_FLAGS) $(ETUDE_PLATFORM_LIBS)

# The host's side of the network cases' connections that are not logins: a
# wait for the guest's SSH server, and the ssh cases' flood.
build/tests/cases/machine/sshpeer: tests/cases/machine/sshpeer.c
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE

# The clock case's reference, which answers the guest with the host's clocks.
build/tests/cases/machine/clockpeer: tests/cases/machine/clockpeer.c
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE

# The stall suite's peer, which probes the guest's sshd and streams through
# its echo service while the load runs.
build/tests/cases/machine/stall_peer: tests/cases/machine/stall_peer.c
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE

# The scenarios of the installer, data partition and grow cases drive their
# machines at the console, each linked with the console driver, drive.c, and
# the code that the scenarios of each suite share, lib_SUITE.c.
CONSOLE_SCENARIOS = build/tests/cases/machine/datapart_scenario \
                    build/tests/cases/machine/grow_entry_at_end \
                    build/tests/cases/machine/grow_interrupted \
                    build/tests/cases/machine/grow_machine_gpt \
                    build/tests/cases/machine/grow_machine_mbr \
                    build/tests/cases/machine/grow_measured \
                    build/tests/cases/machine/grow_ram_full \
                    build/tests/cases/machine/installer_alone \
                    build/tests/cases/machine/installer_install \
                    build/tests/cases/machine/installer_mounted \
                    build/tests/cases/machine/installer_reflash \
                    build/tests/cases/machine/installer_rehearse_sitting \
                    build/tests/cases/machine/installer_repair_convert \
                    build/tests/cases/machine/installer_repair_convert_stopped \
                    build/tests/cases/machine/installer_repair_cut \
                    build/tests/cases/machine/installer_repair_restore \
                    build/tests/cases/machine/installer_repair_resume \
                    build/tests/cases/machine/installer_spoiled \
                    build/tests/cases/machine/installer_stick_update
CONSOLE_LIB = tests/cases/machine/netcase.c \
              tests/cases/machine/drive.c tests/cases/machine/lib_grow.c \
              tests/cases/machine/lib_installer.c tests/cases/machine/lib_installer_repair.c \
              tests/cases/machine/lib_installer_repair_disk.c
$(CONSOLE_SCENARIOS): build/tests/cases/machine/%: tests/cases/machine/%.c $(CONSOLE_LIB) \
                      $(CONSOLE_LIB:.c=.h) $(ETUDE_CASE_LIB_SRC) $(ETUDE_CASE_LIB_HDRS)
	@mkdir -p $(@D)
	$(ETUDE_LINK) -std=c99 -D_DEFAULT_SOURCE -Itools/etude/include -Itools/etude \
	    -Itools/etude/posix -Itools/etude/guest -Iutils -Itests/cases/machine

MACHINENET = build/tools/dev/machine_net
$(ASCIISCAN): tools/verify/asciiscan.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)
$(MACHINENET): tools/dev/machine_net.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)

# The import check of etude's Windows programs (tools/etude/win/pecheck.c):
# no MSYS2 or Cygwin runtime, only Windows's own libraries. It is built here
# so that its selftest runs under `tests/run style`.
PECHECK = build/tools/etude/win/pecheck
$(PECHECK): tools/etude/win/pecheck.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)

# The guest-build guard (tools/verify/guestcheck.c): the three guest makefiles
# against the host build they mirror.
$(GUESTCHECK): tools/verify/guestcheck.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)

# The digest tool (tools/verify/sha256.c), which the scripts run in place of
# sha256sum or shasum. A script run outside make asks make for it, as for every
# other host program here, so that it is never compiled without -Werror.
$(SHA256TOOL): tools/verify/sha256.c
	@mkdir -p $(dir $@)
	$(HOST_LINK)

# --- Validation stamps. A validator is a prerequisite of a stamp between a
#     finished artifact and what uses it, so an edit to the checker checks the
#     artifact again without rebuilding it. A new artifact is checked inside
#     the recipe that makes it (the kernel link, mkimage), which keeps the
#     previous one when the check fails. A check here that fails removes the
#     artifact and its stamp and stops, so the next run rebuilds it through
#     the ordinary rules. fsck would clear an image's dirty flag in place, so
#     the image stamp runs only the set-id inventory, which writes nothing. ---
$(ARCH_BUILD)/rach2/.kernel-checked: $(KERNEL) $(ELFCHECK)
	@$(ELFCHECK) --kernel $(KERNEL) || { rm -f $(KERNEL) $@; exit 1; }
	@touch $@

$(TCC_VALIDATED): $(TCC_STAMP) tools/inspect/check_link.sh
	@CHECK_LINK_NM=$(CROSS_PREFIX)nm sh tools/inspect/check_link.sh $(LIBC_A) $(TCC_STAGE)/libtcc1.a \
	    $(ARCH_MUSL)/lib/crt1.o $(ARCH_MUSL)/lib/crti.o \
	    $(ARCH_MUSL)/lib/crtn.o || { rm -rf $(TCC_STAGE) $@; exit 1; }
	@touch $@

$(PDPMAKE_VALIDATED): $(PDPMAKE_STAMP) $(ELFCHECK)
	@$(ELFCHECK) --arch $(ARCH) $(PDPMAKE_BIN) || { rm -f $(PDPMAKE_BIN) $@; exit 1; }
	@touch $@

$(IMAGES_DIR)/%.checked: $(IMAGES_DIR)/%.krffs $(SETIDCHECK) tools/inspect/setid.allow
	@$(SETIDCHECK) --image $< --manifest krffs/manifests/$*.manifest \
	    || { rm -f $< $@; exit 1; }
	@touch $@

all images: $(ARCH_BUILD)/rach2/.kernel-checked $(TCC_VALIDATED) $(PDPMAKE_VALIDATED)
test-image: $(IMAGES_DIR)/test.checked
os-simple-image: $(IMAGES_DIR)/os-simple.checked
os-real-image: $(IMAGES_DIR)/os-real.checked

# --- The component sub-makes and the order between them. ---
#
# `rach2`, `ish` and `krffs` are not in this rule: each has a file rule above
# that runs its sub-make, and a component name that ran one as well would give
# two routes to the same sub-make with no edge between them. Under `make -j`
# both would run at once, compile every object twice into the same files, and
# link an object the other job was writing. Each of the three names its file
# instead, and each file rule runs its sub-make on every invocation, which is
# what keeps an edited source built.
$(filter-out rach2 ish krffs,$(BASE_DIRS)) $(FULL_DIRS):
	@echo "$(notdir $@): building"
	@$(MAKE) --no-print-directory -C $@

rach2: $(KERNEL)
ish: $(ARCH_BUILD)/ish/ish
krffs: build/krffs/mkfs.krffs

# krffs waits for the vendored musl because mkhash compiles musl's SHA-512
# crypt from its source, which exists only once build_libc.sh has extracted
# the pinned tarball; without this edge a tree with no build (a fresh clone,
# or after make distclean) builds krffs first and cannot find the file. The
# edges are the inputs the components share: krffs compiles the extracted
# crypt source, tests and utils link the installed musl, and Doom compiles
# with its <sys/soundcard.h>. The kernel, ish and the KRFFS tools share no
# input, so `make -j` builds them together.
krffs: check-libc

# The components that compile or stage musl's installed files list them as
# prerequisites, so a deleted header, library or crypt source is rebuilt by the
# rules above before a sub-make would fail on it.
ifneq ($(MUSL_OUTPUTS),)
krffs tests utils tools/etude/guest ports/doom: $(MUSL_OUTPUTS)
endif
tests: $(LIBC_STAMP)
utils: $(LIBC_STAMP)
ports/doom: $(LIBC_STAMP)
tools/etude/guest: $(LIBC_STAMP)

# nix-init, the first program of a NixOS root (utils/nix-init/Readme.md), is
# for x86-64 alone, so it is no part of BASE_DIRS, which build for either
# architecture: `make ARCH=x86_64 nix-init`. Its sub-make refuses any other
# ARCH, before which nothing of that architecture is built for it.
NIXINIT_BIN = $(ARCH_BUILD)/nix-init/nix-init
.PHONY: nix-init
nix-init: $(NIXINIT_BIN)
ifeq ($(ARCH),x86_64)
$(NIXINIT_BIN): $(LIBC_STAMP) $(MUSL_OUTPUTS)
endif
$(NIXINIT_BIN): ask-the-sub-make | preflight
	@echo "nix-init: building"
	@$(MAKE) --no-print-directory -C utils/nix-init

# --- The RAM-disk images. Each is a file target staged from its manifest
#     with mkimage.sh (dd, mkfs.krffs and stageimage.krffs) into
#     build/images/. The stager writes every host input it read into a .d
#     file beside the image, included below, so an untouched tree restages
#     nothing and a changed, added or removed input restages the images that
#     have it. Staged component files wait for their builders before make
#     reads their times again, and the order-only components also build the
#     files missing when make first reads a clean tree's manifests. ---

images: test-image os-simple-image os-real-image os-real-ext2

# The manual pages: mdoc under man/, one file per page in its section's
# directory, rendered by man/render.sh to plain text under build/man/catN,
# which the manifests stage under /usr/share/man, and to HTML under
# build/man/html for reading off the machine. An image that carries pages
# names $(MAN_CAT) among its prerequisites, so a changed page restages it.
MAN_SOURCES = $(wildcard man/man[0-9]/*.[0-9])
MAN_CAT = $(patsubst man/man%,build/man/cat%,$(MAN_SOURCES))
build/man/cat%: man/man% man/render.sh | preflight
	sh man/render.sh $< build/man
# The aliases are a table the images stage as it is, man/aliases, which
# the man script reads; the manifests name it, so the image rules depend
# on it through their manifest deps.
MAN_ALL = $(MAN_CAT)
.PHONY: man
man: $(MAN_ALL)
MANCHECK = build/tools/verify/mancheck
$(MANCHECK): tools/verify/mancheck.c
	@mkdir -p build/tools/verify
	$(HOST_LINK)
# `make mancheck`: every program, applet and call has a page; see the tool.
# The calls are both architectures' and x86-64's compat table of i386 calls,
# each table read with its own numbers.
.PHONY: mancheck mancheck-prepared
mancheck: $(MANCHECK) $(BUSYBOX_STAMP)
mancheck-prepared: $(MANCHECK)
mancheck mancheck-prepared:
	$(MANCHECK) man rach2/sys/arch/i686/sysnr.h rach2/sys/arch/i686/systab.c:rach2/sys/syscall_net.c $(BUSYBOX_STAGE)/applet_tables-main.h \
	    utils/programs.mk krffs/manifests/rach2-recovery.manifest krffs/manifests/os-simple.manifest \
	    krffs/manifests/os-real.manifest krffs/manifests/rach2-metal-disk.manifest \
	    krffs/manifests/rach2-term.manifest
	$(MANCHECK) man rach2/sys/arch/x86_64/sysnr.h \
	    rach2/sys/arch/x86_64/systab.c:rach2/sys/arch/x86_64/ia32_sysnr.h=rach2/sys/arch/x86_64/ia32_systab.c \
	    $(BUSYBOX_STAGE)/applet_tables-main.h \
	    utils/programs.mk krffs/manifests/rach2-recovery.manifest krffs/manifests/os-simple.manifest \
	    krffs/manifests/os-real.manifest krffs/manifests/rach2-metal-disk.manifest \
	    krffs/manifests/rach2-term.manifest
# `make syscalls` writes rach2/syscalls.md, the calls the i686, x86-64 and
# compat tables register with their numbers and pages, those the kernel's
# parts register at boot among them, or the file SYSCALLS_MD names.
SYSCALLS_MD = rach2/syscalls.md
SYSCALL_REGISTERS = $(sort $(filter-out rach2/sys/syscall.c,\
    $(shell grep -rl --include='*.c' 'struct syscall_def' rach2/sys)))
.PHONY: syscalls
syscalls: $(MANCHECK)
	$(MANCHECK) --calls man rach2/sys/arch/i686/sysnr.h rach2/sys/arch/i686/systab.c \
	    rach2/sys/arch/x86_64/sysnr.h rach2/sys/arch/x86_64/systab.c \
	    rach2/sys/arch/x86_64/ia32_sysnr.h rach2/sys/arch/x86_64/ia32_systab.c \
	    $(SYSCALL_REGISTERS) >$(SYSCALLS_MD).tmp || { rm -f $(SYSCALLS_MD).tmp; exit 1; }
	mv $(SYSCALLS_MD).tmp $(SYSCALLS_MD)

# `make programs-md`: man/programs.md, the list of the programs, from the
# manifests, the recipes and BusyBox's applet table; PROGRAMS_MD names
# another file to write, which the style check compares with it.
PROGRAMS_MD = man/programs.md
.PHONY: programs-md
programs-md: $(BUSYBOX_STAMP)
	sh man/programs.sh $(BUSYBOX_STAGE)/applet_tables-main.h > $(PROGRAMS_MD).tmp
	mv $(PROGRAMS_MD).tmp $(PROGRAMS_MD)

test-image: $(TEST_IMAGE)
os-simple-image: $(OS_SIMPLE_IMAGE)
os-real-image: $(OS_REAL_IMAGE)
os-real-ext2: $(OS_REAL_EXT2)

# The demo credentials, as file targets. Both generators do nothing when their
# output is there, but under `make -j` or a pool of suites two runs could still
# mint a key at once and race on the temporary file (`mv: authorized_keys.tmp:
# No such file or directory`). As targets, make builds each once, and
# everything that needs them says so. Each list is made again when its
# public key or the keys beside it change.
#
# What a clone has left of the key pairs that were once committed, whose
# private halves anyone has, is removed here, before make looks at the files,
# so that the rules make this clone's own and every image that had them anew.
_ := $(and $(wildcard krffs/gen_demo_key.sh),$(wildcard utils/published-keys),$(shell sh krffs/gen_demo_key.sh stale >&2))
krffs/authorized_keys: krffs/rach2_demo_ed25519.pub $(wildcard krffs/authorized_keys.extra)
	sh krffs/gen_demo_key.sh
krffs/rach2_demo_ed25519:
	sh krffs/gen_demo_key.sh
krffs/rach2_demo_ed25519.pub krffs/rach2_test_ed25519 krffs/rach2_test_ed25519.pub: | krffs/rach2_demo_ed25519
	sh krffs/gen_demo_key.sh

# The same generator writes the test account's key, which the images name
# too. The rule is ordered behind the root key so the two never mint at once,
# and a run of the generator leaves a key that is there alone, so this mints
# only a test key that is missing on its own.
krffs/test_authorized_keys: krffs/rach2_test_ed25519.pub $(wildcard krffs/test_authorized_keys.extra) | krffs/authorized_keys
	sh krffs/gen_demo_key.sh

# The password hashes are minted by the krffs hasher, so a tree with no build
# directory yet builds the krffs tools before it mints; order-only, since a
# rebuilt hasher must not remint hashes the images already carry. The script
# is a prerequisite, so a change to the lines it writes reaches a tree that
# has a shadow: it keeps the hashes, brings the other fields up to date and
# touches the file.
krffs/shadow: krffs/gen_demo_password.sh | build/krffs/mkfs.krffs
	sh krffs/gen_demo_password.sh

# `make recovery-key`: put this clone's key into the recovery system, so a
# machine built here can be updated over the network. An image built without
# that key starts no SSH server at all and the only way in is the keyboard,
# which is what its absence means. A test run's preparation, `etude prepare`,
# mints it before it builds anything, since the suites that update a machine
# do it through recovery over SSH; a plain `make` does not.
# RECOVERY_EXTRA_KEYS names an operator's public key file; when set,
# recovery-key replaces the recovery list with this tree's keys and that file.
# Without it, an existing recovery list is preserved.
.PHONY: recovery-key
recovery-key: krffs/authorized_keys
	sh krffs/gen_recovery_key.sh krffs/authorized_keys krffs/recovery_authorized_keys "$(RECOVERY_EXTRA_KEYS)"
	@echo "recovery-key: ready: krffs/recovery_authorized_keys"

# An order-only prerequisite, so the demo key being newer never overwrites a
# key somebody put here by hand: this rule mints one where there is none and
# leaves an existing one alone.
krffs/recovery_authorized_keys: | krffs/authorized_keys
	sh krffs/gen_recovery_key.sh krffs/authorized_keys $@

# `make no-recovery-key`: the other direction, for an image somebody else runs.
# Every artifact that can embed a key is removed with it, under both names.
# Make reads the name of a keyed artifact when it starts, so removing the key
# does not make one out of date; and an image built in the same command that
# minted the key has a key under the plain name. One left behind would be
# written to a stick by a later command that named it. The key is one for
# both architectures, so the images of both are removed.
.PHONY: no-recovery-key
no-recovery-key:
	rm -f krffs/recovery_authorized_keys
	for d in $(addsuffix /images,$(ARCH_BUILDS)); do \
	    rm -f $$d/rach2-recovery-with-key.krffs $$d/rach2-recovery-with-key.iso \
	          $$d/rach2-install-stick-with-key.img $$d/rach2-sealed-with-key.disk \
	          $$d/os-real-grub-with-key.disk $$d/os-real-grub-ext[34]*.disk \
	          $$d/rach2-recovery.krffs $$d/rach2-recovery.iso \
	          $$d/rach2-install-stick.img $$d/install-test-stick.img \
	          $$d/rach2-sealed.disk $$d/os-real-grub.disk; \
	done
	@echo "no-recovery-key: the recovery system will answer nobody"

# `make release`: the artifacts a person hands to somebody else, the install
# stick and the recovery ISO, built from a tree with no recovery key. A key
# built into them lets whoever holds its private half into their recovery
# system, and a release and a development build look the same from outside,
# so a release is refused while this tree has a key, when make reads this
# file and before anything is built. A key minted later in the same command
# is refused by tools/image/keyname.sh, since the names were chosen without
# it. RELEASE=1 asks the same of every goal but the three that remove things,
# and `make no-recovery-key` makes a tree that can build a release.
RELEASE_GOALS = rach2-install-stick rach2-recovery-iso
ifneq ($(filter release,$(MAKECMDGOALS))$(filter 1,$(RELEASE)),)
ifneq ($(filter-out clean distclean no-recovery-key,$(or $(MAKECMDGOALS),all)),)
ifneq ($(wildcard krffs/recovery_authorized_keys),)
$(error release: refused: krffs/recovery_authorized_keys is present, so every recovery artifact would let its key in; run make no-recovery-key first)
endif
endif
endif
.PHONY: release
release: $(RELEASE_GOALS)
	@echo "release: built: $(INSTALL_STICK) $(RECOVERY_ISO)"

DEMO_CREDS = krffs/authorized_keys krffs/shadow

IMAGE_TOOLS = tools/image/extprofile.sh krffs/mkimage.sh krffs/programs.sh $(SETIDCHECK) tools/inspect/setid.allow \
              build/krffs/mkfs.krffs build/krffs/stageimage.krffs

-include $(TEST_IMAGE).d $(OS_SIMPLE_IMAGE).d $(OS_REAL_IMAGE).d
# An image's `exec-dir` directories are judged by the programs in them, which
# IMAGE.programs records, and not by their own times, which a suite's work
# directory made beside the programs moves (krffs/programs.sh). The record is
# written again here, before make compares times, when the set has changed.
_ := $(shell sh krffs/programs.sh check $(wildcard $(IMAGES_DIR)/*.programs))

# The musl test programs (tests/musl/*.c, built into build/tests/musl/ or
# build/x86_64/tests/musl/) are built by their own script for the architecture
# RACH2_ARCH names. They test the ported libc end to end from the test image.
musl-programs: $(LIBC_STAMP)
	RACH2_ARCH=$(ARCH) sh tests/musl/build.sh

# The test image: the freestanding syscall probes plus the musl integration
# programs. The default suite boots it and judges each probe by its exit
# status; `make test` runs the style checks, the host tests and the core
# tier, which includes that suite. It is the RAM root of the suites that boot
# it, and loopdevprobe copies a 4 MiB image onto it, so it keeps 5 MiB free:
# 22 MiB, including sox_ng.
$(TEST_IMAGE): $(DEMO_CREDS) krffs/manifests/test.manifest $(MANIFEST_DEPS_test) $(IMAGE_TOOLS) | preflight krffs rach2 tests musl-programs utils ish tools/etude/guest \
              check-dropbearmulti sox_ng kbd
	$(MKIMAGE) krffs/manifests/test.manifest $@ 22 5120

# The disk of etude's cases that boot a KRFFS root on disk, such as those of
# tests/cases/guest.stress.json: 64 MiB with a KRFFS partition of 48, of which
# each case boots a private copy. A case's preparation names it as a goal.
$(ETUDE_DISK): krffs/manifests/etude-disk.manifest $(MANIFEST_DEPS_etude_disk) $(MKDISK) $(IMAGE_TOOLS) | preflight krffs tests tools/etude/guest
	$(MKDISK) krffs/manifests/etude-disk.manifest $@ 64 48

# The os-simple image: a small Unix built out of this project's own code. init
# execs /bin/login, so this image needs the account databases;
# gen_demo_password.sh mints them when krffs/shadow is absent and does nothing
# when it is there, and it is the same file os-real stages, so one password
# opens either image.
$(OS_SIMPLE_IMAGE): $(DEMO_CREDS) krffs/manifests/os-simple.manifest $(MANIFEST_DEPS_os_simple) $(IMAGE_TOOLS) | preflight krffs rach2 ish utils
	$(MKIMAGE) krffs/manifests/os-simple.manifest $@ 10

# The os-real image: the BusyBox shell and tools, the Dropbear SSH server and
# client, TinyCC and pdpmake, sox_ng, the Wi-Fi station and iw, Doom, the
# manual, the sources under /src, and an /etc and /root tree. The image is
# 47 MiB on i686 and 49 on x86-64, of which the tree with Doom's WAD takes
# 44.6 MiB on i686 and 46.5 on x86-64, whose programs are larger, as WSL builds
# them; wpa_supplicant and its tools take 3.3 MiB and 4.4 of that, and the
# small /bin/sh launcher keeps one copy of BusyBox beside sox_ng. The sources
# under /src are 27 MiB of it, staged without their Readmes, 3.3 MiB more,
# which no program on the machine reads and which the image has as one archive
# (SRC_README_ARCHIVE, above).
# The size leaves the tree, beside the free space the build requires, below,
# room for the programs and the sources to grow: 1.9 MiB on i686 and 2.0 on
# x86-64. It grows no further on i686, since each MiB more takes a MiB of the
# window below from the frames the drivers need, and a machine with 4 GiB has
# 1.3 MiB of them. stageimage names the bytes the tree needs when it outgrows
# the image.
# ACPICA's core is staged as an archive of 0.45 MiB to keep the tree small
# (vendor/acpica/build_acpica.sh).
# The image is the root the running system writes, /tmp among it, so the build
# refuses one with less than OS_REAL_FREE_KIB free; the man case alone keeps
# one of the manual's pages there at a time, the largest 279 KiB. The WAD is
# not in the repository. A build without it, as in a fresh clone, must leave
# OS_REAL_WAD_KIB more free for it, so a tree that outgrows the image fails
# there too and not only where the WAD is present.
# The module sits in the kernel's 64 MiB window, below the boot's page tables
# and the frames whose address a device is given, which alloc_kernel_frame
# takes from the window's top for the block requests, the page cache and the
# drivers' buffers; the kernel stacks and the heap come from above the window
# first. The kernel ends at 11.6 MiB on i686 and 11.9 MiB on x86-64, and the
# module follows it to 58.6 MiB and 60.9 MiB; booted by QEMU with 128 MiB of
# memory, the boot's tables take 1.2 MiB and 0.5 MiB, and 4.2 MiB and 2.7 MiB
# are left for those frames (LowTotal), of which a boot with an AHCI disk that
# four copies of /src are written to at once takes 0.6 MiB (window_free_min,
# proc(5)). On i686 the frame table, 4 bytes for each 4 KiB frame below the top
# of usable memory, is among the boot's tables, so a machine with 4 GiB takes 3
# MiB more of the window and leaves 1.3 MiB, and 0.7 after that boot; the
# module is kept well below the window for that reason. The manual's aliases
# are a table and not files, since the RAM root and a KRFFS disk walk every
# node on a lookup and hundreds of alias files would make the self-build suite
# five times slower.
# gen_demo_key.sh provisions the SSH login keys and gen_demo_password.sh the
# account passwords and /etc/shadow, each when absent; the check targets require
# each vendored binary it stages.
ifeq ($(ARCH),x86_64)
OS_REAL_MIB = 49
else
OS_REAL_MIB = 47
endif
OS_REAL_FREE_KIB = 512
OS_REAL_WAD_KIB = 4100
# The sizes in MiB of a disk of os-real and of its partition, for mkdisk.sh: the
# tree takes 45 MiB on i686 and 47 on x86-64, and the cases that compile and
# build on such a disk write a few more.
OS_REAL_DISK_MIB = 64 60
$(OS_REAL_IMAGE): $(DEMO_CREDS) krffs/manifests/os-real.manifest $(MANIFEST_DEPS_os_real) $(IMAGE_TOOLS) $(MAN_ALL) | preflight krffs rach2 $(MANIFEST_PARTS_os_real)
	$(MKIMAGE) krffs/manifests/os-real.manifest $@ $(OS_REAL_MIB) $$(($(OS_REAL_FREE_KIB)$(if $(wildcard ports/doom/doom1.wad),, + $(OS_REAL_WAD_KIB))))

# The same manifest as an ext2 volume, which `rach2.root=ext2` mounts as the
# root, or as the ext3 or ext4 one that ROOT_TYPE names: 1 GiB, sparse on the
# host. tools/image/mkext2.sh stages it through stageimage's tree mode, formats
# it with the host's mke2fs on the type's profile (extprofile.sh), sets the
# owners with debugfs, and passes it through e2fsck and the set-id guard's own
# ext2 reader before it is named. The prerequisites are the KRFFS image's, so
# the two are built from one tree.
$(OS_REAL_EXT2): $(DEMO_CREDS) krffs/manifests/os-real.manifest $(MANIFEST_DEPS_os_real) tools/image/mkext2.sh $(IMAGE_TOOLS) $(MAN_ALL) | preflight krffs rach2 $(MANIFEST_PARTS_os_real)
	sh tools/image/mkext2.sh --type $(ROOT_TYPE) krffs/manifests/os-real.manifest $@ 1024

# The metal image: what the Lenovo G50-70 boots from a USB stick. The module
# GRUB loads is the whole system, since nothing is mounted from a disk, so it
# has a shell, dropbear, the account files and the keys, and leaves out the
# compiler, /src, Doom and bootctl, which a machine with no writable disk
# cannot use. 16 MiB, of which 6 MiB must stay free: /tmp is on this root,
# and the acceptance's image row puts a file system of 4 MiB there
# (tests/cases/machine/metal/loop.krffs).
#
# The metal kernel: the same sources built read-only at the disk, into its own
# object tree so the two kernels never share one. The switch is a build switch
# and not a boot flag because a boot flag is editable at the GRUB prompt, and
# what it protects is somebody else's Windows installation.
# check_diskpolicy.sh then reads the policy back off the artifact, since there
# is nothing to check for by absence: the commands are numbers and the
# functions that issue them are static.
METAL_KERNEL = $(ARCH_BUILD)/rach2-metal/kernel
$(METAL_KERNEL): ask-the-sub-make
	@$(MAKE) --no-print-directory -C rach2 COMPONENT=rach2-metal KEXTRA=-DRACH2_DISK_READONLY
# The kernel is built only by the file rule above; see the note on
# `rach2-recovery`.
rach2-metal: krffs $(METAL_KERNEL) $(BINFIND)
	sh tools/inspect/check_diskpolicy.sh $(METAL_KERNEL) read-only

# The recovery kernel: the same sources, built with the authority to write any
# sector of the disk, into its own object tree so the two kernels never share
# one. A build switch and not a boot flag, for the reason above: a flag is
# editable at the GRUB prompt, and what this one guards is the whole disk
# rather than one file. It is a different switch from the read-only one, which
# is enforced below devfs and would stop this kernel writing the boot
# partition too, which recovery needs to do. check_recovery.sh reads the
# authority back off the artifact in both directions.
RECOVERY_KERNEL = $(ARCH_BUILD)/rach2-recovery/kernel
$(RECOVERY_KERNEL): ask-the-sub-make
	@$(MAKE) --no-print-directory -C rach2 COMPONENT=rach2-recovery KEXTRA=-DRACH2_RECOVERY
# The file rule above is the only place this kernel is built. A sub-make here
# as well would be a second invocation with no edge to the first, and a
# parallel build could run both: they write the same object files, so one
# could link while the other rewrote an object under it.
rach2-recovery: krffs rach2 $(RECOVERY_KERNEL) $(BINFIND) $(CHECKRECOVERY)
	sh tools/inspect/check_recovery.sh $(RECOVERY_KERNEL) recovery
	sh tools/inspect/check_recovery.sh $(KERNEL) ordinary
	sh tools/inspect/check_diskpolicy.sh $(RECOVERY_KERNEL) read-write

# The lock-order checker's kernel (rach2/sys/lib/lockdep.Readme.md): the
# same sources with RACH2_LOCKDEP, in an object tree of its own, so that the
# release kernel's code and size do not change. The checkpoint boots it in
# QEMU and the Lenovo's trial may; the target prints its size, which a trial
# slot of the Lenovo's, 4 MiB until the release installs, bounds.
LOCKDEP_KERNEL = $(ARCH_BUILD)/rach2-lockdep/kernel
$(LOCKDEP_KERNEL): ask-the-sub-make
	@$(MAKE) --no-print-directory -C rach2 COMPONENT=rach2-lockdep KEXTRA=-DRACH2_LOCKDEP
rach2-lockdep: $(LOCKDEP_KERNEL)
	@echo "rach2-lockdep: size: $$(wc -c < $(LOCKDEP_KERNEL)) bytes"

# A file target with the components as order-only prerequisites, as
# $(TEST_IMAGE) above is. A phony target would restage the image on every
# invocation, so each suite that boots it would restage it, and two running at
# once would restage it under each other.
$(METAL_IMAGE): Makefile $(DEMO_CREDS) krffs/manifests/rach2-metal.manifest $(MANIFEST_DEPS_rach2_metal) $(IMAGE_TOOLS) | kbd preflight krffs rach2 rach2-metal utils sox_ng check-busybox check-setid check-dropbearmulti
	$(MKIMAGE) krffs/manifests/rach2-metal.manifest $@ 16 6144

rach2-metal-image: $(METAL_IMAGE)

# The term stick's RAM image: the metal one with term, its font, Doom and the
# WAD (krffs/manifests/rach2-term.manifest). The WAD is not in Git, so a tree
# without it stops here with fetch_wad.sh's word on where one is had; the
# rule runs only when the file is absent.
$(TERM_IMAGE): Makefile $(DEMO_CREDS) krffs/manifests/rach2-term.manifest $(MANIFEST_DEPS_rach2_term) $(IMAGE_TOOLS) | kbd preflight krffs rach2 rach2-metal utils check-busybox check-setid check-dropbearmulti sox_ng ports/doom term unifont
	$(MKIMAGE) krffs/manifests/rach2-term.manifest $@ 16 2048
ports/doom/doom1.wad:
	@sh ports/doom/fetch_wad.sh

rach2-term-image: $(TERM_IMAGE)

# The recovery RAM image: what the recovery kernel loads as its root. It is the
# metal profile plus the programs that repair a disk and the pages that describe
# them, and it mounts nothing from the disk it is repairing, which is what lets
# it rewrite that disk's root.
#
# A recovery image that carries a key and one that carries none are identical
# from outside a booted machine, so the difference is in the name of every
# artifact that carries it: with a key the image is `rach2-recovery-with-key`,
# and so are the ISO, the install stick, the sealed disk and the GRUB disk
# built from it. A person about to write a stick reads the name of the file
# being written.
RECOVERY_NAME = rach2-recovery
RECOVERY_KEY_TAG =
ifneq ($(wildcard krffs/recovery_authorized_keys),)
RECOVERY_NAME = rach2-recovery-with-key
RECOVERY_KEY_TAG = -with-key
endif
RECOVERY_IMAGE = $(IMAGES_DIR)/$(RECOVERY_NAME).krffs
RECOVERY_ISO = $(IMAGES_DIR)/$(RECOVERY_NAME).iso
# The recovery system's root is 11 MiB of RAM: its programs take 9.3 MiB on
# i686 and 10.4 on x86-64, 3.3 and 4.4 of them the Wi-Fi station and iw, half
# a mebibyte mke2fs and 0.8 tune2fs and dumpe2fs, and the rest is where the
# system writes, the plan of a machine's grow in /tmp among it, so the build
# refuses an image with less than 512 KiB free. The suites' disks give it and
# its kernel a recovery partition of 20 MiB, and an installed disk one of 64.
# The installer case's keyless copy takes the same size.
RECOVERY_MIB = 11
$(RECOVERY_IMAGE): $(DEMO_CREDS) krffs/manifests/rach2-recovery.manifest $(MANIFEST_DEPS_rach2_recovery) $(IMAGE_TOOLS) $(MAN_ALL) tools/image/keyname.sh | kbd hostap iw preflight krffs rach2 rach2-recovery utils check-busybox check-setid check-dropbearmulti check-e2fsck
	@sh tools/image/keyname.sh $@
	$(MKIMAGE) krffs/manifests/rach2-recovery.manifest $@ $(RECOVERY_MIB) 512

rach2-recovery-image: $(RECOVERY_IMAGE)

# The recovery image under one name whether it has a key or not, for etude's
# cases that boot it, such as those of tests/cases/machine.diskrate.json,
# whose preparation names a fixed node.
$(IMAGES_DIR)/etude-recovery.krffs: $(RECOVERY_IMAGE)
	cp $< $@.tmp && mv $@.tmp $@

# The os-real disk: the same os-real tree, but on a real disk image instead of a
# RAM-disk module: a 64 MB disk with a 60 MB KRFFS partition at LBA 2048. The
# partition is larger than the page cache's 16 MiB, so the file system on it is
# bigger than what the kernel holds in RAM at once.
os-real-disk: krffs rach2 $(MANIFEST_PARTS_os_real)
	$(MKDISK) krffs/manifests/os-real.manifest $(OS_REAL_DISK) $(OS_REAL_DISK_MIB)

# `make rach2-sealed-disk`: the disk the installer writes to a machine and the
# machine boots from. Its geometry is a contract the builder checks against the
# built image: a 64 MiB FAT32 boot partition at 1 MiB, the EFI system
# partition of its GUID table, at one sector per cluster, about 130000
# clusters, which UEFI firmware needs and bootslot's bounds take, with the two
# 16 MiB kernel slots; a 64 MiB recovery partition after it, at 4 KiB
# clusters, whose kernel and RAM image GRUB reaches
# when partition 1 cannot be read at all, and the ext2 root, 1 GiB at 130 MiB,
# the same manifest as an ext2 volume, which the candidate and the fallback
# entries both boot. The image is 1154 MiB. Its recovery partition carries the
# recovery image, so a tree with a recovery key names it
# `rach2-sealed-with-key.disk`.
#
# Its entries carry `rach2.console=term`, so the person at the machine logs in
# inside term on the framebuffer (init(8)). No test disk carries it, so the
# machine cases keep their login on COM1.
#
# The address is `rach2.ip=none`: this machine is carried between buildings and
# takes whatever the network there gives it, through `ifup -a` and udhcpc, which
# init runs before it starts the SSH server. A fixed address on the boot line
# would be one more thing to edit at the desk. The recovery image's
# `rescue-static` takes the fixed address below when no lease arrives, for the
# day the network has no server; the address, mask, prefix and gateway are
# overridable at build time for anywhere else, and the configuration checker
# holds the prefix, the mask and the script to one subnet with the gateway
# inside it before a disk is written, since a machine whose record and fallback
# disagree is one nobody can reach by either.
SEALED_ADDRESS ?= 192.168.0.105
SEALED_MASK ?= 255.255.255.0
SEALED_PREFIX ?= 24
SEALED_GATEWAY ?= 192.168.0.1
# ramoops's region on the Lenovo, a megabyte at 1 GiB in its usable RAM, so
# that a panic's record and the last boot's log survive a warm reset into the
# next boot's /sys/fs/pstore (pstore(5)).
SEALED_RAMOOPS ?= ramoops.mem_address=0x40000000 ramoops.mem_size=0x100000 \
                  ramoops.record_size=0x10000 ramoops.console_size=0x10000 ramoops.ecc=1
SEALED_DISK = $(IMAGES_DIR)/rach2-sealed$(RECOVERY_KEY_TAG).disk

# The file systems in files a fresh disk carries in /demo, one of each kind
# this kernel mounts, each with a hello.txt in it, and an empty KRFFS volume
# to copy when a person wants an image of their own. They are built here
# rather than staged from somewhere, because what they are is what the host's
# own formatters write.
FS_DEMO_DIR = $(IMAGES_DIR)/fs-demo
FS_DEMO_IMAGES = $(FS_DEMO_DIR)/fat32.img $(FS_DEMO_DIR)/exfat.img \
                 $(FS_DEMO_DIR)/ext2.img $(FS_DEMO_DIR)/krffs.img \
                 $(FS_DEMO_DIR)/empty.krffs

$(FS_DEMO_DIR)/fat32.img: krffs/demo/hello.txt
	@mkdir -p $(FS_DEMO_DIR)
	dd if=/dev/zero of=$@.new bs=1048576 count=4 2>/dev/null
	mformat -i $@.new -F -T 8192 -v RACHDEMO ::
	mcopy -i $@.new krffs/demo/hello.txt ::/hello.txt
	mv $@.new $@

$(FS_DEMO_DIR)/exfat.img: build/tests/host/mkexfatfixture
	@mkdir -p $(FS_DEMO_DIR)
	build/tests/host/mkexfatfixture $@.new --demo
	build/tests/host/mkexfatfixture --check $@.new > /dev/null
	mv $@.new $@

$(FS_DEMO_DIR)/ext2.img: krffs/manifests/fs-demo.manifest krffs/demo/hello.txt \
                         tools/image/mkext2.sh $(IMAGE_TOOLS) | krffs
	@mkdir -p $(FS_DEMO_DIR)
	sh tools/image/mkext2.sh krffs/manifests/fs-demo.manifest $@ 4

$(FS_DEMO_DIR)/krffs.img: krffs/manifests/fs-demo.manifest krffs/demo/hello.txt \
                          krffs/mkimage.sh | krffs
	@mkdir -p $(FS_DEMO_DIR)
	sh krffs/mkimage.sh krffs/manifests/fs-demo.manifest $@ 4

# Formatted and nothing else: what a person copies to make an image of their
# own, since the machine has no formatter of its own.
$(FS_DEMO_DIR)/empty.krffs: krffs/mkfs.krffs.c | krffs
	@mkdir -p $(FS_DEMO_DIR)
	dd if=/dev/zero of=$@.new bs=1048576 count=4 2>/dev/null
	build/krffs/mkfs.krffs $@.new > /dev/null
	build/krffs/fsck.krffs $@.new --strict > /dev/null
	mv $@.new $@

fs-demo-images: $(FS_DEMO_IMAGES)
.PHONY: fs-demo-images

# The host tools the disk and stick scripts run, named here because the rules
# below list them as prerequisites and make expands a prerequisite list as it
# reads it. What builds them is in mk/images.mk, which is included at the end
# of this file, after the names the rules there need.
MKMBR           = build/tools/image/mkmbr
MKGPT           = build/tools/image/mkgpt
FATCHAINS       = build/tools/image/fatchains
GRUBEMBED       = build/tools/image/grubembed
STICKCHECK      = build/tools/image/stickcheck
DISK_TOOLS      = $(MKMBR) $(MKGPT) $(FATCHAINS) $(GRUBEMBED) $(CFGCHECK) $(SHA256TOOL)
# The pinned GRUB images and their manifest, which the disk and ISO scripts
# copy and check, so that a regenerated image rebuilds what carries it.
GRUB_FILES      = $(wildcard vendor/grub/*.img) vendor/grub/bootx64.efi \
                  vendor/grub/manifest.txt vendor/grub/verify_grub.sh
MKEXFATFIXTURE  = build/tests/host/mkexfatfixture

SEALED_EXT2 = $(IMAGES_DIR)/rach2-metal-disk.ext2
$(SEALED_EXT2): $(FS_DEMO_IMAGES) $(DEMO_CREDS) krffs/manifests/rach2-metal-disk.manifest $(MANIFEST_DEPS_rach2_metal_disk) $(MAN_ALL) tools/image/mkext2.sh $(IMAGE_TOOLS) | preflight krffs rach2 utils check-busybox check-tcc check-pdpmake check-setid check-dropbearmulti check-e2fsck kbd libtsm sox_ng hostap iw ports/doom term unifont
	sh tools/image/mkext2.sh krffs/manifests/rach2-metal-disk.manifest $@ 1024
# The alias builds everything the disk is made of, then asks for the disk
# itself. The two are separate because the components are phony targets,
# which are always out of date, and a disk that named them directly would be
# rebuilt on every invocation, half a minute each time.
rach2-sealed-disk: krffs rach2 utils rach2-recovery rach2-recovery-image check-busybox check-tcc check-pdpmake check-setid check-dropbearmulti kbd sox_ng hostap iw ports/doom term unifont $(CFGCHECK)
	@$(MAKE) --no-print-directory $(SEALED_DISK)

$(SEALED_DISK): $(KERNEL) $(RECOVERY_KERNEL) $(RECOVERY_IMAGE) $(SEALED_EXT2) \
                krffs/manifests/rach2-metal-disk.manifest krffs/rescue-static.script \
                tools/image/mkdisk_grub.sh tools/image/keyname.sh $(DISK_TOOLS) $(GRUB_FILES) \
                $(CFGCHECK)
	@sh tools/image/keyname.sh $@
	@$(CFGCHECK) sealednet $(SEALED_ADDRESS) $(SEALED_PREFIX) \
	    $(SEALED_MASK) $(SEALED_GATEWAY) krffs/rescue-static.script
	RACH2_DISK_BOOT_MB=64 \
	RACH2_DISK_CLUSTER=8 \
	RACH2_DISK_RECOVERY_MB=64 \
	RACH2_DISK_APPEND="rach2.disk=ahci rach2.netconsole rach2.console=term $(SEALED_RAMOOPS)" \
	RACH2_DISK_DHCP_APPEND="rach2.ip=none" \
	RACH2_DISK_RECOVERY_KERNEL=$(RECOVERY_KERNEL) \
	RACH2_DISK_RECOVERY_IMAGE=$(RECOVERY_IMAGE) \
	RACH2_DISK_EXT2_MB=1024 \
	RACH2_DISK_EXT2_IMAGE=$(SEALED_EXT2) \
	RACH2_DISK_HELLO=krffs/demo/hello.txt \
	    sh tools/image/mkdisk_grub.sh $(KERNEL) $(SEALED_DISK)



# The GRUB disk `rach2/run_from_disk.sh` boots: the os-real system as a root of
# the type ROOT_TYPE names on the third partition, reached through the boot
# loader with no kernel given to the emulator, which is the path a machine
# takes. The suites build their own disks in tests/system/suites.mk; this one
# exists for a person, and no suite boots it, so
# tests/system/build_rules_test.sh reads its rule from the make database
# instead. Its recovery partition carries the recovery image, so a tree with a
# recovery key names it `os-real-grub-with-key.disk`.
.PHONY: os-real-grub-disk
os-real-grub-disk: krffs rach2 rach2-recovery rach2-recovery-image $(MANIFEST_PARTS_os_real)
	@$(MAKE) --no-print-directory $(OS_REAL_GRUB_DISK)

$(OS_REAL_GRUB_DISK): $(KERNEL) $(RECOVERY_KERNEL) $(RECOVERY_IMAGE) $(OS_REAL_EXT2) \
                      krffs/manifests/os-real.manifest tools/image/mkdisk_grub.sh \
                      tools/image/keyname.sh $(DISK_TOOLS) $(GRUB_FILES)
	@sh tools/image/keyname.sh $@
	RACH2_DISK_BOOT_MB=64 \
	RACH2_DISK_CLUSTER=8 \
	RACH2_DISK_RECOVERY_MB=64 \
	RACH2_DISK_RECOVERY_KERNEL=$(RECOVERY_KERNEL) \
	RACH2_DISK_RECOVERY_IMAGE=$(RECOVERY_IMAGE) \
	RACH2_DISK_EXT2_MB=1024 \
	RACH2_DISK_EXT2_IMAGE=$(OS_REAL_EXT2) \
	    sh tools/image/mkdisk_grub.sh $(KERNEL) $(OS_REAL_GRUB_DISK)


# The slow analysers (tools/verify/analyze.sh): -fanalyzer, the exhaustive
# cppcheck, clang-tidy and the linker's dead-code report. The style suite
# keeps to the fast checks.
.PHONY: analyze
analyze:
	sh tools/verify/analyze.sh

# The test entry: the source checks, the host tests and the core tier, in
# that order. The first two share a scratch directory, so the runner runs them
# alone and before the pool: the style suite builds the kernel that its
# warning check judges, and the host suite builds the host test programs with
# its own sanitizer flags. The core tier is the system suites that between
# them exercise every subsystem. The runner reads the registry, so this rule
# names no suite but the three.
test:
	@./tests/run style
	@./tests/run host
	@./tests/run core

# Bootable ISO images for real hardware: each has the kernel and one RAM-disk
# image as GRUB multiboot modules, assembled with xorriso and the pinned GRUB
# El Torito images (tools/image/mkiso.sh), as build/images/<image>.iso.
isos: test-iso os-simple-iso os-real-iso rach2-metal-iso rach2-recovery-iso
test-iso: test-image
	RACH2_ARCH=$(ARCH) sh tools/image/mkiso.sh test
os-simple-iso: os-simple-image
	RACH2_ARCH=$(ARCH) sh tools/image/mkiso.sh os-simple
os-real-iso: os-real-image
	RACH2_ARCH=$(ARCH) sh tools/image/mkiso.sh os-real
rach2-metal-iso: rach2-metal rach2-metal-image $(IMAGES_DIR)/rach2-metal.iso
rach2-recovery-iso: rach2-recovery rach2-recovery-image $(RECOVERY_ISO)

# The check targets. The staged binaries, and not the stamps, are what the
# images need: a stamp says only that its build ran, and the binary can be
# deleted or truncated afterwards while the stamp stays. Each check target is
# phony, depends on its stamp so that the build runs first, and on every make
# fails on a staged file that is missing or empty. The ELF check
# (tools/inspect/elfcheck.c) refuses what this kernel would not run: a Mach-O
# or an arm64 build, which `file(1)` would call an executable, and a
# dynamically linked program, which asks for a loader the musl roots do not
# have.
check-pdpmake: $(PDPMAKE_STAMP) $(PDPMAKE_BIN) $(ELFCHECK)
	@test -s $(PDPMAKE_BIN) || { \
	    echo "pdpmake: $(PDPMAKE_BIN) missing or empty; rm $(PDPMAKE_STAMP) and rebuild (make pdpmake)" >&2; \
	    exit 1; }
	@$(ELFCHECK) --arch $(ARCH) $(PDPMAKE_BIN)

# The size limits of e2fsprogs' programs, each about a tenth over the
# stripped size of its first i686 build, rounded up to 4 KiB, so that a
# configure that let a library or a program back in is caught here and not in
# an image. The x86-64 programs are smaller, and the limits serve both.
E2FSCK_LIMIT = 737280
RESIZE2FS_LIMIT = 430080
MKE2FS_LIMIT = 552960
TUNE2FS_LIMIT = 532480
DUMPE2FS_LIMIT = 430080
DEBUGFS_LIMIT = 1048576
check-e2fsck: $(E2FSPROGS_STAMP) $(E2FSCK_BIN) $(RESIZE2FS_BIN) $(MKE2FS_BIN) $(TUNE2FS_BIN) \
              $(DUMPE2FS_BIN) $(DEBUGFS_BIN) $(ELFCHECK)
	@for f in $(E2FSCK_BIN) $(RESIZE2FS_BIN) $(MKE2FS_BIN) $(TUNE2FS_BIN) $(DUMPE2FS_BIN) $(DEBUGFS_BIN); do test -s $$f || { \
	    echo "e2fsprogs: $$f missing or empty; rm $(E2FSPROGS_STAMP) and rebuild (make e2fsprogs)" >&2; \
	    exit 1; }; done
	@$(ELFCHECK) --arch $(ARCH) $(E2FSCK_BIN)
	@$(ELFCHECK) --arch $(ARCH) $(RESIZE2FS_BIN)
	@$(ELFCHECK) --arch $(ARCH) $(MKE2FS_BIN)
	@$(ELFCHECK) --arch $(ARCH) $(TUNE2FS_BIN)
	@$(ELFCHECK) --arch $(ARCH) $(DUMPE2FS_BIN)
	@$(ELFCHECK) --arch $(ARCH) $(DEBUGFS_BIN)
	@test $$(wc -c < $(DEBUGFS_BIN)) -le $(DEBUGFS_LIMIT)
	@size=$$(wc -c < $(E2FSCK_BIN) | tr -d ' '); test "$$size" -le $(E2FSCK_LIMIT) || { \
	    echo "e2fsprogs: e2fsck is $$size bytes, over the Makefile's E2FSCK_LIMIT of $(E2FSCK_LIMIT)" >&2; \
	    exit 1; }
	@size=$$(wc -c < $(RESIZE2FS_BIN) | tr -d ' '); test "$$size" -le $(RESIZE2FS_LIMIT) || { \
	    echo "e2fsprogs: resize2fs is $$size bytes, over the Makefile's RESIZE2FS_LIMIT of $(RESIZE2FS_LIMIT)" >&2; \
	    exit 1; }
	@size=$$(wc -c < $(MKE2FS_BIN) | tr -d ' '); test "$$size" -le $(MKE2FS_LIMIT) || { \
	    echo "e2fsprogs: mke2fs is $$size bytes, over the Makefile's MKE2FS_LIMIT of $(MKE2FS_LIMIT)" >&2; \
	    exit 1; }
	@size=$$(wc -c < $(TUNE2FS_BIN) | tr -d ' '); test "$$size" -le $(TUNE2FS_LIMIT) || { \
	    echo "e2fsprogs: tune2fs is $$size bytes, over the Makefile's TUNE2FS_LIMIT of $(TUNE2FS_LIMIT)" >&2; \
	    exit 1; }
	@size=$$(wc -c < $(DUMPE2FS_BIN) | tr -d ' '); test "$$size" -le $(DUMPE2FS_LIMIT) || { \
	    echo "e2fsprogs: dumpe2fs is $$size bytes, over the Makefile's DUMPE2FS_LIMIT of $(DUMPE2FS_LIMIT)" >&2; \
	    exit 1; }

# The compiler the guest runs, and the two things it cannot work without: its
# runtime and its own headers. The last check finds the output policy's own
# diagnostics in the staged binary, since a patch that did not apply and a
# compiler that accepts `-run` look the same from outside.
check-tcc: $(TCC_STAMP) $(TCC_OUTPUTS) $(BINFIND) $(ELFCHECK)
	@for f in $(TCC_BIN) $(TCC_STAGE)/libtcc1.a \
	          $(TCC_STAGE)/include/stdarg.h \
	          $(TCC_STAGE)/include/stddef.h \
	          $(TCC_STAGE)/include/stdbool.h \
	          $(TCC_STAGE)/include/float.h \
	          $(TCC_STAGE)/include/varargs.h; do \
	    test -s "$$f" || { echo "tcc: $$f missing or empty; rm $(TCC_STAMP) and rebuild (make tcc)" >&2; exit 1; }; \
	done
	@$(ELFCHECK) --selftest
	@$(ELFCHECK) --arch $(ARCH) $(TCC_BIN)
	@for m in "must be linked with -static" "run is not available" \
	          "shared is not available" "must be an ELF"; do \
	    $(BINFIND) "$$m" $(TCC_BIN) || { echo "tcc: the shipped compiler does not carry the output policy ($$m); rm $(TCC_STAMP) and rebuild" >&2; exit 1; }; \
	done

# Both binaries, both applet tables and both resolved configurations: the
# set-id ones are the files whose absence would be noticed last and matter
# most.
check-busybox: $(BUSYBOX_STAMP) $(BUSYBOX_OUTPUTS)
	@for f in $(BUSYBOX_BIN) $(BUSYBOX_SUID_BIN) \
	          $(BUSYBOX_STAGE)/applet_tables-main.h \
	          $(BUSYBOX_STAGE)/applet_tables-suid.h \
	          $(BUSYBOX_STAGE)/config-main \
	          $(BUSYBOX_STAGE)/config-suid; do \
	    test -s "$$f" || { echo "busybox: $$f missing or empty; rm $(BUSYBOX_STAMP) and rebuild (make busybox)" >&2; exit 1; }; \
	done

# The set-id guard (tools/inspect/setidcheck.c): privilege is gained only
# through a declared set of paths. It reads every manifest against a per-image
# allowlist, so a set-id line anywhere, under any of the six directives that
# take a mode, fails the build rather than a boot. Every file a check reads is
# a prerequisite here, since make does not order the prerequisites of one
# list among themselves. The manifest sweep needs no build product; the
# applet half reads the two applet tables the BusyBox build generates and the
# init half the three init binaries the allowlist names, so the target is
# ordered after both. Unordered, it would fail a correct tree on a header not
# yet written, or, after an edit to rach2.config, read the previous
# configuration's table and pass while the image staged a BusyBox whose
# applet the check forbids: build_busybox.sh removes and extracts the tree
# again, so for most of a rebuild the table is missing, and before that it is
# out of date. In the same way a parallel build would scan a build/utils/sbin/
# with the previous build's binaries and pass while the new ones were staged.
check-setid: $(BUSYBOX_STAMP) utils $(SETIDCHECK)
	@$(SETIDCHECK)
	@$(SETIDCHECK) --applets
check-dropbearmulti: $(DROPBEAR_STAMP) $(DROPBEAR_BIN)
	@test -s $(DROPBEAR_BIN) || { echo "dropbear: $(DROPBEAR_BIN) missing or empty; rm $(DROPBEAR_STAMP) and rebuild (make dropbear)" >&2; exit 1; }

# musl's stamp stands for two things: the installed libc the guest programs
# link against, and the extracted source tree, which krffs (mkhash's crypt)
# and the mkhash host test compile from. A copied worktree has the stamp
# without either, so both are checked here rather than let a later step fail
# on a missing file with no cause named.
check-libc: $(LIBC_STAMP) $(MUSL_OUTPUTS)
	@test -s $(LIBC_A) || { echo "libc: $(LIBC_A) missing or empty; rm $(LIBC_STAMP) and rebuild (make)" >&2; exit 1; }
	@test -f $(MUSL_CRYPT_SRC) || { echo "libc: $(MUSL_CRYPT_SRC) missing; rm $(LIBC_STAMP) and rebuild (make)" >&2; exit 1; }

# The host compile rule, the disk and stick products, the GNU layer, and the
# test suites: the fixtures the suites write and the test tools. The suites
# are included so that one dependency graph covers the product and the
# variants only a suite needs.
include mk/host.mk
include mk/term.mk
include mk/esctest2.mk
include mk/images.mk
include mk/unifont.mk
include mk/audio-tools.mk
include mk/etude-image.mk
include mk/nix-system.mk
include mk/gnu.mk
include mk/gnu-extra.mk
include mk/gnu-sanitizers.mk
include mk/gnu-fstools.mk
include mk/gnu-host-products.mk
include mk/gnu-host-checks.mk
include mk/gnu-agents.mk
-include mk/gnu-desktops.mk
include mk/gnu-image.mk
include tests/system/suites.mk
include tests/system/wifi/wifi.mk
include tests/native/native.mk

# Without the store, as in a release's full run, no output the store gave may
# stand: the stamp of each step whose outputs came from the store, or are
# links into it, is removed as make reads this file, so that the step is
# built again in this copy before anything uses it. With the store, so is the
# stamp of such a step whose entry `etude build -e` has removed. Either way,
# a stamp whose product is gone is removed too: an i686 stamp is under
# vendor/ and its product under build/, so removing build/ alone would leave
# the step taken as done. Tailscale's and runc's stamps go when any of their
# outputs does, since an image takes each of those files by name.
STEP_STAMPS = $(LIBC_STAMP) $(BUSYBOX_STAMP) $(DROPBEAR_STAMP) $(TCC_STAMP) $(PDPMAKE_STAMP) \
              $(E2FSPROGS_STAMP) $(KBD_STAMP) $(LIBTSM_STAMP) $(LIBTSM_HOST_STAMP) $(MTOOLS_STAMP) \
              $(OPENSSL_STAMP) $(LIBNL_STAMP) $(HOSTAP_STAMP) $(IW_STAMP) $(ASSIGN_QEMU_STAMP) \
              $(TAILSCALE_STAMP) $(RUNC_STAMP) $(GNU_STEP_STAMPS)
STEP_PRODUCTS = $(LIBC_STAMP):$(LIBC_A) $(BUSYBOX_STAMP):$(BUSYBOX_BIN) \
                $(DROPBEAR_STAMP):$(DROPBEAR_BIN) $(TCC_STAMP):$(TCC_BIN) \
                $(PDPMAKE_STAMP):$(PDPMAKE_BIN) $(E2FSPROGS_STAMP):$(E2FSCK_BIN) \
                $(LIBTSM_STAMP):$(LIBTSM_A) $(LIBTSM_HOST_STAMP):$(LIBTSM_HOST_A) \
                $(KBD_STAMP):$(KBD_STAGE)/loadkeys $(MTOOLS_STAMP):$(MTOOLS_BIN) \
                $(OPENSSL_STAMP):$(OPENSSL_STAGE)/lib/libcrypto.a \
                $(LIBNL_STAMP):$(LIBNL_STAGE)/lib/libnl-3.a \
                $(HOSTAP_STAMP):$(HOSTAP_STAGE)/wpa_supplicant $(IW_STAMP):$(IW_STAGE)/iw \
                $(ASSIGN_QEMU_STAMP):$(ASSIGN_QEMU) \
                $(foreach f,$(TAILSCALE_OUTPUTS),$(TAILSCALE_STAMP):$(f)) \
                $(foreach f,$(RUNC_OUTPUTS),$(RUNC_STAMP):$(f))
ifeq ($(DRY_RUN),)
_ := $(shell $(foreach p,$(STEP_PRODUCTS),[ -s "$(lastword $(subst :, ,$(p)))" ] || \
        rm -f "$(firstword $(subst :, ,$(p)))";) :)
ifeq ($(RACH2_STORE),)
_ := $(shell for f in $(STEP_STAMPS); do \
        grep -qs '^etude-step 1 [0-9a-f]* store$$' "$$f" && rm -f "$$f"; done; :)
else
_ := $(shell for f in $(STEP_STAMPS); do \
        k=$$(sed -n 's/^etude-step 1 \([0-9a-f]*\) store$$/\1/p' "$$f" 2> /dev/null); \
        [ -z "$$k" ] || [ -e '$(RACH2_STORE)/entries/'"$$k/record" ] || rm -f "$$f"; done; :)
endif
endif

# The host programs the build itself needs, which `all` builds and the
# compilation database generator reads by a dry run of their rules; named
# after the includes that define them. The KRFFS programs and the host tests
# have rules of their own, and the generator collects them separately.
HOST_TOOLS = $(BINFIND) $(CHECKRECOVERY) $(ELFCHECK) $(SETIDCHECK) $(CFGCHECK) $(PROSECHECK) $(GUESTCHECK) $(SIZECHECK) \
             $(ETUDE) $(SHA256TOOL) $(MANCHECK) $(MKMBR) $(FATCHAINS) $(GRUBEMBED) $(STICKCHECK) \
             $(MKEXFATFIXTURE) $(PCAPCHECK) $(MKFIXTURE) $(MKFATFIXTURE) \
             $(HOSTPEER) $(WAVCHECK) $(PTYDRIVE) \
             $(MKGPT) $(GROWSET) $(ASCIISCAN) $(MACHINENET) $(SCREENTEXT) \
             $(ETUDEVOLUME) $(PECHECK) $(MKUNIFONT) \
             $(MACHINE_SCENARIOS) $(PROBE_SCENARIOS) $(NET_SCENARIOS) $(NETPROBE_SCENARIOS) \
             $(USB_SCENARIOS) $(CONSOLE_SCENARIOS) \
             build/tests/cases/machine/sshpeer build/tests/cases/machine/clockpeer \
             build/tests/cases/machine/stall_peer
.PHONY: host-tools print-host-tools
host-tools: $(HOST_TOOLS)
print-host-tools:
	@echo $(HOST_TOOLS)

# Collection-only commands enter the database without enlarging `all`.
COLLECTION_TOOLS = build/tests/cases/host/host_checks_scenario \
    build/tests/cases/host/host_scripts_scenario build/tests/cases/host/family_scenario \
    build/tests/cases/host/style build/tests/cases/host/usbchecks \
    build/tests/cases/host/krffscheck build/tests/cases/host/pure64check \
    build/tests/cases/host/esctest2 build/tests/cases/host/rdptcp \
    build/tests/cases/host/nixcheck \
    build/tests/cases/machine/agent_server \
    build/tests/cases/gnu/sntpserver build/tests/system/fakeapi_test \
    build/tests/cases/netguest/nettput-host \
    build/tools/dev/native-deploy $(ARCH_BUILD)/tests/cases/host/image-channel-fixture \
    $(ARCH_BUILD)/tests/cases/machine/installer-repair-fixture \
    $(WIFI_MKCPIO) $(WIFI_HWSIMRELAY) $(AUDIO_MKRESAMPLE) $(AUDIO_RESAMPLEBENCH)
# The guest programs that the suites' rules compile, which no unit's dry run
# reaches: the assign suite's edu, KVM's SVM entry and its Rach2 guest's init,
# the init of each RAM root of its own (tests/system/suites.mk), the OOM
# pressure case's, and the loads of the mempressure and stall suites.
COLLECTION_GUESTS = build/tests/cases/assign/edu build/x86_64/tests/kvm/svm-entry \
    build/tests/kvm/rach2-init $(SOLE_GUESTS) $(ARCH_BUILD)/utils/sbin/test/oompressure-guest \
    $(ARCH_BUILD)/utils/sbin/test/memory-pressure $(ARCH_BUILD)/utils/sbin/test/stall-load
ifeq ($(OS),Windows_NT)
# Native link outputs depend on the wrapper that publishes their stable paths.
$(HOST_TOOLS) $(filter-out $(ARCH_BUILD)/tests/cases/host/image-channel-fixture \
    $(ARCH_BUILD)/tests/cases/machine/installer-repair-fixture,$(COLLECTION_TOOLS)) \
    build/tests/cases/host/host build/tools/etude/image-command: tools/etude/compile.sh
endif
.PHONY: print-native-libc-inputs
print-native-libc-inputs:
	@printf '%s\n' '$(ARCH_MUSL)' '$(MUSL_CRYPT_SRC)' '$(LIBC_STAMP)' '$(LIBC_OUTPUTS_LIST)'

.PHONY: print-collection-tools
print-collection-tools:
	@echo $(COLLECTION_TOOLS) $(COLLECTION_GUESTS)

# Fails when a kernel .c on disk is missing from C_SRC, or a C_SRC entry is
# missing from disk, so that a new kernel source cannot be left out of the
# build unnoticed. `tests/run style` runs it.
check-sources:
	@./tools/verify/check_sources.sh

# clean: each sub-make removes its own build/<component> tree (objects, .d
# files, binaries), and the images under build/images and the ISO tree go
# too. What no sub-make owns stays: the host tools under build/tools, the
# manual pages under build/man, the variant kernel directories a suite
# builds, and the vendored builds: vendor/musl/install, the extracted trees
# and the staged binaries under build/vendor. distclean removes those.
clean:
	@for dir in $(BASE_DIRS) $(FULL_DIRS) utils/nix-init; do $(MAKE) -C $$dir clean || exit 1; done
	rm -rf $(IMAGES_DIR) $(ARCH_BUILD)/iso

# distclean: clean, and every build of the vendored projects: the stamps,
# vendor/musl/install, the extracted source trees, and the whole of build/,
# with the staged binaries under build/vendor and everything of x86-64, whose
# stamps and extracted trees are under build/x86_64/vendor-work. The next
# build compiles the six projects from their tarballs. The stamps go with the
# trees they stand for: a stamp left behind while its binary went with build/
# would say work was done that was not. The rules near the top that read the
# outputs as make starts remove such a stamp when they find its output gone,
# so the two agree.
distclean: clean
	rm -f vendor/musl/.stamp vendor/busybox/.stamp vendor/dropbear/.stamp vendor/tcc/.stamp \
	      vendor/pdpmake/.stamp vendor/e2fsprogs/.stamp vendor/libtsm/.stamp \
	      vendor/musl/.outputs vendor/tcc/.outputs \
	      vendor/tcc/.validated vendor/pdpmake/.validated
	rm -rf vendor/musl/install \
	       $(LIBC_TARBALL:.tar.gz=) $(BUSYBOX_TARBALL:.tar.bz2=) \
	       $(DROPBEAR_TARBALL:.tar.bz2=) $(TCC_TARBALL:.tar.bz2=) \
	       $(PDPMAKE_TARBALL:.tgz=) $(E2FSPROGS_TARBALL:.tar.gz=) \
	       $(LIBTSM_TARBALL:.tar.gz=) vendor/libtsm/obj
	rm -rf build



ifeq ($(OS),Windows_NT)
$(ETUDE) $(LIFECYCLE_SCENARIOS) $(DISK_SCENARIOS): \
    tools/etude/win/files.h tools/etude/win/sockets.h tools/etude/win/winexec.h \
    tools/etude/win/winfmt.h tools/etude/compile.sh
endif

endif # ETUDE_WRAP
