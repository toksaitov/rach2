#!/bin/sh
# names-shared.sh KERNEL PROGRAM: run names-shared.c, built as PROGRAM by
# ../timers-graphics/build.sh, on one of our kernels, the lock checker's among
# them; then check the volume. It fails when a name was lost, doubled or wrong,
# or the volume is damaged. The guest has four processors and 6 GiB; its disk is
# a file in TMPDIR, best on a tmpfs, and goes at the end. It takes some 10 s.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/names-shared.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 256M "$t/ext2"
mke2fs -q -t ext2 -b 4096 -N 120000 -E root_owner=0:0 -F "$t/ext2" || exit 1
printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null ||
    exit 1
timeout 60 qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 6G -kernel "$1" \
    -initrd "$t/initrd" -append console=ttyS0 -drive "file=$t/ext2,format=raw,if=virtio,cache=unsafe" \
    -serial "file:$t/console" -display none -no-reboot </dev/null || exit 1
tr -d '\r' <"$t/console" | grep -a 'names-shared: \|lockdep\|panic\|ext2: '
e2fsck -fn "$t/ext2" >"$t/check" 2>&1 || { cat "$t/check"; exit 1; }
tail -n 1 "$t/check"
grep -aq '^names-shared: done: failed 0' "$t/console"
