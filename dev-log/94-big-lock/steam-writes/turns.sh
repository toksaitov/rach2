#!/bin/sh
# turns.sh PROGRAM KERNEL [WORDS]: run turns.c, built as PROGRAM by
# ../timers-graphics/build.sh, as init on a new ext2 volume in TMPDIR, print its
# times and check the volume. WORDS is some of seconds=, alone and changers=,
# with commas. A guest that has not ended after 90 s is read into
# TMPDIR/turns.PID.stopped.
[ $# -ge 2 ] || { echo "usage: turns.sh PROGRAM KERNEL [WORDS]" >&2; exit 2; }
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/turns.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 256M "$t/disk" && mke2fs -q -t ext2 -b 4096 -F "$t/disk" || exit 1
printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$1" >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
python3 "$top/tests/system/guest_limit.py" 90 "${TMPDIR:-/tmp}/turns.$$.stopped" \
    qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 512 -kernel "$2" \
    -initrd "$t/initrd" -append "console=ttyS0 quiet panic=-1 $3" \
    -drive "file=$t/disk,format=raw,if=virtio,cache=unsafe" -serial "file:$t/console" \
    -display none -no-reboot </dev/null
grep -a 'turns:\|lockdep' "$t/console"
e2fsck -fn "$t/disk" >"$t/fsck" 2>&1
echo "e2fsck: $?"
