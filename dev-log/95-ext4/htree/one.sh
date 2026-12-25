#!/bin/sh
# one.sh KERNEL PROGRAM [linux]: run large.c or again.c, built as PROGRAM by
# ../../94-big-lock/timers-graphics/build.sh, as process 1 of a guest with a
# 1 GiB ext2 volume and an ext3 one, and print what it says. With `linux` KERNEL
# is a directory that tests/system/ext4/mklinux.sh made with PROGRAM. OPTIONS
# has more words for the mke2fs of the ext3 volume. The volumes are files in
# TMPDIR, best on a tmpfs, and go at the end, after e2fsck has read them. A
# guest that has not ended after 80 s is read into TMPDIR/one.PID.stopped.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/one.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 1G "$t/ext2" "$t/ext3"
mke2fs -q -t ext2 -b 4096 -N 120000 -E root_owner=0:0 -F "$t/ext2" || exit 1
# shellcheck disable=SC2086 # OPTIONS is a list of words
mke2fs -q -t ext3 -b 4096 -N 120000 -E root_owner=0:0 $OPTIONS -F "$t/ext3" || exit 1
if [ "$3" = linux ]; then
    kernel=$1/vmlinuz
    initrd=$1/initrd
    append="console=ttyS0 quiet mitigations=off"
else
    kernel=$1
    initrd=$t/image
    append="console=ttyS0"
    printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
    truncate -s 4M "$initrd" && "$krffs/mkfs.krffs" "$initrd" >/dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$initrd" >/dev/null ||
        exit 1
fi
python3 "$top/tests/system/guest_limit.py" 80 "${TMPDIR:-/tmp}/one.$$.stopped" \
    qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 4G -kernel "$kernel" \
    -initrd "$initrd" -append "$append" -drive "file=$t/ext2,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$t/ext3,format=raw,if=virtio,cache=unsafe" -serial "file:$t/console" \
    -display none -no-reboot </dev/null || exit 1
tr -d '\r' <"$t/console" | grep -a '^ext[23]\|^again' || exit 1
e2fsck -fn "$t/ext2" >"$t/said" 2>&1 && e2fsck -fn "$t/ext3" >"$t/said" 2>&1 || {
    cat "$t/said"
    exit 1
}
