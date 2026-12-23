#!/bin/sh
# guest.sh ARCH KERNEL PROGRAM OUT [WORD...]: boot KERNEL of ARCH (i686 or
# x86_64) under KVM, four processors and 2 GiB, with PROGRAM.c of this
# directory as init on a fresh ext2 disk; the console goes to OUT and WORD to
# the kernel's command line. PROGRAM powers the guest off. TREE names the tree
# whose ported musl it is linked with, this script's own unless given.
set -eu
A=$1 K=$2 P=$3 O=$4
shift 4
D=$(cd "$(dirname "$0")" && pwd)
T=${TREE:-$(cd "$D/../../.." && pwd)}
W=$(mktemp -d "$(cd "$(dirname "$O")" && pwd)/guest.XXXXXX")
trap 'rm -rf "$W"' EXIT
trap 'exit 1' HUP INT TERM
mkdir -p "$W/root/sbin"
RACH2_ARCH=$A "$T/vendor/musl/muslgcc" -std=gnu99 -O2 -static -o "$W/root/sbin/init" "$D/$P.c"
truncate -s 65M "$W/disk"
printf 'label: dos\nstart=2048, type=83\n' | sfdisk -q "$W/disk"
mke2fs -q -F -t ext2 -b 4096 -d "$W/root" -E offset=1048576 "$W/disk" 16384
q=qemu-system-x86_64
[ "$A" = x86_64 ] || q=qemu-system-i386
timeout "${LIMIT:-900}" $q -enable-kvm -cpu host -smp 4 -m 2048 -kernel "$K" \
    -append "console=ttyS0 rach2.root=ext2 $*" \
    -drive file="$W/disk",format=raw,if=virtio,cache=unsafe \
    -serial file:"$O" -display none -no-reboot -net none -monitor none
