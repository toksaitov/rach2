#!/bin/sh
# guest.sh KERNEL PROGRAM OUT com1|none: PROGRAM as process 1 on KERNEL, with a
# serial port or without. OUT gets what the program wrote to /out on its disk,
# or to the console with com1. The disk is in TMPDIR and goes at the end.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/guest.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
printf 'dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
truncate -s 4M "$t/root" && "$krffs/mkfs.krffs" "$t/root" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/root" >/dev/null || exit 1
truncate -s 16M "$t/disk" && mke2fs -q -t ext2 -b 4096 -F "$t/disk" || exit 1
case $4 in
com1) serial=file:$t/console ;;
none) serial=none ;;
*) echo "guest.sh: com1 or none" >&2; exit 2 ;;
esac
timeout ${LIMIT:-60} qemu-system-x86_64 -nodefaults -enable-kvm -cpu host -smp 4 -m 512 -kernel "$1" \
    -initrd "$t/root" -drive "file=$t/disk,format=raw,if=virtio" -serial "$serial" \
    -display none -no-reboot </dev/null || echo "guest.sh: stopped"
debugfs -R "cat /out" "$t/disk" 2>/dev/null >"$3"
if [ ! -s "$3" ] && [ -f "$t/console" ]; then
    cp "$t/console" "$3"
fi
