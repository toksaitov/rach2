#!/usr/bin/env sh

#
# mkdisk_grub.sh: build a disk image with kernel slots that boots by BIOS
# and, on a GUID table, by UEFI.
#
# The disk has a GUID partition table, or an MBR when RACH2_DISK_TABLE is
# `mbr`, which boots by BIOS alone, since it has no EFI image, and three
# partitions in the same roles on either. Partition 1 is a FAT32 boot file
# system holding GRUB's menu, its environment block and two kernel slots.
# Partition 2 is a FAT32 volume for the recovery kernel and its RAM image, in
# a file system of its own so that a boot partition damaged by the writes an
# install makes still leaves a way to repair the machine. Partition 3 is the
# image RACH2_DISK_EXT2_IMAGE names, of an ext2, ext3 or ext4 volume, which
# both kernel entries boot as their root.
#
# With RACH2_DISK_ROOT_FILE, a path such as /nixos/root.ext2, the disk has no
# root partition: that volume is the data partition, entry 6 of the GUID table,
# and both kernel entries boot the root image which the volume has at the path.
# It is the layout of a machine whose NixOS system needs no other root any
# more (nix/Readme.md).
#
# On a GUID table, partition 1 is the EFI system partition, which UEFI
# firmware starts \EFI\BOOT\BOOTX64.EFI from: GRUB's EFI image, which opens
# the same menu. Partition 4 is the BIOS boot partition, in the sectors
# between the table and the first megabyte, and holds GRUB's BIOS core, since
# the sectors after the MBR are the table's. A GUID table addresses any disk,
# where an MBR stops at 2 TiB, so this is the table a new install writes. The
# MBR layout is the one on machines installed before Rach2 booted by UEFI;
# the suites of the boot loader's replacement build it, and installer-repair
# converts one.
#
# The fallback entry boots the person's own root with the previous kernel, and
# covers the one failure GRUB detects by itself, a kernel image that does not
# load. A root that does not mount is repaired from the recovery system, which
# runs from RAM and is reached whether or not the boot partition reads.
#
# GRUB's boot.img goes in the MBR and its core in the post-MBR gap of an MBR
# disk, or in the BIOS boot partition of a GPT disk (partition 1 starts at
# 1 MiB on both), so a real machine, or QEMU with no -kernel, boots
# BIOS -> MBR -> GRUB -> the kernel; UEFI firmware boots
# BOOTX64.EFI -> GRUB -> the kernel from the same disk.
#
# GRUB starts the kernel by multiboot2 on either table, since every core and
# the EFI image have that loader, so that the kernel gets a framebuffer and,
# under UEFI, the firmware's memory map.
#
# The boot partition is what an install rewrites (dev-log/23-install/plan.md):
# /boot/kernel is the candidate, the kernel padded with zeros to a fixed
# SLOT_BYTES slot whose data sectors bootctl rewrites in place on the
# machine itself; /boot/fallback is the same kernel, padded the same, which
# `bootctl fallback` rewrites from a committed candidate and nothing else;
# and /boot/grub/grubenv is the 1024-byte state block that selects between
# them, initialized to boot the candidate. The build verifies the chains of
# the five boot files and their disjointness before committing the partition,
# because the installer walks the same structures and a broken chain would
# stop every install.
#
# The disk is assembled on the host with mtools, the project MBR writer, and
# the pinned GRUB artifacts under vendor/grub/, so no GRUB toolchain and no
# Docker is needed. Run make first, which builds the kernel.
#
# Usage: ./mkdisk_grub.sh [KERNEL [OUTPUT]]
#
# The RACH2_DISK_* variables below describe the disk.
#

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/../.." && pwd)"

# The kernel and output default to the host build's, and both can be named.
# The output's default is the name the root Makefile gives the GRUB disk, with
# `-with-key` in it when this tree has a recovery key. Both defaults are in
# the build tree of the architecture ARCH names.
RACH2_ARCH=${RACH2_ARCH:-${ARCH:-i686}}
. "$REPO/mk/arch.sh"
KERNEL="${1:-$ARCH_BUILD/rach2/kernel}"
KEY_TAG=""
[ ! -f "$REPO/krffs/recovery_authorized_keys" ] || KEY_TAG=-with-key
OUT="${2:-$ARCH_BUILD/images/os-real-grub$KEY_TAG.disk}"

# Kernel command-line tokens for a disk meant for one machine, empty by
# default and appended to every menu entry (a real machine needs its address
# and its disk driver named; QEMU's defaults need neither). The network tokens
# are a set of their own, since the kernel rejects an address given twice and
# a line with `rach2.ip=none` can have no address appended to it.
EXTRA_APPEND="${RACH2_DISK_APPEND:-}"
DHCP_APPEND="${RACH2_DISK_DHCP_APPEND:-}"

# The table, `gpt` or `mbr`, and three more for the sealed disk. BOOT_MB is the
# FAT boot partition; CLUSTER is mformat's sectors-per-cluster for the recovery
# partition, and for the boot partition of an MBR disk (empty leaves mformat's
# own choice, which is one sector at these sizes); RECOVERY_MB is partition 2.
#
# The boot partition of a GPT disk is the EFI system partition, and UEFI
# firmware reads a FAT32 volume only when it has at least 65525 clusters:
# OVMF does not mount a 64 MiB one at eight sectors per cluster, which has
# 16348. So it takes one sector per cluster, whatever CLUSTER says, and at
# least 33 MiB. bootslot_open refuses a volume whose FAT exceeds
# BOOTSLOT_FAT_MAX_SECTORS (1024) or whose cluster count plus two exceeds
# BOOTSLOT_MAX_CLUSTERS (131072), which a 64 MiB partition at one sector per
# cluster, about 130000 clusters with a 1016-sector FAT, stays within. The
# build reads the count back from the volume and refuses one outside both.
# Either table's boot partition holds the two kernel slots, the menu, the
# environment block and GRUB's EFI image, which take 40 MiB with 16 MiB
# slots; that is the default, and a smaller partition is refused below.
GAP_MB=1
TABLE="${RACH2_DISK_TABLE:-gpt}"
case "$TABLE" in
    gpt) BOOT_MB="${RACH2_DISK_BOOT_MB:-40}" ;;
    mbr) BOOT_MB="${RACH2_DISK_BOOT_MB:-40}" ;;
    *)
        echo "mkdisk_grub: RACH2_DISK_TABLE is gpt or mbr, not $TABLE" >&2
        exit 1
        ;;
esac
CLUSTER="${RACH2_DISK_CLUSTER:-}"
RECOVERY_MB="${RACH2_DISK_RECOVERY_MB:-0}"
# A file to read in each FAT partition, so that every partition of a fresh
# disk has one and a person can tell which is which by reading it.
HELLO="${RACH2_DISK_HELLO:-}"
RECOVERY_KERNEL="${RACH2_DISK_RECOVERY_KERNEL:-}"
RECOVERY_IMAGE="${RACH2_DISK_RECOVERY_IMAGE:-}"
# The third partition: the ext2 root image, at most EXT2_MB in size, which
# both kernel entries boot.
EXT2_MB="${RACH2_DISK_EXT2_MB:-0}"
EXT2_IMAGE="${RACH2_DISK_EXT2_IMAGE:-}"
# The path of a root image in that volume, which is then the data partition.
ROOT_FILE="${RACH2_DISK_ROOT_FILE:-}"
# Every disk this builds has a root, because both kernel entries name one and a
# disk without it boots to nothing.
if [ "$EXT2_MB" -le 0 ]; then
    echo "mkdisk_grub: this disk would have no root; set RACH2_DISK_EXT2_MB and RACH2_DISK_EXT2_IMAGE" >&2
    exit 1
fi
if [ "$EXT2_MB" -gt 0 ] && [ "$RECOVERY_MB" -le 0 ]; then
    echo "mkdisk_grub: the ext2 partition is the third; RACH2_DISK_RECOVERY_MB must be set with it" >&2
    exit 1
fi
if [ "$EXT2_MB" -gt 0 ] && [ ! -f "$EXT2_IMAGE" ]; then
    echo "mkdisk_grub: RACH2_DISK_EXT2_IMAGE names no file ($EXT2_IMAGE)" >&2
    exit 1
fi
# The data partition is known by its label, recovery checks it by its UUID, and
# an MBR has no entry 6. The path goes on the kernel's line and into the
# environment block, so it has no character that either would take apart.
DATA_UUID=""
if [ -n "$ROOT_FILE" ]; then
    case "$ROOT_FILE" in
        *[!A-Za-z0-9_./-]* | */ | *//*) ROOT_FILE_OK="" ;;
        /*) ROOT_FILE_OK=1 ;;
        *) ROOT_FILE_OK="" ;;
    esac
    if [ "$TABLE" != gpt ] || [ -z "$ROOT_FILE_OK" ]; then
        echo "mkdisk_grub: RACH2_DISK_ROOT_FILE is an absolute path of plain characters, on a GUID table" >&2
        exit 1
    fi
    if [ "$(dd if="$EXT2_IMAGE" bs=1 skip=1144 count=16 2>/dev/null | tr -d '\0')" != "Rach2 data" ]; then
        echo "mkdisk_grub: $EXT2_IMAGE is no volume labelled 'Rach2 data', as a data partition is" >&2
        exit 1
    fi
    . "$REPO/tools/setup/e2fsprogs_path.sh"
    if ! debugfs -R "stat $ROOT_FILE" "$EXT2_IMAGE" 2> /dev/null | grep -q 'Type: regular '; then
        echo "mkdisk_grub: $EXT2_IMAGE has no file $ROOT_FILE" >&2
        exit 1
    fi
    DATA_UUID=$(od -An -tx1 -j 1128 -N 16 "$EXT2_IMAGE" | tr -d ' \n' |
        sed 's/^\(.\{8\}\)\(.\{4\}\)\(.\{4\}\)\(.\{4\}\)/\1-\2-\3-\4-/')
fi
# The time zone whose time the root's clocks show, which RACH2_DISK_ZONE names:
# a name of the zone database such as Asia/Almaty, or empty for the zone the
# image has, UTC. Unset, it is this computer's own, the path below zoneinfo/
# that its /etc/localtime leads to on Linux and on macOS, so that a disk made
# here shows the time it is here; none when that names no zone. It is written
# into the root on the disk, below, as rach2-install writes it, and the image
# is not changed.
if [ "${RACH2_DISK_ZONE+set}" = set ]; then
    ZONE=$RACH2_DISK_ZONE
    ZONE_NAMED=1
else
    ZONE=$(readlink /etc/localtime 2>/dev/null) || ZONE=""
    case "$ZONE" in
        */zoneinfo/?*) ZONE=${ZONE##*/zoneinfo/} ;;
        *) ZONE="" ;;
    esac
    ZONE_NAMED=""
fi
case "$ZONE" in
    *[!A-Za-z0-9_+/-]* | /* | */ | *//*)
        if [ -n "$ZONE_NAMED" ]; then
            echo "mkdisk_grub: RACH2_DISK_ZONE is $ZONE, which is no name of the zone database" >&2
            exit 1
        fi
        ZONE=""
        ;;
esac
if [ -n "$ROOT_FILE" ]; then
    if [ -n "$ZONE_NAMED" ] && [ -n "$ZONE" ]; then
        echo "mkdisk_grub: RACH2_DISK_ZONE is for a root partition; a root image has its own zone" >&2
        exit 1
    fi
    ZONE=""
fi
# The identities: the disk's, the MBR's disk id or the GUID table's disk GUID,
# which the menu names the roots and the boot partition by, and the two FAT
# serials, which the menu finds the partitions holding the kernels by. Pinned
# here, distinct from each other so a search by serial finds one partition,
# and the same on every disk this image is installed to. The labels are what
# the core image searches for and are the same on every disk.
MBR_ID=1acef00d
DISK_GUID=1acef00d-0f1e-4d2c-8b3a-c0ffee000001
FAT_SERIAL=1acef00d
RECOVERY_SERIAL=1acef003
BOOT_LABEL=RACH2BOOT
RECOVERY_LABEL=RACH2RECOV
# The root by identity: the disk id and the entry, with the type beside it, so
# a clone of this disk behind it is not taken for it and a partition of the
# wrong kind is refused by name. Both kernel entries take the same root, the
# ext2 one.
if [ "$TABLE" = gpt ]; then
    DISK_IDENTITY="GPTID=$DISK_GUID"
else
    DISK_IDENTITY="MBRID=$MBR_ID"
fi
CANDIDATE_ROOT="rach2.root=$DISK_IDENTITY,3 rach2.rootfstype=ext2 "
FALLBACK_ROOT=$CANDIDATE_ROOT
# Without a root partition the candidate's root is what `rach2_image` says, and
# the fallback boots the same image with the previous kernel.
if [ -n "$ROOT_FILE" ]; then
    CANDIDATE_ROOT=""
    # shellcheck disable=SC2016 # GRUB expands the variable, not the shell
    FALLBACK_ROOT='rach2.rootimage=${rach2_rootimage} '
fi

# Two builds of one tree write the same FAT volumes. mformat would pick a
# random volume serial and mcopy would stamp each directory entry's creation
# and access dates from the clock; the serials are pinned above, and the dates
# come from SOURCE_DATE_EPOCH, the standard name, which mtools honours. A
# caller that has one already keeps it, so this disk agrees with whatever else
# that caller is building. The machine's SSH host key and password salt are
# made for each tree, so two trees give different disks. The GRUB bytes are
# pinned under vendor/grub/ and verified before use.
SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1700000000}"
export SOURCE_DATE_EPOCH

# The kernel slots, /boot/kernel and /boot/fallback: bootctl rewrites these
# bytes in place and never touches FAT metadata, so the files' size is fixed
# at build time. It is BOOTSLOT_SLOT_BYTES of utils/bootslot.h, its one home,
# read from the header's define line: room for years of the kernel's growth,
# and for the kernel TinyCC builds on the machine itself, which is larger
# than GCC's. A boot partition takes two slots and 8 MiB besides, for the
# FATs, GRUB's EFI image and the small files.
SLOT_BYTES=$(sed -n 's/^.define BOOTSLOT_SLOT_BYTES  *\([0-9][0-9]*\).*/\1/p' "$REPO/utils/bootslot.h")
if [ -z "$SLOT_BYTES" ]; then
    echo "mkdisk_grub: utils/bootslot.h defines no BOOTSLOT_SLOT_BYTES" >&2
    exit 1
fi
BOOT_MIN_MB=$((2 * SLOT_BYTES / 1048576 + 8))
if [ "$BOOT_MB" -lt "$BOOT_MIN_MB" ]; then
    echo "mkdisk_grub: a boot partition of $BOOT_MB MiB cannot hold two $SLOT_BYTES-byte" \
         "kernel slots; RACH2_DISK_BOOT_MB is $BOOT_MIN_MB or more" >&2
    exit 1
fi
# The rewritable menu's slot. bootctl overwrites these bytes in place and never
# extends the file or moves its chain, so the size is fixed at build time and is
# a whole number of clusters at either geometry this script produces.
MENU_BYTES=8192
# The ext2 partition begins where the recovery partition ends. A spare MiB ends
# the disk, for the last partition to end before the end of the device and for
# the second copy of a GUID table.
EXT2_START_MB=$((GAP_MB + BOOT_MB + RECOVERY_MB))
DISK_MB=$((EXT2_START_MB + EXT2_MB + 1))
if [ "$EXT2_MB" -le 0 ]; then
    DISK_MB=$((GAP_MB + BOOT_MB + RECOVERY_MB + 1))
fi

if [ ! -f "$KERNEL" ]; then
    echo "mkdisk_grub: kernel not built ($KERNEL); run 'make' first" >&2
    exit 1
fi
for t in mformat mmd mcopy; do
    command -v "$t" >/dev/null 2>&1 || {
        echo "mkdisk_grub: mtools is required (brew install mtools, or apt install mtools)" >&2
        exit 1
    }
done

# The MBR and GUID table writers, the chain reader and the GRUB embedder,
# which make builds when one is missing or older than its source.
MKMBR="$REPO/build/tools/image/mkmbr"
make -s -C "$REPO" build/tools/image/mkmbr "ARCH=$RACH2_ARCH" || exit 1
MKGPT="$REPO/build/tools/image/mkgpt"
make -s -C "$REPO" build/tools/image/mkgpt "ARCH=$RACH2_ARCH" || exit 1
FATCHAINS="$REPO/build/tools/image/fatchains"
make -s -C "$REPO" build/tools/image/fatchains "ARCH=$RACH2_ARCH" || exit 1
GRUBEMBED="$REPO/build/tools/image/grubembed"
make -s -C "$REPO" build/tools/image/grubembed "ARCH=$RACH2_ARCH" || exit 1

# Every intermediate lives in this run's own directory, so two profiles
# building in parallel (the suites do) cannot overwrite each other's
# configuration or partition images. The trap clears it and the unrenamed
# output on any exit; the finished disk appears only through the final mv.
mkdir -p "$ARCH_BUILD/images" || exit 1
TMPD=
NEW=
trap 'rm -rf ${TMPD:+"$TMPD"} ${NEW:+"$NEW"}' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
TMPD="$(mktemp -d "$ARCH_BUILD/images/mkdisk.XXXXXX")"
# The unrenamed output has this run's process number in its name for the same
# reason: two builds of one disk under one fixed name would remove each
# other's file, and make would delete the disk both wanted.
NEW="$OUT.$$.new"
GRUB_CFG="$TMPD/grub-disk.cfg"
RECOVERY_CFG="$TMPD/grub-recovery.cfg"
EMBED_CFG="$TMPD/grub-embed.cfg"

# The pinned GRUB artifacts: copied into this run's directory first, then
# the copies verified against the manifest, so the bytes checked are the
# bytes written to the disk and a regeneration racing this build cannot
# slip a file between the check and the read.
# A GPT disk takes the core that reads a GUID table, and GRUB's EFI image.
if [ "$TABLE" = gpt ]; then
    CORE=gpt-core.img
else
    CORE=disk-core.img
fi
cp "$REPO/vendor/grub/bios-boot.img" "$TMPD/bios-boot.img"
cp "$REPO/vendor/grub/$CORE" "$TMPD/$CORE"
cp "$REPO/vendor/grub/bootx64.efi" "$TMPD/bootx64.efi"
sh "$REPO/vendor/grub/verify_grub.sh" \
    "bios-boot.img=$TMPD/bios-boot.img" \
    "$CORE=$TMPD/$CORE" \
    "bootx64.efi=$TMPD/bootx64.efi"

# The desktops the root offers, which RACH2_DISK_DESKTOPS names, separated by
# spaces: each gets an entry of the menu that starts it for that boot. A root
# with none, the default, gets only the console's entry before the advanced
# options. The menu orders them xfce, sway, kiosk and then the rest in sorted
# order, as rach2-install's update orders a root's /usr/share/rach2/desktops,
# and a name that is not a GRUB id this menu could use is refused.
DESKTOPS=""
# shellcheck disable=SC2086 # the names are split into words on purpose
for d in xfce sway kiosk $(printf '%s\n' ${RACH2_DISK_DESKTOPS:-} | LC_ALL=C sort -u); do
    case " ${RACH2_DISK_DESKTOPS:-} " in *" $d "*) ;; *) continue ;; esac
    case " $DESKTOPS " in *" $d "*) continue ;; esac
    case "$d" in
        candidate | fallback | recovery | text | console | advanced | trialroot | *[!a-z0-9_-]* | [!a-z0-9]*)
            echo "mkdisk_grub: RACH2_DISK_DESKTOPS names $d, which is no desktop's entry id" >&2
            exit 1
            ;;
    esac
    DESKTOPS="${DESKTOPS:+$DESKTOPS }$d"
done

# The menu on partition 1, /boot/grub/grub.cfg. Its own comments state the
# order of its entries and the install contract. The serial terminal copies
# loader errors into the log of the machine's console.
cat > "$GRUB_CFG" <<'CFG'
serial --unit=0 --speed=115200
terminal_output serial console
load_env

# Every entry of the candidate calls this before it loads the kernel. It sets
# recordfail in the block, which only a boot that came up clears, and gives
# the entry the words of its root in `rach2_image`. Without `rach2_rootimage`
# that is nothing, and the entry's own rach2.root word names the root. With
# it, which `bootctl image` sets, the root is that image on the data
# partition, whatever rach2.root says. `rach2_generation`, which `bootctl
# generation` sets, names another record of the image for one boot: it is
# emptied here, so that the boot after it takes the image's own record, and
# the mark is `generation` and not `1`, so that this boot's failure leads to
# that record and only a failure of the record's own to the previous kernel.
# The two names are exported for the text mode's entry, whose submenu has
# only exported variables.
export rach2_rootimage
export rach2_generation
RACH2_IMAGE_EXPORT
function rach2_candidate {
    RACH2_SET_MARK
    set rach2_image=
    if [ -n "${rach2_rootimage}" ]; then
        set rach2_image="rach2.rootimage=${rach2_rootimage}"
        if [ -n "${rach2_generation}" ]; then
            set recordfail=generation
            set rach2_image="${rach2_image} rach2.generation=${rach2_generation}"
            set rach2_generation=
            save_env rach2_generation
        fi
    fi
    save_env recordfail
}

# Every entry this file owns is defined before the rewritable half is read, and
# the order below is a contract. `source` merges the second file's entries onto
# the tail of this list, so these keep the low indices whatever that file has.
# Every entry finds its own root, by the serial of the partition holding its
# kernel, wherever the firmware put this disk. GRUB does not put `root` back
# when an entry fails: the recovery entries set it to partition 2, and a
# fallback that assumed the root it started with would look for the ordinary
# kernel there and fail too, which is a machine that stops instead of falling
# back.
#
# The entries a person picks come first: one for each desktop the root
# offers, the first of them but the kiosk's the default, and then the
# console with no desktop. Each starts the candidate kernel with
# rach2.desktop=NAME right after its rach2.slot word, which the desktop's
# supervisor reads to start that session, or none, for that boot alone
# (desktop(7)); a root with no desktop ignores the word. A root with no
# desktop has the console's entry alone, and it is the default. The first
# entry but the kiosk's has the id `candidate`, which the environment block
# names, and the others the desktop's name or `console`. The kiosk's entry,
# id `kiosk`, is defined only while the block's `rach2_kiosk` names the
# kiosk's program, and is titled by it. After them is the submenu "Advanced
# options", id `advanced`: the previous kernel first, then the text mode's
# entry on BIOS, then recovery.
#
# `set fallback` takes an entry number of the top level, and an id does not
# resolve, so a menu supplied later cannot move what the fallback points at.
# It names the submenu, which GRUB 2.12 enters as it enters any submenu
# (grub_menu_execute_entry in grub-core/normal/menu.c): in a new variable
# context, holding only the exported variables, with a timeout of 0, and with
# `default` set to what follows the first `>` of the top level's `default`,
# whatever comes before it. So a fallback from `advanced>recovery` would
# start recovery again. The submenu tells the two ways in apart by
# `fallback`, which is exported for it: GRUB takes the top level's number
# out of it before it falls back, so it is empty when the submenu is the
# fallback, and the submenu then makes the previous kernel its default.
# Entered as the default, or opened by hand, it sets its own `fallback` to
# its first entry, so that an entry of it that fails to load gives way to
# the previous kernel at once. A menu with the kiosk's entry sets the top
# level's again while that entry is defined.
# A boot.cfg that is missing, truncated mid-write or wrong leaves these
# standing and the machine still boots.
#
# No line names `panic=`: the kernel's default, 30 seconds, keeps a panic's
# report on the screen that long and then resets the machine, so that a
# trial that panics comes back through the firmware to the saved default,
# the fallback, with nobody at the machine (rach2/cmdline.md), and a
# committed candidate that panics comes back to the fallback by the
# recordfail its entry left set.
#
# The kernel draws its console on a framebuffer when the loader gives one,
# and on the VGA's text mode when it does not. GRUB sets the mode that
# `gfxpayload` names when it boots the entry, and the multiboot2 command
# rewrites that variable, so each entry sets it after the command. On BIOS,
# `auto` asks the video BIOS (VBE) for the screen's preferred mode, which it
# reads from the display's EDID, and GRUB falls back to text when no mode is
# set; the text mode's entry asks for text. A machine booted by UEFI,
# which has no text mode, takes the firmware's framebuffer whatever the
# variable says.

CFG

# candidate_entry TITLE ID WORD GFX INDENT: append to the menu an entry that
# boots the candidate slot with rach2.desktop=WORD and gfxpayload=GFX, its
# lines indented by INDENT. rach2_candidate, which the menu defines, marks the
# boot in the block before the kernel is loaded and gives the words of a root
# image.
candidate_entry() {
    cat >> "$GRUB_CFG" <<ENTRY
$5menuentry "$1" --id $2 {
$5    rach2_candidate
$5    search --no-floppy --fs-uuid --set=root RACH2_BOOT_SERIAL
$5    RACH2_MULTIBOOT /boot/kernel \${rach2_image} RACH2_CANDIDATE_ROOTrach2.boot=RACH2_BOOT_PART rach2.slot=candidate rach2.desktop=$3 RACH2_APPEND_TOKENS RACH2_DHCP_TOKENS
$5    if [ "\$grub_platform" = pc ]; then set gfxpayload=$4; fi
$5    boot
$5}
ENTRY
}

# The top level: the desktops, then the console. FALLBACK is the submenu's
# number, which `set fallback` takes, counting the entries that are always
# there. The kiosk's entry is defined only while the environment block names
# its program in `rach2_kiosk`, which desktopctl(1) writes through `bootctl
# env` when root sets or clears the program, and the entry's title is that
# name; a kiosk with no program shows a terminal, which the console's entry
# already gives. So the kiosk never takes the id `candidate`, and a second
# `set fallback` counts its entry while it is defined.
FALLBACK=0
KIOSK=0
for d in $DESKTOPS; do
    case "$d" in
        xfce) title="Rach2 with the Xfce desktop" ;;
        sway) title="Rach2 with the Sway desktop" ;;
        kiosk) title="Rach2 showing only \${rach2_kiosk}" ;;
        *) title="Rach2 with the $d desktop" ;;
    esac
    if [ "$d" = kiosk ]; then
        # shellcheck disable=SC2016 # GRUB expands the variable, not the shell
        printf '%s\n' 'if [ -n "${rach2_kiosk}" ]; then' >> "$GRUB_CFG"
        candidate_entry "$title" kiosk kiosk auto "    "
        printf '%s\n' 'fi' >> "$GRUB_CFG"
        KIOSK=1
    else
        if [ "$FALLBACK" -eq 0 ]; then id=candidate; else id=$d; fi
        candidate_entry "$title" "$id" "$d" auto ""
        FALLBACK=$((FALLBACK + 1))
    fi
    echo >> "$GRUB_CFG"
done
if [ "$FALLBACK" -eq 0 ]; then CONSOLE_ID=candidate; else CONSOLE_ID=console; fi
candidate_entry "Rach2 with a command line only, no desktop" "$CONSOLE_ID" console auto ""
FALLBACK=$((FALLBACK + 1))

cat >> "$GRUB_CFG" <<'CFG'

# The submenu holds what a person needs only when something is wrong. The
# previous kernel is its first entry, which the fallback starts, by the
# test on `fallback` that opens the submenu, explained above. The text
# mode's entry is the candidate's kernel with a command line on the VGA's
# text mode, for a screen the graphics mode does not suit and for the
# programs that draw in mode 13h, with no desktop, which could not draw
# there. UEFI has no text mode, and the entry would start the kernel there as
# the console's entry does, so it is defined only on BIOS. The recovery
# kernel and its RAM image are on partition 2. It mounts nothing from this
# disk, which is what lets it rewrite the root; its title says so when the
# two files are there and says they are not when they are not, since the
# entry is defined either way. `/boot/grub/recovery.cfg` on the recovery
# partition, written from the heredoc below, has a second one, which the
# core image's embedded configuration loads when the boot partition does not
# read. Both have `rach2.slot=recovery`, which is how `bootctl` running
# there knows it is running from neither kernel slot and may install into
# either. Recovery changes nothing a person did not ask for: its line has no
# `rach2.fsck`, so booting it checks and repairs nothing. `e2fsck` is
# there, and a person who came to repair a root runs it.
submenu "Advanced options" --id advanced {
    if [ -z "${fallback}" ]; then set default=fallback; else set fallback=0; fi
    menuentry "Rach2 with the previous kernel" --id fallback {
        RACH2_FALLBACK_MARK
        search --no-floppy --fs-uuid --set=root RACH2_BOOT_SERIAL
        RACH2_MULTIBOOT /boot/fallback RACH2_FALLBACK_ROOTrach2.boot=RACH2_BOOT_PART rach2.slot=fallback RACH2_APPEND_TOKENS RACH2_DHCP_TOKENS
        if [ "$grub_platform" = pc ]; then set gfxpayload=auto; fi
        boot
    }
CFG
# shellcheck disable=SC2016 # GRUB expands the variable, not the shell
printf '%s\n' '    if [ "$grub_platform" = pc ]; then' >> "$GRUB_CFG"
candidate_entry "Rach2 with a command line only, in text mode" text console text "        "
printf '%s\n' '    fi' >> "$GRUB_CFG"
cat >> "$GRUB_CFG" <<'CFG'
    menuentry "RACH2_RECOVERY_TITLE" --id recovery {
        search --no-floppy --fs-uuid --set=root RACH2_RECOVERY_SERIAL
        RACH2_MULTIBOOT /boot/recovery rach2.root=ram rach2.boot=RACH2_BOOT_PART rach2.slot=recovery RACH2_APPEND_TOKENS RACH2_DHCP_TOKENS
        RACH2_MODULE /boot/recovery.krffs
        if [ "$grub_platform" = pc ]; then set gfxpayload=auto; fi
        boot
    }
}

# `bootctl trial recovery` arms recovery for one boot, which is how a machine
# that still starts is sent to the image that can rewrite its root.

# The rewritable half. `configfile` would open a new environment context, show
# its own menu on the spot and never come back here; `source` merges into this
# one and returns. The test keeps a missing file from being an error.
#
# This file is GRUB script, so whoever can write it can direct this boot:
# `source` runs a `set next_entry=` in it, or a `multiboot` and `boot` at its
# top level, before control comes back here. That is no more than the right to
# write the kernel gives, since `bootctl kernel` replaces the kernel that boots
# next.
#
# The entries above protect against a damaged file. `bootctl` writes a new menu
# whole beside the old one and changes to it by one write, but on a disk with no
# room for that it writes in place, where a power cut leaves the old menu or the
# new one cut short. Every entry the machine needs is already defined by the
# time this line runs, so a `boot.cfg` that is missing, truncated, or
# unparseable costs only the entries it meant to add.
if [ -f /boot/boot.cfg ]; then
    source /boot/boot.cfg
fi

# The install contract (dev-log/23-install/plan.md): /boot/kernel is the
# candidate slot bootctl rewrites, /boot/fallback the untouched copy, and
# /boot/grub/grubenv the 1024-byte state block both GRUB and the installer edit
# in place. saved_entry and next_entry are compared against the exact menu ids
# and any other value selects the fallback entry, because the block has no
# checksum and a torn write can still load; next_entry is consumed here, the
# one-boot trial, since this GRUB does not consume it built-in. `default`
# names an entry of the submenu by its path, `advanced>ID`, which GRUB
# follows into the submenu; `fallback` takes the submenu's number alone:
# `get_and_remove_first_entry_number` parses it and discards anything that is
# not one, so a name would leave the machine with no automatic fallback at
# all. The order of the entries above is therefore part of this file's
# contract. `fallback` is exported for the submenu's test.
set default="advanced>fallback"
set fallback=RACH2_FALLBACK_NUMBER
RACH2_KIOSK_FALLBACK
export fallback
if [ "${saved_entry}" = "candidate" ]; then set default=candidate; fi
# A candidate that never reached user space is not booted again. Its entries
# set recordfail in the block before they load the kernel, the installed
# system's init clears it once user space runs (`bootctl booted`), and while
# it stays set the saved default gives way to the previous kernel, as
# Ubuntu's recordfail keeps a failed boot from repeating (its
# /etc/grub.d/00_header and 10_linux). Without it a committed candidate that
# panics at boot resets into itself every 30 seconds for ever, since
# `fallback` acts only when an entry fails to load. A trial armed since is
# still taken, below, since a person asked for that boot. With a root image
# the mark is cleared only once the system on it has passed its checks, and
# the mark `generation`, left by one boot of another record, does not stop
# the candidate, which then takes the image's own.
if [ "${default}" = "candidate" ]; then
    if [ "${recordfail}" = "1" ]; then set default="advanced>fallback"; fi
    RACH2_IMAGE_RETURN
fi
# A repair is not one boot. Rewriting a root takes minutes, and a machine that
# lost power in the middle of one would come back to a kernel that cannot mount
# what is there and starts no way in; the boot partition is healthy, so nothing
# falls through to the kernel entries either. So recovery can be the saved
# default as well as a one-boot trial, and an administrator leaves it there
# until the repair is finished.
if [ "${saved_entry}" = "recovery" ]; then
    set default="advanced>recovery"
fi
if [ "${next_entry}" = "candidate" ]; then
    set default=candidate
    set next_entry=
    save_env next_entry
fi
if [ "${next_entry}" = "fallback" ]; then
    set default="advanced>fallback"
    set next_entry=
    save_env next_entry
fi
if [ "${next_entry}" = "recovery" ]; then
    set default="advanced>recovery"
    set next_entry=
    save_env next_entry
fi
# One boot of the text mode's entry or of the console with no desktop, which
# only a host that edits the block arms; bootctl does not, and nothing saves
# either as the default. UEFI has no text mode's entry, and there the text
# mode's boot is the console's, which is what that entry would have started.
if [ "${next_entry}" = "text" ]; then
    if [ "$grub_platform" = pc ]; then set default="advanced>text"; else set default=RACH2_CONSOLE_ID; fi
    set next_entry=
    save_env next_entry
fi
if [ "${next_entry}" = "console" ]; then
    set default=RACH2_CONSOLE_ID
    set next_entry=
    save_env next_entry
fi

set timeout=3
CFG

# The script substitutes the per-machine tokens and the loader's commands
# into the entries through placeholders, so the heredoc above stays quoted
# and GRUB's own ${...} variables never reach the shell. The network tokens
# are a set of their own, since the kernel refuses an address given twice and
# would come up with no address at all. The values are escaped before sed
# sees them, because `&`, `\`, and the delimiter are replacement syntax and a
# token containing one would silently change; a newline would end the sed
# expression, so it is refused outright.
for v in "$EXTRA_APPEND" "$DHCP_APPEND"; do
    if [ "$(printf '%s' "$v" | wc -l)" -gt 0 ]; then
        echo "mkdisk_grub: an append token set contains a newline" >&2
        exit 1
    fi
done
# sedq STRING: print STRING with `\`, `&` and `|` escaped for the replacement
# of a sed `s|||` command.
sedq() { printf '%s' "$1" | sed 's/[\\&|]/\\&/g'; }
# A FAT serial as GRUB's `search --fs-uuid` names it: XXXX-XXXX, upper case.
fat_uuid() { printf '%s' "$1" | tr 'a-f' 'A-F' | sed 's/^\(....\)\(....\)$/\1-\2/'; }
MULTIBOOT=multiboot2
MODULE=module2
RECOVERY_TITLE="Rach2 recovery, to repair or rewrite this disk (not yet built)"
if [ -n "$RECOVERY_KERNEL" ] && [ -n "$RECOVERY_IMAGE" ]; then
    RECOVERY_TITLE="Rach2 recovery, to repair or rewrite this disk"
fi
# The second `set fallback`, for a menu with the kiosk's entry, or nothing.
if [ "$KIOSK" -eq 1 ]; then
    KIOSK_FALLBACK="s|^RACH2_KIOSK_FALLBACK\$|if [ -n \"\${rach2_kiosk}\" ]; then set fallback=$((FALLBACK + 1)); fi|"
else
    KIOSK_FALLBACK="/^RACH2_KIOSK_FALLBACK\$/d"
fi
# A disk whose two kernels boot one root image has no root of its own to fall
# back to, so its menu counts on: `recordfail` is 2 once the previous kernel has
# started as well, and a boot that finds it so has recovery check the data
# partition and restart. The mark is 3 then, the candidate boots once more and
# makes it 4, and with that the menu stays in recovery. Whatever comes up clears
# it, and an armed trial goes first. On a disk with a root partition the four
# places are the plain mark and nothing.
: > "$TMPD/return.cfg"
if [ -n "$ROOT_FILE" ]; then
    cat > "$TMPD/return.cfg" <<'CFG'
    if [ "${recordfail}" = "4" ]; then set default="advanced>recovery"; fi
    # Neither kernel brought the system up: recovery checks the data
    # partition, restarts, and the system is tried once more.
    if [ "${recordfail}" = "2" -a -z "${next_entry}" ]; then
        set recordfail=3
        save_env recordfail
        search --no-floppy --fs-uuid --set=root RACH2_RECOVERY_SERIAL
        RACH2_MULTIBOOT /boot/recovery rach2.root=ram rach2.boot=RACH2_BOOT_PART rach2.slot=recovery RACH2_APPEND_TOKENS RACH2_DHCP_TOKENS rach2.fsck=RACH2_DATA_UUID
        RACH2_MODULE /boot/recovery.krffs
        boot
    fi
CFG
    # shellcheck disable=SC2016 # GRUB expands the variables, not the shell
    set -- 'if [ "${recordfail}" = "3" ]; then set recordfail=4; else set recordfail=1; fi' \
        's/RACH2_IMAGE_EXPORT/export recordfail/' \
        's/RACH2_FALLBACK_MARK/if [ "${recordfail}" = "1" ]; then set recordfail=2; save_env recordfail; fi/'
else
    set -- 'set recordfail=1' '/^ *RACH2_IMAGE_EXPORT$/d' '/^ *RACH2_FALLBACK_MARK$/d'
fi
sed -e "s/RACH2_SET_MARK/$1/" -e "$2" -e "$3" \
    -e "/^ *RACH2_IMAGE_RETURN\$/r $TMPD/return.cfg" -e '/^ *RACH2_IMAGE_RETURN$/d' \
    "$GRUB_CFG" > "$GRUB_CFG.new"
mv "$GRUB_CFG.new" "$GRUB_CFG"
sed -e "s|RACH2_DHCP_TOKENS|$(sedq "$DHCP_APPEND")|" \
    -e "$KIOSK_FALLBACK" \
    -e "s|RACH2_DATA_UUID|$DATA_UUID|" \
    -e "s|RACH2_MULTIBOOT|$MULTIBOOT|" \
    -e "s|RACH2_MODULE|$MODULE|" \
    -e "s|RACH2_CANDIDATE_ROOT|$CANDIDATE_ROOT|" \
    -e "s|RACH2_FALLBACK_ROOT|$FALLBACK_ROOT|" \
    -e "s|RACH2_BOOT_PART|$DISK_IDENTITY,1|" \
    -e "s|RACH2_BOOT_SERIAL|$(fat_uuid $FAT_SERIAL)|" \
    -e "s|RACH2_RECOVERY_SERIAL|$(fat_uuid $RECOVERY_SERIAL)|" \
    -e "s|RACH2_RECOVERY_TITLE|$(sedq "$RECOVERY_TITLE")|" \
    -e "s|RACH2_APPEND_TOKENS|$(sedq "$EXTRA_APPEND")|" \
    -e "s|RACH2_FALLBACK_NUMBER|$FALLBACK|" \
    -e "s|RACH2_CONSOLE_ID|$CONSOLE_ID|" \
    "$GRUB_CFG" > "$GRUB_CFG.new"
mv "$GRUB_CFG.new" "$GRUB_CFG"

# The menu on partition 2. Everything above lives on partition 1, and a machine
# whose boot partition is damaged cannot read any of it: no menu, no entry, no
# recovery. What reaches this file is the configuration built into the core
# image, `grub-embed.cfg` beside this script, which says why it is shaped so;
# `configfile` does not retarget the root, which is why this file sets its own.
cat > "$RECOVERY_CFG" <<'RCFG'
search --no-floppy --fs-uuid --set=root RACH2_RECOVERY_SERIAL
set timeout=3
set default=0

menuentry "Start the Rach2 recovery system (the boot partition does not read)" --id recovery {
    RACH2_MULTIBOOT /boot/recovery rach2.root=ram rach2.boot=RACH2_BOOT_PART rach2.slot=recovery RACH2_APPEND_TOKENS RACH2_DHCP_TOKENS
    RACH2_MODULE /boot/recovery.krffs
    if [ "$grub_platform" = pc ]; then set gfxpayload=auto; fi
    boot
}

RCFG

sed -e "s|RACH2_DHCP_TOKENS|$(sedq "$DHCP_APPEND")|" \
    -e "s|RACH2_MULTIBOOT|$MULTIBOOT|" \
    -e "s|RACH2_MODULE|$MODULE|" \
    -e "s|RACH2_BOOT_PART|$DISK_IDENTITY,1|" \
    -e "s|RACH2_RECOVERY_SERIAL|$(fat_uuid $RECOVERY_SERIAL)|" \
    -e "s|RACH2_APPEND_TOKENS|$(sedq "$EXTRA_APPEND")|" \
    "$RECOVERY_CFG" > "$RECOVERY_CFG.new"
mv "$RECOVERY_CFG.new" "$RECOVERY_CFG"

cp "$REPO/tools/image/grub-embed.cfg" "$EMBED_CFG"

# The lines whose absence is silent: a core that cannot reach partition 2 boots
# every ordinary machine and no damaged one, and one that reaches it first sends
# every healthy machine to recovery. cfgcheck requires the four lines in their
# order, and the three of the EFI image's configuration in theirs.
CFGCHECK="$REPO/build/tools/inspect/cfgcheck"
make -s -C "$REPO" build/tools/inspect/cfgcheck "ARCH=$RACH2_ARCH" || exit 1
"$CFGCHECK" grubembed "$EMBED_CFG"
"$CFGCHECK" grubefi "$REPO/tools/image/grub-efi-embed.cfg"

# No entry may name the address twice. The kernel refuses a command line that
# does, and refuses it by coming up with no address at all, so a build that
# composed the two token sets wrongly would produce a disk whose menu offers a
# machine nobody can reach. It stops here instead.
if ! awk '/^[[:space:]]*multiboot2? /{ n = gsub(/rach2\.ip=/, "&"); if (n > 1) exit 1 }' \
        "$GRUB_CFG" "$RECOVERY_CFG"; then
    echo "mkdisk_grub: a menu entry names rach2.ip more than once" >&2
    exit 1
fi

# Everything below runs on the host: mtools for the FAT volumes, the MBR or
# GUID writer for the partition table, the pinned GRUB images for the boot
# path. No container, no loop mount, no GRUB toolchain.
export MTOOLS_SKIP_CHECK=1
# UTC, so that the FAT timestamps from SOURCE_DATE_EPOCH do not depend on the
# host's time zone.
export TZ=UTC

dd if=/dev/zero of="$NEW" bs=1048576 count="$DISK_MB" 2>/dev/null
# The GUID table's entries are in sectors: the three partitions at the same
# megabytes as on an MBR disk, the third as entry 3 or, for a data partition,
# entry 6, and as entry 4 the BIOS boot partition from the first usable sector,
# 34, to the first megabyte. Its partition GUIDs come from
# mkgpt's seed, the same on every build.
MIB=2048
if [ "$TABLE" = gpt ]; then
    if [ -n "$ROOT_FILE" ]; then ROOT_ENTRY="@5=Rach2 data"; else ROOT_ENTRY="=Rach2 root"; fi
    "$MKGPT" --guid "$DISK_GUID" "$NEW" \
        "$((GAP_MB * MIB)):$((BOOT_MB * MIB)):fat=Rach2 boot" \
        "$(((GAP_MB + BOOT_MB) * MIB)):$((RECOVERY_MB * MIB)):data=Rach2 recovery" \
        "$((EXT2_START_MB * MIB)):$((EXT2_MB * MIB)):linux$ROOT_ENTRY" \
        "34:$((GAP_MB * MIB - 34)):bios@3=BIOS boot" > /dev/null
else
    "$MKMBR" --id "$MBR_ID" "$NEW" "${GAP_MB}:${BOOT_MB}:0c:boot" \
        "$((GAP_MB + BOOT_MB)):${RECOVERY_MB}:0c" \
        "${EXT2_START_MB}:${EXT2_MB}:83"
fi

KBYTES=$(wc -c < "$KERNEL" | tr -d ' ')
if [ "$KBYTES" -gt "$SLOT_BYTES" ]; then
    echo "mkdisk_grub: the kernel is $KBYTES bytes and the slot has $SLOT_BYTES" >&2
    exit 1
fi

dd if=/dev/zero of="$TMPD/candidate.pad" bs="$SLOT_BYTES" count=1 2>/dev/null
dd if="$KERNEL" of="$TMPD/candidate.pad" conv=notrunc 2>/dev/null
dd if=/dev/zero of="$TMPD/p1.img" bs=1048576 count="$BOOT_MB" 2>/dev/null
if [ "$TABLE" = gpt ]; then
    mformat -i "$TMPD/p1.img" -F -N $FAT_SERIAL -v $BOOT_LABEL -c 1 ::
elif [ -n "$CLUSTER" ]; then
    mformat -i "$TMPD/p1.img" -F -N $FAT_SERIAL -v $BOOT_LABEL -c "$CLUSTER" ::
else
    mformat -i "$TMPD/p1.img" -F -N $FAT_SERIAL -v $BOOT_LABEL ::
fi
mmd -i "$TMPD/p1.img" ::/boot
mmd -i "$TMPD/p1.img" ::/boot/grub
mcopy -i "$TMPD/p1.img" "$TMPD/candidate.pad" ::/boot/kernel
mcopy -i "$TMPD/p1.img" "$TMPD/candidate.pad" ::/boot/fallback
mcopy -i "$TMPD/p1.img" "$GRUB_CFG" ::/boot/grub/grub.cfg
# The rewritable menu, empty but full size. A '#' fill, not zeros, because
# GRUB reads the whole file and a comment is what an empty menu looks like
# to it; the first line says so to anyone who reads the disk.
dd if=/dev/zero bs=1 count="$MENU_BYTES" 2>/dev/null | tr '\0' '#' > "$TMPD/boot.cfg"
printf '# no menu staged; bootctl config replaces this file\n' \
    | dd of="$TMPD/boot.cfg" conv=notrunc 2>/dev/null
mcopy -i "$TMPD/p1.img" "$TMPD/boot.cfg" ::/boot/boot.cfg
# The 1024-byte GRUB environment block, byte for byte as grub-editenv writes
# it: a header, its variables and a '#' fill.
{
    printf '# GRUB Environment Block\n'
    printf '# WARNING: Do not edit this file by tools other than grub-editenv!!!\n'
    printf 'saved_entry=candidate\n'
    [ -z "$ROOT_FILE" ] || printf 'rach2_rootimage=%s,6:%s\n' "$DISK_IDENTITY" "$ROOT_FILE"
} > "$TMPD/genv.head"
GENVN=$(wc -c < "$TMPD/genv.head" | tr -d ' ')
{
    cat "$TMPD/genv.head"
    dd if=/dev/zero bs=1 count=$((1024 - GENVN)) 2>/dev/null | tr '\0' '#'
} > "$TMPD/genv"
mcopy -i "$TMPD/p1.img" "$TMPD/genv" ::/boot/grub/grubenv
if [ -n "$HELLO" ]; then
    mcopy -i "$TMPD/p1.img" "$HELLO" ::/hello.txt
fi
# GRUB's EFI image where UEFI firmware looks for a disk's boot program. Its
# prefix is /boot/grub on this partition, so it opens the menu the BIOS core
# opens. It is copied last, after the environment block, since it is not
# compressed and holds the block's signature among its strings: a search of
# the disk for the block, which the suites arm a boot by, finds the block
# first.
if [ "$TABLE" = gpt ]; then
    mmd -i "$TMPD/p1.img" ::/EFI
    mmd -i "$TMPD/p1.img" ::/EFI/BOOT
    mcopy -i "$TMPD/p1.img" "$TMPD/bootx64.efi" ::/EFI/BOOT/BOOTX64.EFI
fi

# Every staged chain, verified before the partition is committed: each of
# the five files must be whole (its cluster count matching its size) and
# the extents disjoint. fatchains prints cluster ranges, the BPB names the
# cluster size, and the awk below fails closed: a missing record, a wrong
# count, or a shared cluster stops the build.
CFGBYTES=$(wc -c < "$GRUB_CFG" | tr -d ' ')
"$FATCHAINS" "$TMPD/p1.img" ::/boot/kernel ::/boot/fallback ::/boot/grub/grub.cfg \
    ::/boot/grub/grubenv ::/boot/boot.cfg > "$TMPD/chains.txt" || exit 1
# shellcheck disable=SC2046 # od output is exactly three numeric fields
set -- $(od -An -j 11 -N 3 -t u1 "$TMPD/p1.img")
CLBYTES=$(( ($1 + $2 * 256) * $3 ))
[ "$CLBYTES" -gt 0 ] || {
    echo "mkdisk_grub: the formatted volume reports a zero cluster size" >&2
    exit 1
}
# The cluster count, from the BPB as a FAT driver computes it: the data
# sectors after the reserved ones and the two FATs, by the cluster's sectors.
# shellcheck disable=SC2046 # od output is exactly the numeric fields
set -- $(od -An -j 13 -N 4 -t u1 "$TMPD/p1.img") \
    $(od -An -j 32 -N 8 -t u4 "$TMPD/p1.img")
CLUSTERS=$(( ($5 - ($2 + $3 * 256) - $4 * $6) / $1 ))
if [ "$TABLE" = gpt ] && { [ "$CLUSTERS" -lt 65525 ] || [ "$CLUSTERS" -gt 131070 ]; }; then
    echo "mkdisk_grub: the EFI system partition has $CLUSTERS clusters; UEFI firmware reads" \
         "a FAT32 volume with 65525 or more and bootctl walks 131070 at most, so" \
         "RACH2_DISK_BOOT_MB is at most 64" >&2
    exit 1
fi
awk -v cbytes="$CLBYTES" -v kernel="$SLOT_BYTES" -v fallback="$SLOT_BYTES" \
    -v grubcfg="$CFGBYTES" -v grubenv=1024 -v bootcfg="$MENU_BYTES" '
function need(bytes) { return int((bytes + cbytes - 1) / cbytes) }
{
    file = $1
    sub(/.*\//, "", file)
    want = file == "kernel" ? kernel : file == "fallback" ? fallback : \
           file == "grub.cfg" ? grubcfg : file == "grubenv" ? grubenv : \
           file == "boot.cfg" ? bootcfg : -1
    if (want < 0) {
        print "mkdisk_grub: unexpected record for " file > "/dev/stderr"
        bad = 1; exit 1
    }
    if (file in seen) {
        print "mkdisk_grub: repeated record for " file > "/dev/stderr"
        bad = 1; exit 1
    }
    seen[file] = 1
    count = 0
    rest = $0
    while (match(rest, /<[0-9]+(-[0-9]+)?>/)) {
        run = substr(rest, RSTART + 1, RLENGTH - 2)
        rest = substr(rest, RSTART + RLENGTH)
        dash = index(run, "-")
        a = dash ? substr(run, 1, dash - 1) + 0 : run + 0
        b = dash ? substr(run, dash + 1) + 0 : run + 0
        count += b - a + 1
        for (c = a; c <= b; c++) {
            if (c in used) {
                print "mkdisk_grub: " file " and " used[c] " share clusters" \
                    > "/dev/stderr"
                bad = 1; exit 1
            }
            used[c] = file
        }
    }
    if (count == 0) {
        print "mkdisk_grub: " file " has no clusters" > "/dev/stderr"
        bad = 1; exit 1
    }
    if (count != need(want)) {
        print "mkdisk_grub: " file " spans " count " clusters and its " \
              want " bytes need " need(want) > "/dev/stderr"
        bad = 1; exit 1
    }
}
END {
    # exit in a rule still runs END, so the success line is printed only
    # when no rule flagged a failure first.
    if (bad) exit 1
    if (!("kernel" in seen && "fallback" in seen && "grub.cfg" in seen && \
          "grubenv" in seen && "boot.cfg" in seen)) {
        print "mkdisk_grub: a chain record is missing" > "/dev/stderr"
        exit 1
    }
    printf "mkdisk_grub: boot files verified at %d bytes per cluster\n", cbytes
}' "$TMPD/chains.txt"

dd if="$TMPD/p1.img" of="$NEW" bs=1048576 seek="$GAP_MB" conv=notrunc 2>/dev/null

"$GRUBEMBED" "$NEW" "$TMPD/bios-boot.img" "$TMPD/$CORE"


# Partition 2, when asked for: a FAT32 volume holding the recovery kernel
# and its RAM image, or the empty directories they will live in when this
# build was not given them.
if [ "$RECOVERY_MB" -gt 0 ]; then
    dd if=/dev/zero of="$TMPD/p3.img" bs=1048576 count="$RECOVERY_MB" 2>/dev/null
    if [ -n "$CLUSTER" ]; then
        mformat -i "$TMPD/p3.img" -F -N $RECOVERY_SERIAL -v $RECOVERY_LABEL -c "$CLUSTER" ::
    else
        mformat -i "$TMPD/p3.img" -F -N $RECOVERY_SERIAL -v $RECOVERY_LABEL ::
    fi
    mmd -i "$TMPD/p3.img" ::/boot
    mmd -i "$TMPD/p3.img" ::/boot/grub
    if [ -n "$RECOVERY_KERNEL" ]; then
        mcopy -i "$TMPD/p3.img" "$RECOVERY_KERNEL" ::/boot/recovery
    fi
    if [ -n "$RECOVERY_IMAGE" ]; then
        mcopy -i "$TMPD/p3.img" "$RECOVERY_IMAGE" ::/boot/recovery.krffs
    fi
    mcopy -i "$TMPD/p3.img" "$RECOVERY_CFG" ::/boot/grub/recovery.cfg
    if [ -n "$HELLO" ]; then
        mcopy -i "$TMPD/p3.img" "$HELLO" ::/hello.txt
    fi
    dd if="$TMPD/p3.img" of="$NEW" bs=1048576 \
        seek=$((GAP_MB + BOOT_MB)) conv=notrunc 2>/dev/null
fi
# The third partition: the root or the data volume, which must fit.
if [ "$EXT2_MB" -gt 0 ]; then
    EXT2_BYTES=$(wc -c < "$EXT2_IMAGE" | tr -d ' ')
    if [ "$EXT2_BYTES" -gt $((EXT2_MB * 1048576)) ]; then
        echo "mkdisk_grub: the ext2 image is $EXT2_BYTES bytes and its partition has $((EXT2_MB * 1048576))" >&2
        rm -f "$NEW"
        exit 1
    fi
    dd if="$EXT2_IMAGE" of="$NEW" bs=1048576 \
        seek="$EXT2_START_MB" conv=notrunc 2>/dev/null
fi
# The zone, written into the root on the disk by debugfs at the partition's
# offset: /etc/localtime a link to ../usr/share/zoneinfo/ZONE and
# /etc/timezone its name, owned by root, as Debian's tzdata makes them. A
# root with no zone database, such as the metal root, keeps UTC, and so does
# one whose database lacks this computer's zone, which is said; a zone
# RACH2_DISK_ZONE names must be written.
if [ -n "$ZONE" ]; then
    . "$REPO/tools/setup/e2fsprogs_path.sh"
    ROOT_FS="$NEW?offset=$((EXT2_START_MB * 1048576))"
    lack=""
    if ! command -v debugfs > /dev/null || ! command -v e2fsck > /dev/null; then
        lack="debugfs and e2fsck are not both installed"
    elif ! debugfs -R "stat /usr/share/zoneinfo" "$ROOT_FS" 2> /dev/null | grep -q 'Type: directory '; then
        lack="the root has no zone database"
        [ -n "$ZONE_NAMED" ] || ZONE=""
    elif ! debugfs -R "stat /usr/share/zoneinfo/$ZONE" "$ROOT_FS" 2> /dev/null |
        grep -Eq 'Type: (regular|symlink) '; then
        lack="the root has no time zone $ZONE in /usr/share/zoneinfo"
    fi
    if [ -n "$lack" ] && [ -n "$ZONE_NAMED" ]; then
        echo "mkdisk_grub: RACH2_DISK_ZONE is $ZONE, and $lack" >&2
        exit 1
    elif [ -n "$lack" ] && [ -n "$ZONE" ]; then
        echo "mkdisk_grub: $lack, so the root's clocks show UTC" >&2
    elif [ -n "$ZONE" ]; then
        printf '%s\n' "$ZONE" > "$TMPD/timezone"
        # debugfs goes on past a command that fails, such as the rm of a
        # file the root lacks; what was meant to be there is checked after.
        if ! debugfs -w -f - "$ROOT_FS" > "$TMPD/debugfs.log" 2>&1 <<EOF
rm /etc/localtime
symlink /etc/localtime ../usr/share/zoneinfo/$ZONE
rm /etc/timezone
write "$TMPD/timezone" /etc/timezone
set_inode_field /etc/timezone mode 0100644
set_inode_field /etc/timezone uid 0
set_inode_field /etc/timezone gid 0
EOF
        then
            echo "mkdisk_grub: debugfs could not open the root on $NEW" >&2
            exit 1
        fi
        if ! debugfs -R "stat /etc/localtime" "$ROOT_FS" 2> /dev/null |
            grep -qF "Fast link dest: \"../usr/share/zoneinfo/$ZONE\"" ||
            [ "$(debugfs -R "cat /etc/timezone" "$ROOT_FS" 2> /dev/null)" != "$ZONE" ]; then
            echo "mkdisk_grub: the time zone $ZONE did not reach the root: $(tail -n 3 "$TMPD/debugfs.log" | tr '\n' ' ')" >&2
            exit 1
        fi
        if ! e2fsck -fn "$ROOT_FS" > "$TMPD/e2fsck.log" 2>&1; then
            echo "mkdisk_grub: the root does not check clean after its time zone was written: \
$(tail -n 3 "$TMPD/e2fsck.log" | tr '\n' ' ')" >&2
            exit 1
        fi
        echo "mkdisk_grub: the root's clocks show the time of $ZONE"
    fi
fi
rm -rf "$TMPD"
mv "$NEW" "$OUT"

echo "mkdisk_grub: wrote $OUT"
echo "mkdisk_grub: boot it with rach2/run_from_disk.sh"
