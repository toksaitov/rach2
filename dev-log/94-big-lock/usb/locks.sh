#!/bin/sh
# locks.sh KERNEL PROGRAMS OUT: the eight loads on a kernel of `make ARCH=x86_64 rach2-lockdep`,
# with each report of the checker. Every guest ends with one made on purpose, `lockdep_inject`.
here=$(cd "$(dirname "$0")" && pwd)
kernel=$1 programs=$2 out=$3
mkdir -p "$out"
UVC=${UVC:-$(git -C "$here" rev-parse --show-toplevel)/tests/fixtures/uvcredir}
export UVC
load() {
    name=$1
    shift
    SHM=1 timeout 110 python3 "$here/usbguest.py" "$kernel" "$programs" "$out/$name.log" "$@" > "$out/$name.out" 2>&1
}
load pulls pulls 15 & load two two 8 & load input input 6 & wait
load drop pulls 5 rach2.msidrop=1 & load suspend suspend 2 & load shell shell 3 & wait
load hub hub 4 & load camera camera 5 & wait
for name in pulls two input drop suspend shell hub camera; do
    echo "== $name"
    grep -E "reclaimed,|WRONG|ended|pull [0-9]|camera:" "$out/$name.out" | cut -c1-230
    grep -a "lockdep: possible\|lockdep: sleeping\|lockdep: .*interrupts\| reports:" "$out/$name.log" | cut -c1-200
done
