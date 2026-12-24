#!/bin/sh
#
# run.sh: boot treecost once under KVM as the root's init, keep its output, and
# check the volume it leaves with e2fsck.
#
# Usage: run.sh rach2|linux KERNEL OUT [WORD...]
#
# KERNEL is a Rach2 kernel, x86-64 or, with ARCH=i686, i686; for `linux` it is
# the directory of a NixOS kernel, whose modules MODULES names. OUT gets the
# console's text. Each WORD goes on the kernel's line (treecost.c). The guest
# has 4 processors, or SMP, and 4 GiB of memory given at its start, and a new
# ext2 disk of 2 GiB with the features of an installed system's, whose flushes
# cost nothing. DISK=ahci puts it on a SATA controller in place of virtio.
# SLOW, a shared object like rename-wait/flushcost.c, is loaded into QEMU. TREE
# is the tree with the KRFFS tools and the ported musl, this script's unless
# given; PROGRAM=namecheck boots namecheck.c in place of treecost.c, and may be a
# path from this directory. A guest that has not ended after LIMIT seconds is
# read before it is ended, into OUT.hung (guest.py). QUIET=0 leaves the serial
# port out, to which our kernel writes each record of its log, and takes the
# results from the disk, where a program that knows the word ps.file=1 writes
# them. What the script makes goes beside OUT and is removed at its end.
set -eu
kind=${1:?usage: run.sh rach2|linux KERNEL OUT [WORD...]} kernel=$2 out=$3
shift 3
here=$(cd "$(dirname "$0")" && pwd)
tree=${TREE:-$(cd "$here/../../.." && pwd)}
arch=${ARCH:-x86_64}
work=$(mktemp -d "$(cd "$(dirname "$out")" && pwd)/treecost.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

RACH2_ARCH=$arch "$tree/vendor/musl/muslgcc" -std=gnu99 -O2 -static -o "$work/init" "$here/${PROGRAM:-treecost}.c"
truncate -s 2G "$work/disk"
mke2fs -q -F -t ext2 -b 4096 -I 256 \
    -O 'sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal,^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize' \
    "$work/disk"
if [ "$kind" = linux ]; then
    mkdir -p "$work/root/mods"
    cp "$work/init" "$work/root/init"
    for m in virtio/virtio_ring virtio/virtio virtio/virtio_pci_modern_dev virtio/virtio_pci_legacy_dev \
        virtio/virtio_pci block/virtio_blk scsi/scsi_common scsi/scsi_mod ata/libata ata/libahci ata/ahci \
        scsi/sd_mod ../fs/mbcache ../fs/jbd2/jbd2 ../lib/crc/crc16 ../fs/ext4/ext4; do
        file=$(echo "$MODULES"/lib/modules/*/kernel/drivers/"$m".ko.xz)
        [ -f "$file" ] || continue
        xz -dc "$file" > "$work/root/mods/$(basename "$m").ko"
        echo "$(basename "$m").ko" >> "$work/root/mods/list"
    done
    (cd "$work/root" && find . | cpio -o -H newc --quiet) > "$work/image"
    kernel=$kernel/bzImage
    line="${QUIET:+ps.file=1 }console=${QUIET:+tty}${QUIET:-ttyS0,115200n8} quiet panic=-1 $*"
else
    truncate -s 4M "$work/image"
    "$tree/build/krffs/mkfs.krffs" "$work/image" > /dev/null
    printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\ndir 0755 /mnt\n' "$work/init" > "$work/manifest"
    "$tree/build/krffs/stageimage.krffs" "$work/manifest" "$work/image" > /dev/null
    line="${QUIET:+ps.file=1 }${QUIET:-console=ttyS0} $*"
fi
disk="-drive file=$work/disk,format=raw,if=virtio,cache=unsafe,aio=io_uring"
[ "${DISK:-virtio}" != ahci ] || disk="-device ahci,id=sata -drive file=$work/disk,format=raw,if=none,id=d,cache=unsafe,aio=threads -device ide-hd,drive=d,bus=sata.0"
port=
[ -z "${QUIET:-}" ] || port=none
qemu=qemu-system-x86_64
[ "$arch" = x86_64 ] || qemu=qemu-system-i386
memory=4096
[ "$arch" = x86_64 ] || memory=2048
# shellcheck disable=SC2086
LD_PRELOAD=${SLOW:-} python3 "$here/guest.py" "${LIMIT:-300}" "$out.hung" $qemu -accel kvm \
    -cpu host,invtsc=on -smp "${SMP:-4}" -m $memory -mem-prealloc -kernel "$kernel" \
    -initrd "$work/image" -append "$line" $disk -serial "${port:-file:$out}" -display none \
    -no-reboot -net none
[ -z "${QUIET:-}" ] || debugfs -R "cat /results" "$work/disk" > "$out" 2> /dev/null
e2fsck -fn "$work/disk" > "$work/check" 2>&1 || { cat "$work/check" >> "$out"; echo "run.sh: e2fsck: faults" >&2; exit 1; }
tail -n 1 "$work/check"
