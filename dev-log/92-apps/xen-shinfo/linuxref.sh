#!/bin/sh
# linuxref.sh CPU SMP ACCEL: boot Debian's kernel, linuxref.vmlinuz, with the
# initramfs of linuxref-init, linuxref.initrd, both beside this script, and
# stamp each console line with the host's seconds. The guest powers off.
cd "$(dirname "$0")" || exit 1
timeout 1500 qemu-system-x86_64 -accel "$3" -machine q35 -cpu "$1" -smp "$2" -m 2048 \
    -nodefaults -no-reboot -display none -monitor none -serial stdio \
    -kernel linuxref.vmlinuz -initrd linuxref.initrd -append "console=ttyS0 quiet" < /dev/null |
    tr -d '\r' | while IFS= read -r line; do printf '%s %s\n' "$(date +%s.%N | cut -c1-14)" "$line"; done
