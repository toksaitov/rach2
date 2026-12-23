#!/bin/sh
# guest.sh KERNEL PROGRAM OUT "WORDS": PROGRAM as process 1 on KERNEL, x86-64 or
# i686, with four processors; OUT gets the serial port's text. The guest ends
# itself, and at LIMIT seconds it is stopped.
krffs=${KRFFS:-$(git rev-parse --show-toplevel)/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/guest.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
printf 'dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
truncate -s 4M "$t/root" && "$krffs/mkfs.krffs" "$t/root" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/root" >/dev/null || exit 1
truncate -s 16M "$t/disk" && mke2fs -q -t ext2 -b 4096 -F "$t/disk" || exit 1
qemu=qemu-system-x86_64
timeout "${LIMIT:-90}" $qemu -nodefaults -accel kvm -cpu host,invtsc=on -smp "${SMP:-4}" -m "${MEM:-512}" \
    -kernel "$1" -append "panic=0 $4" -initrd "$t/root" \
    -drive "file=$t/disk,format=raw,if=virtio" -serial "file:$3" -display none -no-reboot \
    ${EXTRA:-} </dev/null
