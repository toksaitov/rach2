#!/bin/sh
# writes.sh TAG..: the requests that an ext2 disk gets under writes.c, by QEMU's
# log of them, twice on each of the x86-64 and i686 kernels TAG64 and TAG32 in
# $W/k: their count, and a digest of their kinds, places and lengths in order;
# then e2fsck. TREE_BUILT has the built musl and tools; the requests are in
# $W/r/writes-TAG-N.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/kernel-threads}
T=${TREE_BUILT:?}
ID=11111111-2222-3333-4444-555555555555
mkdir -p "$W/g" "$W/r"

mkfs() { /sbin/mkfs.ext2 -q -b 4096 -U $ID -E hash_seed=$ID -F "$1" 2> /dev/null; }

prog() {
    o=$W/g/writes$1
    # shellcheck disable=SC2046
    $2 "$3" -static -nostdlib -nostartfiles -O2 -Wall -isystem "$4/include" -o "$o" \
        "$4/lib/crt1.o" "$4/lib/crti.o" "$S/writes.c" "$4/lib/libc.a" \
        $($2 "$3" -print-libgcc-file-name) "$4/lib/crtn.o" || return 1
    truncate -s 4M "$o.image"
    mkfs "$o.image"
    printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\nfile 0644 /image %s\n' "$o" "$o.image" > "$o.list"
    dd if=/dev/zero of="$o.krffs" bs=1M count=16 status=none
    "$T/build/krffs/mkfs.krffs" "$o.krffs" > /dev/null &&
        "$T/build/krffs/stageimage.krffs" "$o.list" "$o.krffs" > /dev/null
}

run() {
    d=$W/r/writes-$1
    q=qemu-system-x86_64
    case $2 in *32) q=qemu-system-i386 ;; esac
    rm -rf "$d"
    mkdir -p "$d"
    truncate -s 64M "$d/ext"
    mkfs "$d/ext"
    : > "$d/ext.log"
    timeout 90 $q -accel kvm -cpu max -smp 4 -m 512 -nodefaults -kernel "$W/k/$2" -initrd "$W/g/$3.krffs" \
        -blockdev "driver=file,filename=$d/ext,node-name=f0" -blockdev "driver=file,filename=$d/ext.log,node-name=l0" \
        -blockdev driver=blklogwrites,file=f0,log=l0,node-name=e0 -device virtio-blk-pci,drive=e0 \
        -display none -serial "file:$d/log" -no-reboot > "$d/qemu" 2>&1 || echo "writes: $1: qemu ended $?"
    tr -d '\r' < "$d/log" > "$d/text"
    /sbin/e2fsck -fn "$d/ext" > "$d/fsck" 2>&1 || echo "writes: $1: e2fsck $?"
    python3 -I "$S/requests.py" "$d/ext.log" > "$d/ext.requests"
    rm -f "$d/ext" "$d/ext.log"
    echo "$1: $(head -n 1 "$d/ext.requests"); $(grep '^writes:' "$d/text" | tail -n 1)"
}

prog 64 x86_64-elf-gcc -m64 "$T/build/x86_64/vendor-work/musl/install" || exit 1
prog 32 i686-elf-gcc -m32 "$T/vendor/musl/install" || exit 1
for n in 1 2; do
    for k in "$@"; do
        run "${k}64-$n" "${k}64" writes64 &
        run "${k}32-$n" "${k}32" writes32 &
    done
done | sort
