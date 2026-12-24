#!/bin/sh
# races.sh TREE: races.c on TREE's three kernels with hold.py's holds, each the
# init of a q35 guest under KVM with the Intel driver's fake chip at 00:05.0, an
# ext2 disk, a swap disk and two disks on the virtio INTx line; then what i686
# and the lock checker's kernel answer otherwise than x86-64. BUILT=1 leaves out
# the build, ROWS=abc runs those rows alone. PROG=buffers runs buffers.c on the
# kernels TAG64, TAG32 and TAGdep of $W/k, without a build. TREE_BUILT has the
# built musl and tools; the logs are $W/r/PROG-K/text.
S=$(cd "$(dirname "$0")" && pwd)
export W="${W:-/tmp/kernel-threads}"
T=${TREE_BUILT:?}
P=${PROG:-races}
KT=${TAG:-hold}
[ -n "$BUILT$PROG" ] || sh "$S/build.sh" "$1" hold "$S/hold.py" || exit 1
mkdir -p "$W/g" "$W/r"

# prog BITS CC FLAG MUSL: the static program and a KRFFS root with it
prog() {
    o=$W/g/$P$1
    # shellcheck disable=SC2046
    $2 "$3" -static -nostdlib -nostartfiles -O2 -Wall -isystem "$4/include" -o "$o" \
        "$4/lib/crt1.o" "$4/lib/crti.o" "$S/$P.c" "$4/lib/libc.a" \
        $($2 "$3" -print-libgcc-file-name) "$4/lib/crtn.o" || return 1
    printf 'dir 0755 /sbin\ndir 0755 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    dd if=/dev/zero of="$o.krffs" bs=1M count=8 status=none
    "$T/build/krffs/mkfs.krffs" "$o.krffs" > /dev/null &&
        "$T/build/krffs/stageimage.krffs" "$o.list" "$o.krffs" > /dev/null
}

# run K KERNEL ROOT QEMU: one guest
run() {
    d=$W/r/$P-$1
    rm -rf "$d"
    mkdir -p "$d"
    truncate -s 32M "$d/ext2"
    /sbin/mkfs.ext2 -q -F -b 4096 "$d/ext2"
    truncate -s 256M "$d/swap"
    chmod 600 "$d/swap"
    /sbin/mkswap "$d/swap" > /dev/null
    truncate -s 64M "$d/busy" "$d/idle"
    timeout "${LIMIT:-100}" "$4" -M q35 -accel kvm -cpu max -smp 4 -m 512 -nodefaults \
        -kernel "$W/k/$2" -append "rach2.i915fake ${ROWS:+rows=$ROWS}" -initrd "$W/g/$3.krffs" \
        -device edu,addr=5 \
        -drive "file=$d/ext2,format=raw,if=none,id=a,cache=unsafe" -device virtio-blk-pci,drive=a,addr=7 \
        -drive "file=$d/swap,format=raw,if=none,id=b,cache=unsafe" -device virtio-blk-pci,drive=b,addr=8 \
        -drive "file=$d/busy,format=raw,if=none,id=c" -device virtio-blk-pci,drive=c,addr=9,vectors=0 \
        -drive "file=$d/idle,format=raw,if=none,id=e" -device virtio-blk-pci,drive=e,addr=a,vectors=0 \
        -display none -serial "file:$d/log" -no-reboot > "$d/qemu" 2>&1 || echo "races: $1: qemu ended $?"
    tr -d '\r' < "$d/log" > "$d/text"
    rm -f "$d/ext2" "$d/swap" "$d/busy" "$d/idle"
    sed -n 's/^races: //p; /panic/p; /lockdep: /p' "$d/text" > "$W/$P.$1"
}

prog 64 x86_64-elf-gcc -m64 "$T/build/x86_64/vendor-work/musl/install" || exit 1
prog 32 i686-elf-gcc -m32 "$T/vendor/musl/install" || exit 1
run 64 ${KT}64 ${P}64 qemu-system-x86_64 &
run 32 ${KT}32 ${P}32 qemu-system-i386 &
run dep ${KT}dep ${P}64 qemu-system-x86_64 &
wait
cat "$W/$P.64"
for k in 32 dep; do
    if diff "$W/$P.64" "$W/$P.$k"; then echo "$k: the same"; fi
done
