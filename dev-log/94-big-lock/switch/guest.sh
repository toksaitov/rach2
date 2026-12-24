#!/bin/sh
# guest.sh KERNEL PROGRAM OUT [WORDS]: PROGRAM as process 1 on KERNEL, ours or a
# Linux bzImage, in a guest of 4 processors on the processors CORES of the host;
# OUT gets the serial port's text. The program powers the guest off, and LIMIT
# seconds (50) stop it otherwise. MEM is its memory in MiB. Run it in a tree with
# build/krffs; the scratch goes under TMPDIR.
top=$(git rev-parse --show-toplevel) || exit 1
t=$(mktemp -d "${TMPDIR:-/tmp}/guest.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
case $1 in
*bzImage)
    mkdir -p "$t/r/proc" "$t/r/sys" "$t/r/dev" "$t/r/tmp"
    cp "$2" "$t/r/init"
    (cd "$t/r" && find . | cpio -o -H newc 2>/dev/null) >"$t/root"
    words="console=ttyS0 quiet panic=-1 $4" ;;
*)
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
    truncate -s 4M "$t/root" && "$top/build/krffs/mkfs.krffs" "$t/root" >/dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$top/build/krffs/stageimage.krffs" "$t/list" "$t/root" >/dev/null || exit 1
    words="panic=0 $4" ;;
esac
timeout "${LIMIT:-50}" taskset -c "${CORES:?the four processors of the host to use}" \
    qemu-system-x86_64 -nodefaults -accel kvm -cpu host,invtsc=on,pmu=on -smp 4 -m "${MEM:-512}" \
    -mem-prealloc -kernel "$1" -append "$words" -initrd "$t/root" -serial "file:$3" \
    -display none -no-reboot </dev/null || echo "guest.sh: $3: stopped, $?"
