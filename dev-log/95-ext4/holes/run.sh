#!/bin/sh
# run.sh ARCH KERNEL PROGRAM [MODULE]: run holes.c, built static as PROGRAM with
# our musl, for x86_64 by ../../94-big-lock/timers-graphics/build.sh, on one of
# our kernels of ARCH or, with MODULE, its virtio_blk.ko, on the Linux that
# tests/system/ext4/mklinux.sh makes, and print what it says.
# TYPE is the volume's, ext4 unless set, and MKFS more arguments of mke2fs. The
# volumes are files in TMPDIR, best on a tmpfs, which go at the end. e2fsck
# judges the volume the guest left. It takes some 15 s.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
type=${TYPE:-ext4}
t=$(mktemp -d "${TMPDIR:-/tmp}/holes.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 256M "$t/disk" && truncate -s 64M "$t/fat" &&
    mke2fs -q -t "$type" -b 4096 $MKFS -E root_owner=0:0 -F "$t/disk" &&
    mkfs.vfat -F 32 "$t/fat" >/dev/null || exit 1
if [ -n "$4" ]; then
    mkdir -p "$t/root" && cp "$3" "$t/root/init" && cp "$4" "$t/root/virtio_blk.ko" || exit 1
    (cd "$t/root" && find . | cpio -o -H newc --quiet) >"$t/initrd"
else
    printf 'dir 0755 /sbin\ndir 0755 /mnt\ndir 0755 /fat\ndir 0755 /over\nfile 0755 /sbin/init %s\n' \
        "$3" >"$t/list"
    truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null ||
        exit 1
fi
qemu=qemu-system-x86_64
[ "$1" = i686 ] && qemu=qemu-system-i386
python3 "$top/tests/system/guest_limit.py" 90 "${TMPDIR:-/tmp}/holes.$$.stopped" \
    $qemu -nodefaults -accel kvm -cpu host -smp 2 -m 512M -kernel "$2" -initrd "$t/initrd" \
    -append "console=ttyS0 quiet holes.type=$type" \
    -drive "file=$t/disk,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$t/fat,format=raw,if=virtio,cache=unsafe" -serial "file:$t/console" \
    -display none -no-reboot </dev/null || { tail -20 "$t/console"; exit 1; }
tr -d '\r' <"$t/console" | grep -a '^holes\|^P \|panic'
e2fsck -fn "$t/disk" >"$t/check" 2>&1 || { tail -5 "$t/check"; exit 1; }
grep -aq '^holes: done' "$t/console"
