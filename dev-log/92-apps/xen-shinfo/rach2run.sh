#!/bin/sh
# rach2run.sh KERNEL CPU SMP ACCEL: boot KERNEL with rach2.img beside this
# script, a KRFFS root whose /sbin/init is yieldprobe, and stamp each console
# line with the host's seconds. yieldprobe powers the guest off.
cd "$(dirname "$0")" || exit 1
timeout 1500 qemu-system-x86_64 -accel "$4" -machine q35 -cpu "$2" -smp "$3" -m 2048 \
    -nodefaults -no-reboot -display none -monitor none -serial stdio -net none \
    -kernel "$1" -initrd rach2.img -append "rach2.tscreliable" < /dev/null |
    tr -d '\r' | while IFS= read -r line; do printf '%s %s\n' "$(date +%s.%N | cut -c1-14)" "$line"; done
