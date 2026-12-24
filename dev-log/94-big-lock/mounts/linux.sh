#!/bin/sh
# linux.sh BZIMAGE PROGRAM OUT "WORDS": PROGRAM as process 1 on Linux, as guest.sh does on Rach2
t=$(mktemp -d "${TMPDIR:-/tmp}/linux.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
mkdir -p "$t/r/proc" "$t/r/sys" "$t/r/dev" "$t/r/tmp" "$t/r/mnt"
cp lx "$t/r/init"; cp "$2" "$t/r/prog"; cp img "$t/r/img"
(cd "$t/r" && find . | cpio -o -H newc 2>/dev/null) >"$t/cpio"
timeout "${LIMIT:-90}" qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp "${SMP:-4}" -m "${MEM:-512}" \
    -kernel "$1" -append "console=ttyS0 quiet panic=-1 $4" -initrd "$t/cpio" -serial "file:$3" -display none -no-reboot </dev/null
