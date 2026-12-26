#!/bin/sh
# run.sh NAME KERNEL ROOT SMP MEM WORDS [DISK...]: one guest; its console in
# l/NAME.log. ROOT is r/ROOT.root, and one that ends in -32 is the i686 system.
# LIMIT is its time in seconds. The disks are not written unless
# SNAP=,snapshot=off; THR=,throttling.bps-total=N holds each to N bytes a second.
set -eu
cd "$(dirname "$0")"; mkdir -p l d
n=$1 k=$2 r=$3 s=$4 m=$5 w=$6; shift 6; d=; i=0
case $r in *-32) q=qemu-system-i386 ;; *) q=qemu-system-x86_64 ;; esac
for f in "$@"; do d="$d -drive file=$f,format=raw,if=none,id=d$i,cache=unsafe${THR:-}${SNAP:-,snapshot=on} -device ide-hd,drive=d$i,bus=a.$i"; i=$((i + 1)); done
rm -f "l/$n.log" "l/$n.stopped"
# shellcheck disable=SC2086
python3 -I ./guest_limit.py "${LIMIT:-200}" "l/$n.stopped" $q -nodefaults -accel kvm -cpu host -smp "$s" -m "$m" -device ahci,id=a $d -kernel "$k" -initrd "r/$r.root" -append "console=ttyS0 panic=-1 $w" -serial "file:l/$n.log" -vga none -display none -no-reboot < /dev/null > "l/$n.qemu" 2>&1 || echo "$n: qemu ended $?: $(tail -n 1 "l/$n.qemu")"
