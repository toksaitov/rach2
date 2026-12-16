#!/bin/sh
# Put the visit payload on an installed-system fixture's data partition.
# Usage: qemu-disk.sh PAYLOAD NEW-RUN-DIRECTORY
# The installed-system fixture is kept untouched. The run directory keeps
# the disk and its original candidate kernel for the fallback rehearsal.

set -eu
cd "$(dirname "$0")/../../.."
[ "$#" -eq 2 ] || { echo 'usage: qemu-disk.sh PAYLOAD NEW-RUN-DIRECTORY' >&2; exit 2; }
payload=$(cd "$1" && pwd)
mkdir "$2"
out=$(cd "$2" && pwd)
base=build/x86_64/images/installer-test.disk
work=
disk=
complete=

# clear_stage: discard the expanded tree once the disk has its own copy.
clear_stage()
{
    if [ -n "$work" ]; then
        chmod -R u+w "$work"
        rm -rf "$work"
        work=
    fi
}

# clean: remove the expanded tree and any disk that did not finish staging.
clean()
{
    clear_stage
    if [ -z "$complete" ] && [ -n "$disk" ]; then rm -f "$disk"; fi
}
trap clean EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p build/tmp
work=$(mktemp -d "$PWD/build/tmp/rach2-visit-disk.XXXXXX")

(cd "$payload" && sha256sum -c SHA256SUMS)
data=$work/data
trial=$data/trial/visit
mkdir -p "$trial" "$data/home"
tar -xf "$payload/store.tar" -C "$data"
chmod 1775 "$data/nix/store"
tar -xf "$payload/images.tar" -C "$trial"
tar -xf "$payload/checks.tar" -C "$trial"
cp "$payload/kernel" "$payload/"*.generation "$payload/"*.sha256 "$trial/"

# The fixture has no data partition. Extend the GPT as the generations
# cases do. Leave room for Unity's download and expanded editor check.
disk=$out/installed.disk
mib=$((($(cat "$payload/required.kib") + 1023) / 1024 + 24576))
cp --sparse=always "$base" "$disk"
start=$(stat -c %s "$disk")
truncate -s "$((start + (mib + 1) * 1048576))" "$disk"
sfdisk -q --relocate gpt-bak-std "$disk"
printf 'start=%s, size=%s, type=linux\n' "$((start / 512))" "$((mib * 2048))" |
    sfdisk -q -N 5 "$disk"

profile=sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal
profile=$profile,^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize
unshare -r mke2fs -q -F -t ext2 -b 4096 -I 256 -m 1 -L 'Rach2 data' -O "$profile" \
    -E "root_owner=0:0,offset=$start" -d "$data" "$disk" "${mib}M"
clear_stage
boot=$(sfdisk -d "$base" | awk '/disk1 :/ {split($0, a, "start="); print a[2] + 0}')
[ "$boot" -gt 0 ]
mcopy -i "$base@@$((boot * 512))" ::/boot/kernel "$out/release.kernel"
mcopy -i "$base@@$((boot * 512))" ::/boot/boot.cfg "$out/menu.before"
cp "$payload/commit" "$out/commit"
complete=1
printf 'visit: rehearsal disk: %s\n' "$disk"
