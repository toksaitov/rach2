#!/bin/sh
# answers.sh KERNEL OUT PROGRAM: what PROGRAM, answers.c built with
# ../timers-graphics/build.sh, writes on KERNEL, in OUT. The disk is in TMPDIR
# and goes at the end. Two kernels answer alike when their files are the same.
krffs=${KRFFS:-$(git rev-parse --show-toplevel)/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/answers.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 256M "$t/ext2"
mke2fs -q -t ext2 -b 4096 -N 20000 -E root_owner=0:0 -F "$t/ext2" || exit 1
printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$3" >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
timeout 100 qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 2 -m 2G -kernel "$1" \
    -initrd "$t/initrd" -append "console=ttyS0" -drive "file=$t/ext2,format=raw,if=virtio,cache=unsafe" \
    -serial "file:$t/console" -display none -no-reboot </dev/null
echo "qemu $?"
tr -d '\r' <"$t/console" | grep -a 'answers: \|lockdep\|panic\|ext2: \|BUG'
debugfs -R "dump /out $2" "$t/ext2" >/dev/null 2>&1
wc -lc "$2"
