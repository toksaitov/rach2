#!/bin/sh
# stale.sh LINUX TYPE: run stale.c on a volume of 256 MiB of `mke2fs -t TYPE`
# whose free blocks hold the byte O, and print what it says. LINUX is a
# directory that tests/system/ext4/mklinux.sh made with stale.c, built by
# ../../94-big-lock/timers-graphics/build.sh. The volume is a file in TMPDIR,
# best on a tmpfs, and goes at the end. A guest that has not ended after 120 s
# is read into TMPDIR/stale.PID.stopped.
top=$(git rev-parse --show-toplevel)
t=$(mktemp -d "${TMPDIR:-/tmp}/stale.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
head -c 256M /dev/zero | tr '\0' O >"$t/disk"
mke2fs -q -t "$2" -b 4096 -E nodiscard,lazy_itable_init=0 -F "$t/disk" || exit 1
python3 "$top/tests/system/guest_limit.py" 120 "${TMPDIR:-/tmp}/stale.$$.stopped" \
    qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 1G -kernel "$1/vmlinuz" \
    -initrd "$1/initrd" -append "console=ttyS0 quiet" \
    -drive "file=$t/disk,format=raw,if=virtio,cache=unsafe" -serial "file:$t/console" \
    -display none -no-reboot </dev/null || exit 1
tr -d '\r' <"$t/console" | grep -a '^stale'
