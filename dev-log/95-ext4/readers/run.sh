#!/bin/sh
# run.sh KERNEL PROGRAM [WORDS]: one guest of beside.c, built as PROGRAM by
# ../../94-big-lock/timers-graphics/build.sh, with four processors and 128 MiB,
# on a volume of TYPE, ext4 unless set, that e2fsck checks after it. The disk is
# a file in TMPDIR, which goes at the end. `hot` in WORDS as in beside.c.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
type=${TYPE:-ext4}
t=$(mktemp -d "${TMPDIR:-/tmp}/readers.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 380M "$t/disk"
mke2fs -q -t "$type" -b 4096 -E root_owner=0:0 -F "$t/disk" || exit 1
printf 'dir 0755 /sbin\ndir 0755 /data\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
python3 "$top/tests/system/guest_limit.py" 90 "$t/stopped" \
    qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 128 -kernel "$1" \
    -initrd "$t/initrd" -append "console=ttyS0 fs=$type $3" \
    -drive "file=$t/disk,format=raw,if=virtio,cache=unsafe" -serial "file:$t/console" \
    -display none -no-reboot </dev/null || exit 1
tr -d '\r' <"$t/console" | grep -a '^beside:\|panic\|oom: '
grep -aq '^beside: OK' "$t/console" && e2fsck -fn "$t/disk" >/dev/null 2>&1
