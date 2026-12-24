#!/bin/sh
# mktrial.sh: put what trial.sh needs into one directory, to copy to a machine.
#
# Usage: mktrial.sh GUEST OUTDIR
#
# GUEST is the directory that ../guests/mkdebian.sh made. OUTDIR gets trial.sh,
# the guest's vmlinuz, its initrd with guest-init as /init and the kernel's
# virtio_blk beside its network modules, the x86-64 vfiomusl, and SHA256SUMS of
# the four, which trial.sh checks. It needs musl for x86-64 and MKCPIO, the
# archive writer of tests/system/wifi/mkcpio.c, both built.
set -e
here=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$here/../../.." && pwd)
GNU=$REPO/vendor/gnu
. "$GNU/debian/fetch_asset.sh"
[ $# -eq 2 ] || { echo 'usage: mktrial.sh GUEST OUTDIR' >&2; exit 2; }
mkcpio=${MKCPIO:-$REPO/build/tools/wifi/mkcpio}
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$2" "$REPO/build/tmp"
work=$(mktemp -d "$REPO/build/tmp/kvm-trial.XXXXXX")

kernel=$(asset debian-guest-kernel "$REPO/tests/kvm/guests/debian.txt")
release=${kernel##*/linux-image-}
release=${release%%-unsigned_*}
module=./usr/lib/modules/$release/kernel/drivers/block/virtio_blk.ko.xz
ar p "$kernel" data.tar.xz | tar -xJf - -C "$work" "$module"
xz -dc "$work/$module" > "$work/virtio_blk.ko"
printf 'f\t644\tlib/modules/virtio_blk.ko\t%s\nf\t755\tinit\t%s\n' \
    "$work/virtio_blk.ko" "$here/guest-init" > "$work/list"
"$mkcpio" "$work/more" "$work/list"
# Linux unpacks both archives in turn, so the later /init is the one that runs.
cat "$1/initrd" "$work/more" > "$2/initrd"
cp "$1/vmlinuz" "$2/vmlinuz"
cp "$here/trial.sh" "$2/trial.sh"
RACH2_ARCH=x86_64 sh "$REPO/vendor/musl/muslgcc" -O2 -Wall -Wextra -Werror \
    "$REPO/tests/musl/vfiomusl.c" -o "$2/vfiomusl"
(cd "$2" && sha256sum trial.sh vmlinuz initrd vfiomusl > SHA256SUMS)
echo "mktrial: result: $2"
