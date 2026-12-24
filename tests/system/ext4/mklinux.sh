#!/bin/sh
#
# mklinux.sh: make the Linux guest of the ext4 suite, Debian's kernel with an
# initramfs of the loads' program, which also runs on Rach2, and the module of
# the guest's disks. The kernel has ext4 and jbd2 built in.
#
# Usage: mklinux.sh OUTDIR PROGRAM
#
# Writes OUTDIR/vmlinuz, the kernel that ../../kvm/guests/debian.txt pins, and
# OUTDIR/initrd, an uncompressed newc archive of PROGRAM as /init and of
# /virtio_blk.ko. MKCPIO names the archive writer, ../wifi/mkcpio.c built. The
# package is fetched once into the clone's build/cache/gnu and checked against
# its digest on every build. Each output is written beside its name and renamed
# into place, so a failed build leaves the last good guest.

set -e

DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$DIR/../../.." && pwd)"
GNU="$REPO/vendor/gnu"
MKCPIO="${MKCPIO:-$REPO/build/tools/wifi/mkcpio}"
. "$GNU/debian/fetch_asset.sh"

if [ $# -ne 2 ]; then
    echo "usage: mklinux.sh OUTDIR PROGRAM" >&2
    exit 2
fi
mkdir -p "$1"
OUT="$(cd "$1" && pwd)"

work=
trap '[ -z "$work" ] || rm -rf "$work"; rm -f "$OUT/vmlinuz.tmp" "$OUT/initrd.tmp"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$REPO/build/tmp"
work="$(mktemp -d "$REPO/build/tmp/rach2-ext4-linux.XXXXXX")"

kernel=$(asset debian-guest-kernel "$REPO/tests/kvm/guests/debian.txt")
release=${kernel##*/linux-image-}
release=${release%%-unsigned_*}
module="./usr/lib/modules/$release/kernel/drivers/block/virtio_blk.ko.xz"
ar p "$kernel" data.tar.xz | tar -xJf - -C "$work" "./boot/vmlinuz-$release" "$module"
xz -dc "$work/$module" > "$work/virtio_blk.ko"
printf 'f\t755\tinit\t%s\nf\t644\tvirtio_blk.ko\t%s\n' "$2" "$work/virtio_blk.ko" > "$work/list"
"$MKCPIO" "$OUT/initrd.tmp" "$work/list"
cp "$work/boot/vmlinuz-$release" "$OUT/vmlinuz.tmp"
mv "$OUT/vmlinuz.tmp" "$OUT/vmlinuz"
mv "$OUT/initrd.tmp" "$OUT/initrd"
echo "mklinux: result: Debian $release with ${2##*/} in $OUT"
