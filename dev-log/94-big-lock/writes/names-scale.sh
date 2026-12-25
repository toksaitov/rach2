#!/bin/sh
# names-scale.sh KERNEL PROGRAM [MODULES]: print the tables of names-scale.c,
# built as PROGRAM by ../timers-graphics/build.sh, on one of our kernels or, with
# MODULES, on Linux. MODULES is a directory with the modules that a bzImage needs
# for virtio disks, ext2 and ext4, as 0.ko, 1.ko and so on in the order to load.
# Both volumes have the features that mke2fs gives their type by default. WORDS
# are the words of names-scale.c for the kernel's line, and PROFILE names the
# file for the samples of `ns.profile`.
# The guest has four processors and 6 GiB; its disks are files in TMPDIR, best
# on a tmpfs, and go at the end. It takes some 10 s. A guest that has not ended
# after 60 s is read into TMPDIR/names-scale.PID.stopped.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/names-scale.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 1G "$t/ext2" "$t/ext4"
mke2fs -q -t ext2 -b 4096 -N 120000 -E root_owner=0:0 -F "$t/ext2" || exit 1
mke2fs -q -t ext4 -b 4096 -N 120000 -E root_owner=0:0 -F "$t/ext4" || exit 1
if [ -n "$3" ]; then
    mkdir "$t/root" && cp "$2" "$t/root/init" && cp -r "$3" "$t/root/m" || exit 1
    (cd "$t/root" && find . | cpio -o -H newc --quiet) >"$t/initrd"
    append="console=ttyS0 mitigations=off $WORDS"
else
    printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
    truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null ||
        exit 1
    append="console=ttyS0 $WORDS"
fi
python3 "$top/tests/system/guest_limit.py" 60 "${TMPDIR:-/tmp}/names-scale.$$.stopped" \
    qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 6G -kernel "$1" \
    -initrd "$t/initrd" -append "$append" -drive "file=$t/ext2,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$t/ext4,format=raw,if=virtio,cache=unsafe" -serial "file:$t/console" \
    -display none -no-reboot </dev/null || exit 1
[ -z "$PROFILE" ] || debugfs -R "dump /profile $PROFILE" "$t/ext4" 2>/dev/null
tr -d '\r' <"$t/console" | grep -a '^ext\|^tmpfs\|^  [a-z]\|failed$\|^names-scale\|^/\|^debugfs\|^profile' &&
    grep -aq '^names-scale: done' "$t/console"
