#!/bin/sh
#
# guest.sh KERNEL PROGRAM LOG: boot KERNEL in QEMU under KVM with the static
# PROGRAM as /sbin/init on a fresh ext2 disk and a second, empty one beside it,
# /dev/disk1, until it powers off, with the console in LOG. CPUS, MEMORY and
# LIMIT, in seconds, QARCH (x86_64 or i386) and APPEND, more of the kernel's
# command line, come from the environment. The disks are in TMPDIR, /tmp when it
# is not set, and go with the guest. With CHECK set e2fsck reads the second one
# at the end.
#
set -eu

d=$(mktemp -d "${TMPDIR:-/tmp}/guest.XXXXXX")
trap 'rm -rf "$d"' EXIT
mkdir -p "$d/root/sbin" "$d/root/dev" "$d/root/proc" "$d/root/sys" "$d/root/mnt"
cp "$2" "$d/root/sbin/init"
mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -d "$d/root" "$d/part" 64M
mke2fs -q -t ext2 -b 4096 -N 120000 -E root_owner=0:0 "$d/second" 512M
truncate -s 68M "$d/disk"
printf '2048,131072,L\n' | sfdisk -q "$d/disk"
dd if="$d/part" of="$d/disk" bs=1M seek=1 conv=notrunc status=none
timeout "${LIMIT:-90}" "qemu-system-${QARCH:-x86_64}" -nodefaults -display none \
    -accel kvm -cpu host -smp "${CPUS:-4}" -m "${MEMORY:-16G}" -no-reboot -kernel "$1" \
    -serial "file:$3" -drive file="$d/disk",format=raw,if=virtio,cache=unsafe \
    -drive file="$d/second",format=raw,if=virtio,cache=unsafe \
    -append "console=ttyS0 rach2.root=ext2 ${APPEND:-}" < /dev/null ||
    echo "guest: qemu: ended with $?" >&2
if [ -n "${CHECK:-}" ]; then
    e2fsck -fn "$d/second" 2>&1 | tail -4
fi
