#!/bin/sh
# states.sh DIR BOOTS PARALLEL KERNEL...: the five states of draw-wait.md, each
# KERNEL, a file of DIR, in turn, BOOTS times each and three times as often
# with no swap, on the host's KVM with the kernel's fake chip; DIR gets a log
# for each boot, which table.py DIR reads. A guest has all its memory from the
# start, since a busy host that finds a page at its first touch takes tens of ms
# for it, under whatever lock the guest holds. It powers off by itself or is
# stopped after 80 s. DIR also holds root.img, an image of busybox, drawer,
# gemforce, i915gemprobe and run.sh as its one init action, and swap3072 and
# swap128, disks of that many MiB with one swap partition each.
set -u
[ $# -ge 4 ] || { sed -n '2p' "$0" >&2; exit 2; }
cd "$1" || exit 2
boots=$2 parallel=$3
shift 3
boot='s=; [ "$3" = 0 ] || s="-drive file=swap$3,format=raw,if=virtio,snapshot=on,cache=unsafe${5:+,throttling.bps-total=$5}"
timeout 80 qemu-system-x86_64 -accel kvm -nodefaults -display none -no-reboot -cpu max -smp 2 -m 1024 -mem-prealloc \
    -device edu -kernel "$2" -initrd root.img -append "rach2.i915fake $4" $s -serial "file:$1.log" ||
    echo "states: $1: qemu exit $?" >&2'
n=0
while [ $((n += 1)) -le "$boots" ]; do
    for k in "$@"; do
        echo "slow-$k-$n $k 3072 gem=20,256 20000000"
        echo "free-$k-$n $k 3072 gem=12,256"
        echo "full-$k-$n $k 128 gem=12,500"
        echo "small-$k-$n $k 128 gem=probe"
        for i in a b c; do echo "none-$k-$n$i $k 0 gem=probe"; done
    done
done | nice -n 19 xargs -P "$parallel" -L 1 sh -c "$boot" boot
