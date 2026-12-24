#!/bin/sh
# syncs.sh PROGRAM OUT KERNEL [MODULES]: boot syncs.c, built as PROGRAM by
# ../timers-graphics/build.sh, on one of our kernels or, with MODULES, the
# package of a NixOS kernel's modules, on Linux's KERNEL, and keep the console
# in OUT. The guest has 4 processors and MEMORY MiB, 4096 unless set; its disk
# is a new volume of DISK, 2G unless set, in TMPDIR, best on a tmpfs, whose
# flushes cost nothing: ext2 or, with FS=ext4 and the word ext4, ext4. THROTTLE
# holds it to so many bytes a second. WORDS, those of syncs.c, go on the
# kernel's line. What the volume holds after it is checked by e2fsck. It takes a
# minute; LIMIT is the most, 90 s unless set.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/syncs.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s "${DISK:-2G}" "$t/disk"
mke2fs -q -t "${FS:-ext2}" -b 4096 -E root_owner=0:0 -F "$t/disk" || exit 1
if [ -n "$4" ]; then
    mkdir -p "$t/root/m" && cp "$1" "$t/root/init" || exit 1
    n=0
    for m in virtio/virtio_ring virtio/virtio virtio/virtio_pci_modern_dev virtio/virtio_pci_legacy_dev \
        virtio/virtio_pci block/virtio_blk ../lib/crc/crc16 ../fs/mbcache ../fs/jbd2/jbd2 \
        ../fs/ext4/ext4 ../fs/ext2/ext2; do
        for file in "$4"/lib/modules/*/kernel/drivers/"$m".ko.xz; do
            [ -f "$file" ] || continue
            xz -dc "$file" >"$t/root/m/$n.ko" && n=$((n + 1))
        done
    done
    (cd "$t/root" && find . | cpio -o -H newc --quiet) >"$t/initrd"
    line="console=ttyS0 quiet panic=-1 $WORDS"
else
    printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$1" >"$t/list"
    truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
    line="console=ttyS0 $WORDS"
fi
timeout "${LIMIT:-90}" qemu-system-x86_64 -nodefaults -accel kvm -cpu host,invtsc=on -smp 4 -m "${MEMORY:-4096}" \
    -kernel "$3" -initrd "$t/initrd" -append "$line" -drive "file=$t/disk,format=raw,if=virtio,cache=unsafe${THROTTLE:+,throttling.bps-total=$THROTTLE}" \
    -serial "file:$2" -display none -no-reboot </dev/null
tr -d '\r' <"$2" | grep -a '^[RL] \|^syncs' | grep -aq '^syncs: done' || { echo "syncs.sh: not done" >&2; exit 1; }
e2fsck -fn "$t/disk" 2>&1 | tail -n 1
