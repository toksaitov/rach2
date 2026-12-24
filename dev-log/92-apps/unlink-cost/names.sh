#!/bin/sh
#
# names.sh: run namesmusl on ext2 in a guest whose memory is full, and check the
# volume it leaves with e2fsck.
#
# Usage: names.sh KERNEL OUT SECONDS NAMESMUSL.C
#
# KERNEL is a Rach2 kernel, x86-64 or, with ARCH=i686, i686; NAMESMUSL.C is
# tests/musl/namesmusl.c of task/6859. The guest has 4 processors, 192 MiB, an
# empty ext2 of 2 GiB and 1 GiB of swap. OUT gets the console's text and what
# e2fsck says. TREE is as run.sh's. What the script makes goes beside OUT and
# is removed at its end.
set -eu
kernel=${1:?usage: names.sh KERNEL OUT SECONDS NAMESMUSL.C} out=$2 seconds=$3 source=$4
here=$(cd "$(dirname "$0")" && pwd)
tree=${TREE:-$(cd "$here/../../.." && pwd)}
arch=${ARCH:-x86_64}
work=$(mktemp -d "$(cd "$(dirname "$out")" && pwd)/names.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

RACH2_ARCH=$arch "$tree/vendor/musl/muslgcc" -std=gnu99 -O2 -static -o "$work/init" "$here/names-init.c"
RACH2_ARCH=$arch "$tree/vendor/musl/muslgcc" -std=gnu99 -O2 -static -o "$work/namesmusl" "$source" -lpthread
truncate -s 2G "$work/disk"
mke2fs -q -F -t ext2 -b 4096 "$work/disk"
truncate -s 1G "$work/swap"
mkswap "$work/swap" > /dev/null 2>&1
truncate -s 4M "$work/image"
"$tree/build/krffs/mkfs.krffs" "$work/image" > /dev/null
printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\nfile 0755 /sbin/namesmusl %s\n' \
    "$work/init" "$work/namesmusl" > "$work/manifest"
"$tree/build/krffs/stageimage.krffs" "$work/manifest" "$work/image" > /dev/null
qemu=qemu-system-x86_64
[ "$arch" = x86_64 ] || qemu=qemu-system-i386
timeout $((seconds * 2 + 120)) $qemu -accel kvm -cpu host -smp 4 -m 192 -kernel "$kernel" \
    -initrd "$work/image" -append "console=ttyS0 names.seconds=$seconds" \
    -drive "file=$work/disk,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$work/swap,format=raw,if=virtio,cache=unsafe" \
    -serial "file:$out" -display none -no-reboot -net none -monitor none
e2fsck -fn "$work/disk" >> "$out" 2>&1 && echo "names.sh: e2fsck: clean" >> "$out" || echo "names.sh: e2fsck: FAULTS" >> "$out"
grep -a 'NAMESMUSL\|names-init\|names.sh' "$out"
