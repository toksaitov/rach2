#!/bin/sh
#
# guest.sh KERNEL PROGRAM LOG: boot KERNEL in QEMU under KVM with the static
# PROGRAM as /sbin/init on a fresh ext2 disk, until it powers off, with the
# console in LOG. CPUS, QARCH (x86_64 or i386) and LIMIT, in seconds, come from
# the environment. Run it at the top of the tree.
#
set -eu

mkdir -p build/tmp
d=$(mktemp -d "$PWD/build/tmp/guest.XXXXXX")
trap 'rm -rf "$d"' EXIT
mkdir -p "$d/root/sbin" "$d/root/dev" "$d/root/proc" "$d/root/sys" "$d/root/tmp" "$d/root/etc"
cp "$2" "$d/root/sbin/init"
mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -d "$d/root" "$d/part" 256M
truncate -s 260M "$d/disk"
printf '2048,524288,L\n' | sfdisk -q "$d/disk"
dd if="$d/part" of="$d/disk" bs=1M seek=1 conv=notrunc status=none
timeout "${LIMIT:-90}" "qemu-system-${QARCH:-x86_64}" -nodefaults -display none \
    -accel kvm -cpu host -smp "${CPUS:-2}" -m 1G -no-reboot -kernel "$1" \
    -serial "file:$3" -drive file="$d/disk",format=raw,if=virtio,cache=unsafe \
    -append "console=ttyS0 rach2.root=ext2" < /dev/null ||
    echo "guest: qemu: ended with $?" >&2
