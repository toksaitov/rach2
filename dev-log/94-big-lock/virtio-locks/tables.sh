#!/bin/sh
# tables.sh TAG [KIND...]: tablerace.c on TAG's kernels of build.sh, with a
# virtio GPU and, on x86-64, the fake i915; with BITS set, once with each
# protection of BITS left out, on kernels that tableoff.py patched. ROUNDS is
# the length.
S=$(cd "$(dirname "$0")" && pwd)
L=$S/../last-reads
tag=$1; shift
DEVICES="$EXTRA -device virtio-gpu-pci,addr=0x14 -device edu,addr=0x15"
line="panic=-1 console=ttyS0 rach2.i915fake"
export DEVICES PROGS="$S"
if [ -n "$BITS" ]; then
    MORE="$line $MORE" sh "$L/offs.sh" tablerace "$tag" "$@"
else
    WORDS="rounds=${ROUNDS:-200} $line $MORE" sh "$L/guest.sh" tablerace "$tag" "$@"
fi
