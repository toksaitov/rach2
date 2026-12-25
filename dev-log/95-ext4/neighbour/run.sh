#!/bin/bash
# run.sh swap KERNEL TYPE BLOCK | cut KERNEL WAY BLOCK: one forced case of
# neighbour.md on a fresh volume, under KVM, in seconds. PROGRAM names the
# static build of swapedge.c or grow.c, KRFFS the directory of mkfs.krffs and
# stageimage.krffs. Scratch goes under TMPDIR and is removed.
set -eu
what=$1 kernel=$2 how=$3 block=$4
d=$(mktemp -d "${TMPDIR:?}/neighbour.XXXXXX")
trap 'rm -rf "$d"' EXIT
printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\ndir 1777 /tmp\ndir 0755 /etc\n' \
    "$(realpath "$PROGRAM")" > "$d/manifest"
truncate -s 4M "$d/root"
"$KRFFS/mkfs.krffs" "$d/root" > /dev/null
"$KRFFS/stageimage.krffs" "$d/manifest" "$d/root" > /dev/null
type=ext2 line="cut=$how" size=64M inodes=4096
if [ "$what" = swap ]; then
    type=$how line="edge.type=$how" size=16M inodes=64
fi
truncate -s "$size" "$d/disk"
mke2fs -q -F -t "$type" -b "$block" -N "$inodes" -m 0 "$d/disk"
end=0
timeout 60 qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 2 -m 256 -kernel "$kernel" \
    -append "panic=1 $line" -initrd "$d/root" -drive "file=$d/disk,format=raw,if=virtio" \
    -device isa-debug-exit,iobase=0xf4 -serial "file:$d/log" -display none -no-reboot \
    < /dev/null || end=$?
echo "== $what $how, blocks of $block: qemu $end"
tr -d '\r' < "$d/log" | grep -aE '^edge|EDGE|GROW|cut:|SwapTotal|panic: [^t]' || true
cp "$d/disk" "$d/two"
end=0
e2fsck -p "$d/disk" 2>&1 | sed "s,$d/,,g" || true
e2fsck -fy "$d/two" > /dev/null 2>&1 || end=$?
echo "e2fsck -fy: $end; names: $(debugfs -R 'ls -p /d' "$d/two" 2> /dev/null | grep -c a-name)"
