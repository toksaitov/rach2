#!/bin/sh
# run.sh KERNEL ARCH OUT [WORD...]: boot KERNEL, of ARCH (x86_64 or i686),
# under KVM with four processors and 2 GiB, on the root OUT/../root-ARCH.img,
# whose /sbin/init is wsinit, and a fresh ext2 disk of 512 MiB, with a tap in
# a network namespace of this user's; ping the guest every 50 ms from the
# boot to its power-off. The console goes to OUT/serial.log and ping's
# replies to OUT/ping.log; the disk is removed at the end. WORDs go on the
# boot line, as wsinit.c says.
set -eu
K=$(readlink -f "$1") A=$2 O=$(readlink -f "$3")
shift 3
case $A in
    x86_64) Q=qemu-system-x86_64 ;;
    i686) Q=qemu-system-i386 ;;
    *) echo "run: unknown arch $A" >&2; exit 2 ;;
esac
R=$(dirname "$O")/root-$A.img
mkdir -p "$O"
trap 'rm -f "$O/disk.img"' EXIT
truncate -s 512M "$O/disk.img"
mke2fs -q -t ext2 -F -b 4096 -O none,filetype,sparse_super,large_file "$O/disk.img"
# shellcheck disable=SC2016 # the namespace's shell expands them
unshare -rn sh -c '
    O=$1 Q=$2 K=$3 R=$4
    shift 4
    ip link set lo up && ip tuntap add dev tap0 mode tap &&
        ip addr add 10.77.0.1/24 dev tap0 && ip link set tap0 up || exit 1
    timeout 1200 "$Q" -enable-kvm -cpu host -smp 4 -m 2048 -kernel "$K" -initrd "$R" \
        -append "console=ttyS0 rach2.ifaddr=52:54:00:6d:61:01,10.77.0.2/24 $*" \
        -drive file="$O/disk.img",format=raw,if=virtio,cache=unsafe \
        -netdev tap,id=t0,ifname=tap0,script=no,downscript=no \
        -device virtio-net-pci,netdev=t0,mac=52:54:00:6d:61:01 \
        -serial file:"$O/serial.log" -display none -no-reboot -monitor none &
    q=$!
    ping -D -O -n -i 0.05 -W 1 10.77.0.2 > "$O/ping.log" 2>&1 &
    p=$!
    wait $q || echo "run: qemu exited $?" >&2
    kill $p 2> /dev/null || :
    wait $p 2> /dev/null || :' sh "$O" "$Q" "$K" "$R" "$@"
# From the first reply on: the replies, the requests by their numbers, which
# -O prints for a request with no reply too, and the longest time between
# two replies.
awk '{ s = $0; if (!sub(/.*icmp_seq=/, "", s)) next; sub(/ .*/, "", s); s += 0; if (s > seq) seq = s }
     /bytes from/ { t = substr($1, 2, length($1) - 2) + 0; if (!n) first = s
         if (n && t - last > gap) { gap = t - last; at = last }; last = t; n++ }
     END { printf "run: ping: %d replies to the %d requests from the first reply on, the longest gap %.3f s after %.3f\n",
         n, seq - first + 1, gap, at }' "$O/ping.log"
