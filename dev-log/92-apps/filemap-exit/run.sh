#!/bin/sh
# run.sh ARCH KERNEL OUT: boot KERNEL of ARCH (i686 or x86_64) under KVM,
# four processors and 2 GiB, on a 4 MiB KRFFS root whose /sbin/init is
# mapsinit, with an ext2 disk of 64 MiB; the console goes to OUT. The root,
# the disk and mapsinit are made in OUT's directory and removed after.
# The KRFFS tools and the ported musl come from the tree TREE names, this
# script's own unless given, which must have built them.
set -eu
A=$1 K=$2 O=$3
T=${TREE:-$(cd "$(dirname "$0")/../../.." && pwd)}
W=$(cd "$(dirname "$O")" && pwd)
trap 'rm -rf "$W/mapsinit" "$W/root.img" "$W/disk.img" "$W/manifest"' EXIT
RACH2_ARCH=$A "$T/vendor/musl/muslgcc" -std=c99 -O2 -static \
    -o "$W/mapsinit" "$(dirname "$0")/mapsinit.c"
dd if=/dev/zero of="$W/root.img" bs=1048576 count=4 2> /dev/null
"$T/build/krffs/mkfs.krffs" "$W/root.img" > /dev/null
printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\n' "$W/mapsinit" > "$W/manifest"
"$T/build/krffs/stageimage.krffs" "$W/manifest" "$W/root.img" > /dev/null
truncate -s 64M "$W/disk.img"
mke2fs -q -t ext2 -F "$W/disk.img"
q=qemu-system-x86_64
[ "$A" = x86_64 ] || q=qemu-system-i386
timeout 600 $q -enable-kvm -cpu host -smp 4 -m 2048 \
    -kernel "$K" -initrd "$W/root.img" -append "console=ttyS0" \
    -drive file="$W/disk.img",format=raw,if=virtio,cache=unsafe \
    -serial file:"$O" -display none -no-reboot -net none -monitor none
