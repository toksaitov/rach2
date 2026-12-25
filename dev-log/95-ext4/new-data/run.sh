#!/bin/sh
# run.sh KERNEL PROGRAM [MODULE]: time the writes of new data of newdata.c,
# built as PROGRAM by ../../94-big-lock/timers-graphics/build.sh, on one of our
# kernels or, with MODULE, its virtio_blk.ko, on the Linux that
# tests/system/ext4/mklinux.sh makes. TYPE is the volume's, ext4 unless set;
# WORDS are newdata.c's for the kernel's line, and MEMORY the guest's, 4G.
# With ANSWER the disk answers each request that many microseconds late
# (../several-writes/slowdisk.c, built as SLOW).
# The guest has four processors and its disk is a file in TMPDIR, best on a
# tmpfs, which goes at the end. All cases of three rounds take some 15 s.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
type=${TYPE:-ext4}
t=$(mktemp -d "${TMPDIR:-/tmp}/newdata.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 4G "$t/disk"
mke2fs -q -t "$type" -b 4096 -E root_owner=0:0 -F "$t/disk" || exit 1
if [ -n "$3" ]; then
    mkdir -p "$t/root/m" && cp "$2" "$t/root/init" && cp "$3" "$t/root/m/0.ko" || exit 1
    (cd "$t/root" && find . | cpio -o -H newc --quiet) >"$t/initrd"
    more="mitigations=off"
else
    printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
    truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null ||
        exit 1
fi
aio=
if [ -n "$ANSWER" ]; then
    export SLOWDISK="$ANSWER"
    aio=,aio=threads
    late="env LD_PRELOAD=$SLOW"
fi
$late python3 "$top/tests/system/guest_limit.py" 100 "${TMPDIR:-/tmp}/newdata.$$.stopped" \
    qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m "${MEMORY:-4G}" -kernel "$1" \
    -initrd "$t/initrd" -append "console=ttyS0 nd.type=$type $more $WORDS" \
    -drive "file=$t/disk,format=raw,if=virtio,cache=unsafe$aio" -serial "file:$t/console" \
    -display none -no-reboot </dev/null || exit 1
tr -d '\r' <"$t/console" | grep -a '^newdata\|^P \|panic'
e2fsck -fn "$t/disk" >"$t/check" 2>&1 || { tail -5 "$t/check"; exit 1; }
grep -aq '^newdata: done' "$t/console"
