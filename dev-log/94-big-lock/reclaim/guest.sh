#!/bin/sh
# guest.sh TAG KERNEL PROGRAM ARG: PROGRAM.c of this directory, or ../DIR/PROGRAM,
# with ARG, in a guest of the kernel $W/k/TAGKERNEL, where KERNEL is 64, 32 or
# dep, the lock checker's of x86-64. The guest has $CPUS processors (4), $MEM MiB
# (256), an empty ext2 disk of $DISK MiB (64) as /dev/disk0 and a disk of $SWAP
# MiB (1024), which the program turns on as /dev/disk1; SWAP=0 is none. BUILT is
# a tree with musl and the KRFFS tools built. $T tells two guests of one kernel
# and program apart. It prints what the program printed.
S=$(cd "$(dirname "$0")" && pwd)
B=${BUILT:-$(git -C "$S" rev-parse --show-toplevel)}
W="${W:-/tmp/reclaim}"
tag=$1 kernel=$2 source=$3 arg=$4
program=${source##*/}
d="$W/r/$tag$kernel-$program-$T"
case $kernel in
32) cc=i686-elf-gcc m="$B/vendor/musl/install" bits=32 ;;
*) cc=x86_64-elf-gcc m="$B/build/x86_64/vendor-work/musl/install" bits=64 ;;
esac
rm -rf "$d"
mkdir -p "$d"
for p in init "$source"; do
    $cc -m$bits -static -nostdlib -nostartfiles -O1 -w -isystem "$m/include" -o "$d/${p##*/}" \
        "$m/lib/crt1.o" "$m/lib/crti.o" "$S/$p.c" "$m/lib/libc.a" \
        "$($cc -m$bits -print-libgcc-file-name)" "$m/lib/crtn.o" || exit 1
done
printf %s "$arg" > "$d/arg"
printf 'dir 0755 /sbin\ndir 0755 /mnt\ndir 1777 /tmp\nfile 0755 /sbin/init %s\nfile 0755 /sbin/prog %s\nfile 0644 /sbin/arg %s\n' \
    "$d/init" "$d/$program" "$d/arg" > "$d/list"
truncate -s 4M "$d/root"
truncate -s "${DISK:-64}M" "$d/disk"
"$B/build/krffs/mkfs.krffs" "$d/root" > /dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$B/build/krffs/stageimage.krffs" "$d/list" "$d/root" > /dev/null &&
    mke2fs -q -t ext2 -b 4096 -F "$d/disk" || exit 1
set -- -drive "file=$d/disk,format=raw,if=virtio,cache=unsafe"
if [ "${SWAP:-1024}" != 0 ]; then
    truncate -s "${SWAP:-1024}M" "$d/swap"
    chmod 600 "$d/swap"
    mkswap "$d/swap" > /dev/null
    set -- "$@" -drive "file=$d/swap,format=raw,if=virtio,cache=unsafe"
fi
timeout "${LIMIT:-120}" qemu-system-x86_64 -nodefaults -accel kvm -cpu "${CPU:-host}" \
    -smp "${CPUS:-4}" -m "${MEM:-256}" -kernel "$W/k/$tag$kernel" -append "panic=1 $APPEND" \
    -initrd "$d/root" "$@" -serial "file:$d/log" -display none -no-reboot < /dev/null ||
    echo "guest: qemu ended $?"
rm -f "$d/disk" "$d/swap"
tr -d '\r' < "$d/log" | grep -a -v '^<[4-7]>' | grep -a -v '^$'
