#!/bin/sh
# guest.sh KERNEL PROGRAM LOG [WORD...]: PROGRAM as process 1 of a guest on
# KERNEL, with WORDs on the command line; the disk is removed at the end.
set -e
kernel=$1 program=$2 log=$3
shift 3
d=$(mktemp -d "${TMPDIR:-/tmp}/unix.XXXXXX")
trap 'rm -rf "$d"' EXIT
mkdir -p "$d/root/sbin" "$d/root/dev" "$d/root/proc" "$d/root/sys" "$d/root/tmp" "$d/root/mnt"
chmod 1777 "$d/root/tmp"
cp "$program" "$d/root/sbin/init"; if [ -f img ]; then cp img "$d/root/img"; fi
mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -d "$d/root" "$d/part" 48M
truncate -s 52M "$d/disk"
echo "2048,98304,L" | sfdisk -q "$d/disk" >/dev/null
dd if="$d/part" of="$d/disk" bs=1M seek=1 conv=notrunc status=none
rm "$d/part"
if [ -n "$QUIET" ]; then ser=; else ser="-serial file:$log"; fi
timeout "${LIMIT:-120}" qemu-system-x86_64 -nodefaults -display none -accel kvm -cpu host \
    -smp "${CPUS:-4}" -m "${MEM:-512M}" -no-reboot -kernel "$kernel" \
    -append "console=ttyS0 rach2.root=ext2 $*" \
    -drive "file=$d/disk,format=raw,if=virtio,cache=unsafe" $ser </dev/null || echo "guest: qemu ended with $?"

if [ -n "$QUIET" ]; then dd if="$d/disk" of="$d/part" bs=1M skip=1 status=none; debugfs -R "cat /out" "$d/part" > "$log" 2>/dev/null; fi
