#!/bin/sh
# kguest.sh KERNEL PROGRAM LOG: one guest of four processors with PROGRAM as
# process 1, its disk under TMPDIR; LOG gets the serial port's text.
set -eu
d=$(mktemp -d "${TMPDIR:-/tmp}/kbdtry.XXXXXX"); trap 'rm -rf "$d"' EXIT
mkdir -p "$d/root/sbin" "$d/root/dev" "$d/root/proc" "$d/root/sys" "$d/root/mnt"
cp "$2" "$d/root/sbin/init"
mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -d "$d/root" "$d/part" 64M
truncate -s 68M "$d/disk"
printf '2048,131072,L\n' | sfdisk -q "$d/disk"
dd if="$d/part" of="$d/disk" bs=1M seek=1 conv=notrunc status=none
timeout "${LIMIT:-90}" qemu-system-x86_64 -nodefaults -display none -accel kvm -cpu host -smp 4 -m 2G \
    -no-reboot -kernel "$1" -serial "file:$3" -drive file="$d/disk",format=raw,if=virtio,cache=unsafe \
    -append "console=ttyS0 rach2.root=ext2" < /dev/null || echo "guest: qemu ended with $?"
