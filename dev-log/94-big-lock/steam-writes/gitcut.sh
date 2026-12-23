#!/bin/sh
# gitcut.sh PROGRAM KERNEL WORDS [MODULES]: end a guest right behind the
# commit of gitlike.c, built as PROGRAM by ../timers-graphics/build.sh, and
# print what its disk holds then. WORDS is none, or some of packed, gc, between,
# other and late in one word, as packed-late. KERNEL is one of ours or, with MODULES, the
# package of a NixOS kernel's modules, Linux's. The disk is a new volume in
# TMPDIR, ext2 or, with FS=ext4, Linux's ext4, whose journal e2fsck then plays
# back; the host keeps its writes when QEMU is killed, so what the guest sent
# is there.
[ $# -ge 3 ] || { echo "usage: gitcut.sh PROGRAM KERNEL WORDS [MODULES]" >&2; exit 2; }
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/gitcut.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 256M "$t/disk"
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
else
    printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$1" >"$t/list"
    truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
fi
: >"$t/console"
qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 2 -m 1024 -kernel "$2" -initrd "$t/initrd" \
    -append "console=ttyS0 quiet panic=-1 $3" -drive "file=$t/disk,format=raw,if=virtio,cache=unsafe" \
    -serial "file:$t/console" -display none -no-reboot </dev/null &
guest=$!
trap 'kill -9 $guest 2>/dev/null; rm -rf "$t"' EXIT
i=0
until grep -aq '^cut' "$t/console"; do
    i=$((i + 1))
    [ $i -lt 400 ] && kill -0 $guest 2>/dev/null || { echo "gitcut.sh: the guest made no commit" >&2; exit 1; }
    sleep 0.1
done
kill -9 $guest
wait $guest 2>/dev/null
if [ "${FS:-ext2}" = ext4 ]; then
    e2fsck -fy "$t/disk" >/dev/null 2>&1
fi
for f in packed-refs refs/master objects/c2/commit objects/b2/blob index logs ../other/old; do
    printf '%s: %s\n' "$f" "$(debugfs -R "cat /git/$f" "$t/disk" 2>&1 | grep -v '^debugfs' | tr '\n' ' ')"
done
