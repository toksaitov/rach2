#!/bin/sh
# run.sh KERNEL OUT: boot the root ROOT (root.img, wbinit's) on KERNEL with
# the ext2 disk DISK under KVM, its writes throttled to BPS bytes a second;
# the console goes to OUT. Run from a copy in build/tmp/6626 beside the roots
# and disks.
K=$1; O=$2; cd "$(dirname "$0")"
exec timeout 900 qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m ${MEM:-16384} \
  -kernel "$K" -initrd ${ROOT:-root.img} -append "console=ttyS0 $APPEND" \
  -drive file=${DISK:-disk.img},format=raw,if=virtio,cache=unsafe,throttling.bps-write=${BPS:-70000000} \
  -serial file:"$O" -display none -no-reboot -net none -monitor none
