#!/bin/sh
#
# run.sh: boot guest.c once under KVM as the root's init, with a reader and a
# volume of its files, and keep the console's text.
#
# Usage: run.sh KERNEL READER OUT [WORD...]
#
# KERNEL is an x86-64 Rach2 kernel, READER the source of rach2-read-ahead, and
# each WORD goes on the kernel's line (guest.c). VOLUME names the ext2 volume,
# 2 GiB, which the first run makes; a run's writes to it are thrown away. RATE
# is the most that the disk gives, in MiB a second, 100 unless given. The guest
# has 4 processors and 4 GiB of memory given at its start. TREE is the tree
# with the KRFFS tools and the ported musl, this script's unless given.
set -eu
kernel=${1:?usage: run.sh KERNEL READER OUT [WORD...]} reader=$2 out=$3
shift 3
here=$(cd "$(dirname "$0")" && pwd)
tree=${TREE:-$(cd "$here/../../.." && pwd)}
work=$(mktemp -d "$(cd "$(dirname "$out")" && pwd)/readahead.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
volume=${VOLUME:?VOLUME names the volume}

if [ ! -f "$volume" ]; then
    mkdir -p "$work/files/x"
    yes 'a line of a file that is read ahead' | head -c 360M > "$work/files/x/big"
    yes 'a line of another file' | head -c 1G > "$work/files/x/other"
    i=0
    while [ $i -lt 120 ]; do
        head -c 3M "$work/files/x/big" > "$work/files/x/f$(printf %03d $i)"
        i=$((i + 1))
    done
    truncate -s 2G "$work/volume"
    mke2fs -q -F -t ext2 -b 4096 -I 256 -d "$work/files" -O '^dir_index,^ext_attr,^resize_inode' "$work/volume"
    rm -r "$work/files"
    mv "$work/volume" "$volume"
fi

compile() {
    RACH2_ARCH=x86_64 "$tree/vendor/musl/muslgcc" -std=gnu99 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -static \
        -o "$2" "$1"
}
compile "$here/guest.c" "$work/init"
compile "$reader" "$work/reader"
truncate -s 4M "$work/image"
"$tree/build/krffs/mkfs.krffs" "$work/image" > /dev/null
printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\nfile 0755 /reader %s\ndir 0755 /tmp\ndir 0755 /nix\ndir 0755 /nix/store\n' \
    "$work/init" "$work/reader" > "$work/manifest"
"$tree/build/krffs/stageimage.krffs" "$work/manifest" "$work/image" > /dev/null

rate=$((${RATE:-100} * 1048576))
TMPDIR=$work timeout "${LIMIT:-300}" qemu-system-x86_64 -accel kvm -cpu host -smp 4 -m 4096 -mem-prealloc \
    -kernel "$kernel" -initrd "$work/image" -append "console=ttyS0 $*" \
    -drive "file=$volume,format=raw,if=virtio,snapshot=on,cache=unsafe,throttling.bps-read=$rate" \
    -serial "file:$out" -display none -no-reboot -net none -monitor none
grep -E '^(beside:|reader:)|gave way|stopped' "$out" | tr -d '\r'
