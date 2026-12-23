#!/bin/sh
# names.sh QCOW2 TAG: name the blocks of TAG.rows from the guest's disk after
# its end, read only: `layout`, TAG.icheck, block to inode, and TAG.names, the
# inodes' kinds and paths, all for record.py. The volume is the disk's first
# partition. It takes some 20 s.
#
# The guest is stopped, and not shut down, right after its record, so that the
# disk is as the record left it; one with a journal is shut down, which writes
# the journal out.
disk=${1:?usage: names.sh QCOW2 TAG} tag=${2:?usage: names.sh QCOW2 TAG}
python3 -I "$(dirname "$0")/record.py" blocks "$tag" >"$tag.blocks" || exit 1
image=$PWD/$tag.image
: >"$image"
qemu-storage-daemon --blockdev driver=file,node-name=f,filename="$disk",read-only=on \
    --blockdev driver=qcow2,node-name=q,file=f,read-only=on \
    --export type=fuse,id=e,node-name=q,mountpoint="$image",writable=off >"$tag.export" 2>&1 &
export=$!
trap 'kill $export; wait $export; rm -f "$image"' EXIT
tries=0
until [ -s "$image" ]; do
    tries=$((tries + 1))
    [ $tries -lt 100 ] || exit 1
    sleep 0.1
done
volume="$image?offset=1048576"
debugfs -R stats "$volume" >layout 2>/dev/null
xargs -s 100000 -a "$tag.blocks" sh -c 'debugfs -R "icheck $*" "$0" 2>/dev/null' "$volume" >"$tag.icheck"
awk '$2 ~ /^[0-9]+$/ { print $2 }' "$tag.icheck" | sort -un >"$tag.inodes"
xargs -s 100000 -a "$tag.inodes" sh -c 'debugfs -R "ncheck $*" "$0" 2>/dev/null' "$volume" >"$tag.names"
sed 's/.*/stat <&>/' "$tag.inodes" >"$tag.commands"
debugfs -f "$tag.commands" "$volume" 2>/dev/null | grep '^Inode:' >>"$tag.names"
