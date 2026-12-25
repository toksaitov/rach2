#!/bin/sh
#
# run.sh: boot writecost.c once under KVM as the root's init, print its results,
# and check the volume it leaves with e2fsck.
#
# Usage: run.sh rach2|linux KERNEL TYPE OUT [WORD...]
#
# It runs from the top of a clone that has built the KRFFS tools and, for
# `linux`, the guest of `tests/run ext4cut`. The volume, of TYPE ext2, ext3 or
# ext4, is a new one of 7 GiB; its disk moves 500 MB a second and takes 1 ms for
# a flush, whatever the host's own does (rename-wait/flushcost.c). The guest has
# 4 processors and 4 GiB of memory given at its start. OUT gets the console's
# text. Each WORD goes on the kernel's line (writecost.c). WC_FEATURES in the
# environment gives the volume those features of mke2fs's -O in place of the
# type's own. The scratch, in /dev/shm, is removed at the end. A guest that has
# not ended after LIMIT seconds, 600 unless it is set, is read into OUT.stopped
# and ended.
set -eu
kind=${1:?usage: run.sh rach2|linux KERNEL TYPE OUT [WORD...]} kernel=$2 type=$3 out=$4
shift 4
here=dev-log/95-ext4/write-cost
work=$(mktemp -d /dev/shm/writecost.XXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=gnu99 -O2 -static -o "$work/init" $here/writecost.c
cc -shared -fPIC -O2 -o "$work/flushcost.so" dev-log/92-apps/rename-wait/flushcost.c
echo 1000 > "$work/flush"
truncate -s 7G "$work/disk"
mke2fs -q -F -t "$type" ${WC_FEATURES:+-O "$WC_FEATURES"} -b 4096 -I 256 -E lazy_itable_init=0,lazy_journal_init=0 "$work/disk"
line="console=ttyS0 quiet panic=-1 wc.type=$type $*"
if [ "$kind" = linux ]; then
    mkdir "$work/root"
    (cd "$work/root" && cpio -i --quiet virtio_blk.ko) < build/x86_64/ext4/linux/initrd
    cp "$work/init" "$work/root/init"
    (cd "$work/root" && find . | cpio -o -H newc --quiet) > "$work/image"
else
    truncate -s 4M "$work/image"
    build/krffs/mkfs.krffs "$work/image" > /dev/null
    printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\ndir 0755 /mnt\n' "$work/init" > "$work/list"
    build/krffs/stageimage.krffs "$work/list" "$work/image" > /dev/null
fi
FLUSHCOST=$work/flush LD_PRELOAD=$work/flushcost.so \
    python3 tests/system/guest_limit.py "${LIMIT:-600}" "$out.stopped" qemu-system-x86_64 -accel kvm \
    -cpu host,invtsc=on -smp 4 -m 4096 -mem-prealloc -kernel "$kernel" -initrd "$work/image" \
    -append "$line" -serial "file:$out" -display none -no-reboot -net none -drive \
    "file=$work/disk,format=raw,if=virtio,cache=writeback,aio=threads,throttling.bps-write=500000000,throttling.bps-write-max=500000000"
e2fsck -fn "$work/disk" > "$work/check" 2>&1 || { cat "$work/check"; echo "run.sh: e2fsck: faults" >&2; exit 1; }
grep -a 'writecost:' "$out" | tr -d '\r'
