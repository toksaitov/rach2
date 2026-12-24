#!/bin/sh
# disks.sh TAG [KIND...]: diskrace.c on TAG's kernels of build.sh, with a virtio
# disk on MSI-X and one on an INTx line beside the first; with BITS set, once
# with each protection of BITS left out, on kernels that diskoff.py patched.
# ROUNDS is the length. A last line for each guest says how many disks were up at
# the power off, which meets the bind of one, and how many of them were reset.
S=$(cd "$(dirname "$0")" && pwd)
L=$S/../last-reads
W=${W:-/tmp/last-reads}
MKE2FS=${MKE2FS:-/usr/sbin/mke2fs}
tag=$1; shift
mkdir -p "$W/r"
k=0
for n in 16 24; do
    truncate -s 0 "$W/r/disk$n" && truncate -s ${n}M "$W/r/disk$n" && "$MKE2FS" -q -t ext2 -b 4096 -F "$W/r/disk$n" &&
        python3 -I "$S/patterns.py" "$W/r/disk$n" $k || exit 1
    k=$((k + 1))
done
export TMPDIR="$W/r"
drive() { echo "-drive file=$W/r/disk$1,format=raw,if=none,id=v$1,snapshot=on -device virtio-blk-pci,drive=v$1,$2"; }
DEVICES="$EXTRA $(drive 16 addr=0x12) $(drive 24 addr=0x13,vectors=0)"
line="panic=-1 console=ttyS0"
export DEVICES PROGS="$S"
if [ -n "$BITS" ]; then
    MORE="$line $MORE" sh "$L/offs.sh" diskrace "$tag" "$@"
    for k in "$@"; do for b in $BITS; do echo "$W/r/diskrace-${b%%:*}-$k-$tag-$k.log"; done; done
else
    WORDS="rounds=${ROUNDS:-200} $line $MORE" sh "$L/guest.sh" diskrace "$tag" "$@"
    [ $# -gt 0 ] || set -- 64 32 mix dep
    for k in "$@"; do echo "$W/r/diskrace-$tag-$k.log"; done
fi | while read -r w; do
    case $w in /*.log) ;; *) echo "$w"; continue ;; esac
    tr -d '\r' < "$w" | sed -n '/the machine stops/,$p' > "$w.end"
    up=$(grep -ac 'virtio-blk: .* MiB, .* queues' "$w.end") reset=$(grep -ac 'shutdown: reset with no request' "$w.end")
    echo "${w##*/}: the stop: $((up + 2)) disks up, $reset reset"
done
