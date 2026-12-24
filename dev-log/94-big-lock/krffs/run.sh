#!/bin/sh
# run.sh PROG KERNEL..: PROG, a .c file beside this one, as the init of a guest
# of four processors on each KERNEL of $W/k, such as base64, new32 or newdep,
# side by side; prints its lines and the kernel's complaints. The guest starts
# from a KRFFS image in memory and has a KRFFS volume of 16 MiB on its first
# disk. With ROOT=disk it starts from a KRFFS partition of its second disk. With
# LOG the requests of both disks are written to $W/r/NAME/*.requests, and the
# volumes are checked at the end. TREE is a built tree, for its musl and KRFFS
# tools.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/krffs}
T=${TREE:-$(git -C "$S" rev-parse --show-toplevel)}
prog=$1
shift
mkdir -p "$W/g" "$W/r"

# one_prog BITS CC FLAG MUSL: the static program and a KRFFS root with it
one_prog() {
    o=$W/g/$prog$1
    # shellcheck disable=SC2046
    $2 "$3" -static -nostdlib -nostartfiles -O2 -Wall -isystem "$4/include" -I "$S" -o "$o" \
        "$4/lib/crt1.o" "$4/lib/crti.o" "$S/$prog.c" "$4/lib/libc.a" \
        $($2 "$3" -print-libgcc-file-name) "$4/lib/crtn.o" || return 1
    printf 'dir 0755 /sbin\ndir 0755 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    dd if=/dev/zero of="$o.krffs" bs=1M count=16 status=none
    "$T/build/krffs/mkfs.krffs" "$o.krffs" > /dev/null &&
        "$T/build/krffs/stageimage.krffs" "$o.list" "$o.krffs" > /dev/null
}

# disk NAME FILE: the arguments of a disk, its requests logged with LOG
disk() {
    if [ -n "$LOG" ]; then
        : > "$2.log"
        echo "-blockdev driver=file,filename=$2,node-name=f$1" \
            "-blockdev driver=file,filename=$2.log,node-name=l$1" \
            "-blockdev driver=blklogwrites,file=f$1,log=l$1,node-name=$1" \
            "-device virtio-blk-pci,drive=$1"
    else
        echo "-drive file=$2,format=raw,if=virtio,cache=unsafe"
    fi
}

# run KERNEL: one guest; a kernel named 32 runs as a 32-bit machine
run() {
    d=$W/r/$prog$ROOT-$1
    q=qemu-system-x86_64 bits=64
    case $1 in *32) q=qemu-system-i386 bits=32 ;; esac
    rm -rf "$d"
    mkdir -p "$d"
    dd if=/dev/zero of="$d/vol" bs=1M count=16 status=none
    "$T/build/krffs/mkfs.krffs" "$d/vol" > /dev/null
    if [ "$ROOT" = disk ]; then
        truncate -s 20M "$d/root"
        echo "2048,32768,7f" | sfdisk -q "$d/root" > /dev/null
        dd if="$W/g/$prog$bits.krffs" of="$d/root" bs=1M seek=1 conv=notrunc status=none
        root="$(disk root "$d/root")"
        boot="rach2.root=/dev/disk1p1 $APPEND"
    else
        root="-initrd $W/g/$prog$bits.krffs"
        boot=$APPEND
    fi
    # shellcheck disable=SC2046,SC2086
    timeout "${LIMIT:-60}" $q -accel kvm -cpu max -smp "${CPUS:-4}" -m "${MEM:-512}" \
        -kernel "$W/k/$1" -append "$boot" $(disk vol "$d/vol") $root \
        -display none -serial "file:$d/log" -no-reboot > "$d/qemu" 2>&1 ||
        echo "run: $prog on $1: qemu ended $?"
    tr -d '\r' < "$d/log" > "$d/text"
    if [ -n "$LOG" ]; then
        for i in vol root; do
            [ -f "$d/$i.log" ] || continue
            python3 -I "$S/../kernel-threads/requests.py" "$d/$i.log" > "$d/$i.requests"
            [ $i = root ] && dd if="$d/root" of="$d/part" bs=1M skip=1 count=16 status=none &&
                mv "$d/part" "$d/root"
            "$T/build/krffs/fsck.krffs" "$d/$i" > "$d/$i.fsck" 2>&1
            echo "$1 $i: $(head -n 1 "$d/$i.requests"), fsck $?" >> "$d/logs"
        done
        rm -f "$d"/*.log
    fi
    [ -z "$KEEP" ] && rm -f "$d/vol" "$d/root"
}

one_prog 64 x86_64-elf-gcc -m64 "$T/build/x86_64/vendor-work/musl/install" &
a=$!
one_prog 32 i686-elf-gcc -m32 "$T/vendor/musl/install" &
b=$!
wait $a || exit 1
wait $b || exit 1
for k in "$@"; do
    run "$k" &
done
wait
for k in "$@"; do
    echo "== $k: $(grep -c "^$prog" "$W/r/$prog$ROOT-$k/text") lines"
    [ -n "$LOG" ] && cat "$W/r/$prog$ROOT-$k/logs"
    grep -aE "panic|lockdep:|^ report|BUG|fault" "$W/r/$prog$ROOT-$k/text" | head -20
done
