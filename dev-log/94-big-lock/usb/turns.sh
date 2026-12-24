#!/bin/sh
# turns.sh PROGRAMS OUT ROUNDS WHAT [N] [BOOT WORDS]: the guests of usbguest.py on each kernel of
# $KERNELS, in turn, so that a busy host weighs on all of them. PROGRAMS holds usbload and busybox.
here=$(cd "$(dirname "$0")" && pwd)
programs=$1 out=$2 rounds=$3
shift 3
mkdir -p "$out"
round=1
while [ "$round" -le "$rounds" ]; do
    for kernel in $KERNELS; do
        name=$out/$(basename "$kernel").$1.$round
        SHM=1 SEED=$round timeout 170 python3 "$here/usbguest.py" "$kernel" "$programs" "$name.log" "$@" > "$name.out" 2>&1
        echo "== $(basename "$kernel") $round"
        cut -c1-260 "$name.out"
    done
    round=$((round + 1))
done
