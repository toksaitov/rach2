#!/usr/bin/env sh

#
# mkiso.sh: build a bootable ISO for one RAM-disk image, for real hardware.
#
# Stages the kernel and the image as GRUB's kernel and module and assembles
# build/images/<image>.iso with xorriso and the pinned GRUB El Torito, hybrid
# and EFI images under vendor/grub/, so no GRUB toolchain and no Docker is
# needed. The hybrid MBR keeps the ISO bootable when written to a USB
# device. Each image gets its own ISO and its own staging directory, so
# `make isos` can build them all in parallel without a race.
#
# The ISO boots by UEFI as well. Its EFI boot image, a FAT volume holding
# GRUB's EFI image as \EFI\BOOT\BOOTX64.EFI, is appended after the ISO's file
# system as an MBR partition of type 0xEF, which firmware boots a USB device
# from, and is named again by a second El Torito entry, for the EFI platform,
# which firmware boots a CD from. On a CD the image's prefix is the CD's own
# /boot/grub; on a USB device it is the EFI boot image's, whose menu finds
# the ISO's file system by its UUID, the volume's modification time, which
# this build sets, and opens the ISO's menu there.
#
# Usage: ./mkiso.sh IMAGE
#
# IMAGE is test, os-simple, os-real, rach2-metal, rach2-term,
# rach2-tailscale, rach2-recovery or rach2-recovery-with-key.
#
# Requires xorriso. Build the kernel and the image first (make). The kernel,
# the image and the ISO are those of the architecture in RACH2_ARCH
# (mk/arch.sh), i686 when it is unset: under build/x86_64/ for x86-64.
#

set -e

IMAGE="$1"
# Allowlist the image name before it reaches the destructive rm -rf below.
case "$IMAGE" in
    test|os-simple|os-real|rach2-metal|rach2-term|rach2-tailscale|rach2-recovery|rach2-recovery-with-key) ;;
    *)
        echo "usage: mkiso.sh <test|os-simple|os-real|rach2-metal|rach2-term|rach2-tailscale|rach2-recovery[-with-key]>" >&2
        exit 2
        ;;
esac

# `rach2-recovery-with-key` is the recovery system with an authorized key staged
# in it, which is what makes it start an SSH server. It is built under a name of
# its own so that the name of a stick made from it says it has a key;
# everything below treats the two the same.
case "$IMAGE" in
    rach2-recovery*) RECOVERY=yes ;;
    *)               RECOVERY=no ;;
esac

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/../.." && pwd)"
. "$REPO/mk/arch.sh"

# The metal profile, the term stick's, which is the metal system with `term`
# and Doom, and the Tailscale stick's have the kernel that cannot write a
# disk, and no other profile does. This is the stick that goes into a laptop
# whose SSD has somebody's Windows, so the kernel's disk policy is checked
# here: the ordinary kernel staged under the metal name would make a stick
# that can write that SSD.
case "$IMAGE" in
    rach2-metal|rach2-term|rach2-tailscale) METAL=yes ;;
    *)                                      METAL=no ;;
esac
if [ "$METAL" = yes ]; then
    KERNEL="$ARCH_BUILD/rach2-metal/kernel"
    POLICY=read-only
elif [ "$RECOVERY" = yes ]; then
    # The recovery kernel and its RAM image on a stick: a machine boots it
    # without its disk and reaches reflash. The disk policy is read-write,
    # since writing the disk is what recovery is for.
    KERNEL="$ARCH_BUILD/rach2-recovery/kernel"
    POLICY=read-write
else
    KERNEL="$ARCH_BUILD/rach2/kernel"
    POLICY=read-write
fi
KRFFS="$ARCH_BUILD/images/$IMAGE.krffs"
ISO_OUT="$ARCH_BUILD/images/$IMAGE.iso"
ISODIR="$ARCH_BUILD/iso/$IMAGE"

if [ ! -f "$KERNEL" ]; then
    if [ "$METAL" = yes ]; then
        echo "mkiso: metal kernel not built ($KERNEL); run 'make rach2-metal' first" >&2
    else
        echo "mkiso: kernel not built ($KERNEL); run 'make' first" >&2
    fi
    exit 1
fi
if ! sh "$REPO/tools/inspect/check_diskpolicy.sh" "$KERNEL" "$POLICY"; then
    echo "mkiso: refusing to build $IMAGE.iso around a kernel with the wrong disk policy" >&2
    exit 1
fi
if [ ! -f "$KRFFS" ]; then
    echo "mkiso: image not built ($KRFFS); run 'make $IMAGE-image' first" >&2
    exit 1
fi

rm -rf "$ISODIR"
mkdir -p "$ISODIR/boot/grub"
trap 'rm -rf "$ISODIR" "$ISODIR.hybrid.img" "$ISODIR.efi.img" "$ISODIR.efi.cfg" "$ISODIR.bootx64.efi" "$ISODIR.log" "$ISO_OUT.new"' EXIT
# cat (not cp) so the modules are dense: some GRUB builds crash on sparse files.
cat "$KERNEL" > "$ISODIR/boot/kernel"
cat "$KRFFS" > "$ISODIR/boot/$IMAGE.krffs"

# The metal profile's menu. It is longer than the others' because this is the
# stick that goes into a laptop with no serial port, where each choice a
# person may need is a menu entry, so that nobody has to type a command line
# at a machine whose output cannot be read.
#
# The default entry's address is built in, since a machine whose network is
# the broken part should be on a known address, and typing one at a GRUB
# prompt on a laptop keyboard at every boot is error-prone. The defaults are
# those of the network the machine is on; set them at build time for any
# other:
#
# RACH2_METAL_IP=10.0.0.50/24 RACH2_METAL_GATEWAY=10.0.0.1 make rach2-metal-iso
#
# The entry after it takes an address from whatever DHCP server the network has,
# which is what a stick carried between two buildings needs: `rach2.ip=none`
# leaves IPv4 unconfigured at boot, and init then runs `ifup -a`, which reads
# `/etc/network/interfaces` and runs the client. It is not the default, because
# the default entry is the one for the network this stick was built for. The
# last entry boots with no network configuration at all.
METAL_IP="${RACH2_METAL_IP:-192.168.0.105/24}"
METAL_GATEWAY="${RACH2_METAL_GATEWAY:-192.168.0.1}"
METAL_NET="rach2.ip=$METAL_IP rach2.gateway=$METAL_GATEWAY rach2.netconsole"

if [ "$IMAGE" = rach2-metal ]; then
    # The disk diagnostic is its own entry and not part of the default, because
    # it probes the SATA controller and resets its link, a path tested less on
    # this board than the rest. A boot that stops there is undone by choosing
    # another entry.
    METAL_ENTRIES="menuentry \"Start Rach2, and probe the disk controller\" {
    \$rach2_load /boot/kernel $METAL_NET rach2.disk=ahci rach2.diskdiag
    \$rach2_module /boot/rach2-metal.krffs
    boot
}

menuentry \"Start Rach2, and hold the diagnostics on screen\" {
    \$rach2_load /boot/kernel $METAL_NET rach2.diag
    \$rach2_module /boot/rach2-metal.krffs
    boot
}

menuentry \"Start Rach2, and ask the network for an address\" {
    \$rach2_load /boot/kernel rach2.ip=none rach2.netconsole
    \$rach2_module /boot/rach2-metal.krffs
    boot
}

menuentry \"Start Rach2 with no network\" {
    \$rach2_load /boot/kernel
    \$rach2_module /boot/rach2-metal.krffs
    boot
}
"
    METAL_DEFAULT_ARGS="$METAL_NET"
elif [ "$IMAGE" = rach2-term ]; then
    # The term stick starts `term` as the console session (init(8)); its other
    # entries take an address from DHCP, and give the kernel console's login
    # in place of `term`, which is how a `term` that fails is told from the
    # rest of the boot.
    METAL_ENTRIES="menuentry \"Start Rach2 in term, and ask the network for an address\" {
    \$rach2_load /boot/kernel rach2.ip=none rach2.netconsole rach2.console=term
    \$rach2_module /boot/rach2-term.krffs
    boot
}

menuentry \"Start Rach2 on the kernel console\" {
    \$rach2_load /boot/kernel $METAL_NET
    \$rach2_module /boot/rach2-term.krffs
    boot
}
"
    METAL_DEFAULT_ARGS="$METAL_NET rach2.console=term"
elif [ "$IMAGE" = rach2-tailscale ]; then
    # init brings the network up by DHCP, and the node starts with it
    # (tailscaled(8)), whatever network the stick is on.
    METAL_ENTRIES=""
    METAL_DEFAULT_ARGS='rach2.ip=none'
elif [ "$RECOVERY" = yes ]; then
    # The stick takes an address from DHCP and answers SSH on it, which is
    # how reflash is reached from a host beside the machine; the disk it
    # repairs is behind an AHCI controller on the machine this is for. There
    # is one entry: a repair is a program a person runs from the shell it
    # gives them, not a thing to choose from a boot menu.
    METAL_ENTRIES=""
    METAL_DEFAULT_ARGS='rach2.ip=none rach2.disk=ahci'
else
    METAL_ENTRIES=''
    METAL_DEFAULT_ARGS=''
fi

# The first entry is what a person is here to do, said in those words: the
# recovery stick is how a machine is installed and repaired, and the others
# are that system started for their own reasons.
if [ "$RECOVERY" = yes ]; then
    FIRST_TITLE="Install Rach2"
else
    FIRST_TITLE="Start Rach2 ($IMAGE)"
fi

# The BIOS reads this menu through the El Torito image, whose GRUB has only
# the Multiboot loader, and UEFI firmware through the EFI image, which has
# multiboot2 as well; under UEFI the kernel takes multiboot2, which gives it
# the firmware's framebuffer and memory map.
cat > "$ISODIR/boot/grub/grub.cfg" <<CFG
set timeout=3
set default=0
if [ "\$grub_platform" = efi ]; then
    set rach2_load=multiboot2
    set rach2_module=module2
else
    set rach2_load=multiboot
    set rach2_module=module
fi
export rach2_load rach2_module

menuentry "$FIRST_TITLE" {
    \$rach2_load /boot/kernel $METAL_DEFAULT_ARGS
    \$rach2_module /boot/$IMAGE.krffs
    boot
}

$METAL_ENTRIES
CFG

command -v xorriso >/dev/null 2>&1 || {
    echo "mkiso: xorriso is required (brew install xorriso, or apt install xorriso)" >&2
    exit 1
}

# The pinned El Torito and hybrid images: copied into this build's private
# staging first, then the copies verified, so the bytes checked are the
# bytes consumed and a regeneration racing this build cannot slip a file
# between the check and the read.
cp "$REPO/vendor/grub/eltorito.img" "$ISODIR/boot/grub/eltorito.img"
cp "$REPO/vendor/grub/boot-hybrid.img" "$ISODIR.hybrid.img"
cp "$REPO/vendor/grub/bootx64.efi" "$ISODIR.bootx64.efi"
sh "$REPO/vendor/grub/verify_grub.sh" \
    "eltorito.img=$ISODIR/boot/grub/eltorito.img" \
    "boot-hybrid.img=$ISODIR.hybrid.img" \
    "bootx64.efi=$ISODIR.bootx64.efi"

# The EFI boot image: a 1440 KiB FAT volume, the size and geometry El Torito
# images have, with GRUB's EFI image and the menu it opens on a USB device.
# The ISO's UUID is its modification time, given to xorriso below in its own
# form and here in GRUB's.
for t in mformat mmd mcopy; do
    command -v "$t" >/dev/null 2>&1 || {
        echo "mkiso: mtools is required (brew install mtools, or apt install mtools)" >&2
        exit 1
    }
done
ISO_DATE=$(date -u +%Y%m%d%H%M%S)00
ISO_UUID=$(printf '%s' "$ISO_DATE" |
    sed 's/^\(....\)\(..\)\(..\)\(..\)\(..\)\(..\)\(..\)$/\1-\2-\3-\4-\5-\6-\7/')
cat > "$ISODIR.efi.cfg" <<EFICFG
search --no-floppy --fs-uuid --set=root $ISO_UUID
configfile (\$root)/boot/grub/grub.cfg
EFICFG
export MTOOLS_SKIP_CHECK=1
dd if=/dev/zero of="$ISODIR.efi.img" bs=1024 count=1440 2>/dev/null
mformat -i "$ISODIR.efi.img" -f 1440 -N 1acef0e1 ::
mmd -i "$ISODIR.efi.img" ::/EFI ::/EFI/BOOT ::/boot ::/boot/grub
mcopy -i "$ISODIR.efi.img" "$ISODIR.bootx64.efi" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$ISODIR.efi.img" "$ISODIR.efi.cfg" ::/boot/grub/grub.cfg

# xorriso assembles an ISO9660 tree with the El Torito boot image, its
# boot-info table patched in, and GRUB's hybrid MBR so the same ISO boots from
# a USB device; and the EFI boot image appended as the MBR's second partition,
# of type 0xEF, which the second El Torito entry names by its sectors. The
# output goes to a .new sibling renamed only on success, and the exit status
# is xorriso's own, not a log filter's, so a failure can neither pass nor
# leave a half-written ISO where the old one was.
if xorriso -as mkisofs -graft-points -R -J \
        --modification-date="$ISO_DATE" \
        -b boot/grub/eltorito.img -no-emul-boot -boot-load-size 4 \
        -boot-info-table --grub2-boot-info \
        --grub2-mbr "$ISODIR.hybrid.img" \
        -append_partition 2 0xef "$ISODIR.efi.img" \
        -eltorito-alt-boot -e --interval:appended_partition_2:all:: -no-emul-boot \
        -o "$ISO_OUT.new" "$ISODIR" > "$ISODIR.log" 2>&1; then
    grep -v '^xorriso : UPDATE' "$ISODIR.log" >&2 || true
else
    cat "$ISODIR.log" >&2
    echo "mkiso: the ISO build failed (see the diagnostics above)" >&2
    exit 1
fi
mv "$ISO_OUT.new" "$ISO_OUT"

echo "mkiso: wrote $ISO_OUT"
echo "mkiso: boot it with rach2/run_from_iso.sh $IMAGE, or burn it to a USB stick"
