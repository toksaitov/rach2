#!/bin/sh
# run.sh NAME KERNEL [MS]: make a disk in /dev/shm with the volume that
# machine.punch makes, run punchmusl on KERNEL against it (count.py), keep
# the console as build/tmp/punch-sync-counts/NAME.out and judge the volume
# with e2fsck -fn. With MS, the disk is served by slownbd.py, which holds
# each flush MS milliseconds. Run from the top of a clone whose x86-64 test
# image is built.
set -e
name=$1 kernel=$2 ms=$3
here=$(cd "$(dirname "$0")" && pwd)
out=$PWD/build/tmp/punch-sync-counts
d=/dev/shm/punch-sync-$name
nbd=
mkdir -p "$out"
rm -rf "$d"
mkdir -p "$d"
trap 'test -z "$nbd" || kill $nbd; rm -rf "$d"' EXIT
truncate -s 4294967296 "$d/disk"
build/tools/image/mkmbr --lba --id 1a26e002 "$d/disk" 2048:4194304:83
mke2fs -q -F -t ext2 -b 4096 -I 128 \
    -O sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal,^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,^extra_isize \
    -E offset=1048576 "$d/disk" 2048M
target="$d/disk"
if [ -n "$ms" ]; then
    python3 -I "$here/slownbd.py" "$d/disk" "$d/nbd.sock" "$ms" &
    nbd=$!
    sleep 1
    target="nbd:unix:$d/nbd.sock"
fi
python3 -I "$here/count.py" "$kernel" build/x86_64/images/test.krffs "$target" "$d/out"
cp "$d/out" "$out/$name.out"
e2fsck -fn "$d/disk?offset=1048576" > "$out/$name.fsck" 2>&1 || echo "fsck $?" >> "$out/$name.fsck"
