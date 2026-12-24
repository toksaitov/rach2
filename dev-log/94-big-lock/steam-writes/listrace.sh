#!/bin/sh
# listrace.sh PROGRAM KERNEL [WORDS]: run listrace.c, built as PROGRAM by
# ../timers-graphics/build.sh, as init on a new ext2 volume in TMPDIR, print its
# counts and check the volume. WORDS is mode= and some of early, soft, nolist,
# nosize and apart, with commas.
[ $# -ge 2 ] || { echo "usage: listrace.sh PROGRAM KERNEL [WORDS]" >&2; exit 2; }
krffs=${KRFFS:-$(git rev-parse --show-toplevel)/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/listrace.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 256M "$t/disk" && mke2fs -q -t ext2 -b 4096 -F "$t/disk" || exit 1
printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$1" >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
timeout 60 qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 1024 -kernel "$2" \
    -initrd "$t/initrd" -append "console=ttyS0 quiet panic=-1 $3" \
    -drive "file=$t/disk,format=raw,if=virtio,cache=unsafe" -serial "file:$t/console" \
    -display none -no-reboot </dev/null
grep -a 'listrace\|names judged\|lockdep' "$t/console"
e2fsck -fn "$t/disk" >"$t/fsck" 2>&1
echo "e2fsck: $?"
