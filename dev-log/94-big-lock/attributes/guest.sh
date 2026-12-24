#!/bin/sh
# guest.sh compare PROG OLD NEW: PROG's lines on the kernels OLD and NEW of
#     build.sh, x86-64, i686 and the i686 program on x86-64; prints what differs
# guest.sh each PROG TAG: PROG on TAG's three kernels, and e2fsck of each disk
# guest.sh writes TAG..: the disk's requests under writes.c, twice a kernel
# The programs are the .c files beside this one, or in PROGS, each the init of a
# guest under KVM with an ext2 of 64 MiB. TREE is a built tree, for its musl and
# its KRFFS tools; the guests' logs are $W/r/NAME/log.
S=$(cd "$(dirname "$0")" && pwd)
P=${PROGS:-$S}
W=${W:-/tmp/attributes}
T=${TREE:-$(git -C "$S" rev-parse --show-toplevel)}
MKE2FS=${MKE2FS:-/usr/sbin/mke2fs}
E2FSCK=${E2FSCK:-/usr/sbin/e2fsck}
ID=11111111-2222-3333-4444-555555555555
mkdir -p "$W/g" "$W/r"

# one_prog NAME BITS CC FLAG MUSL: the static program and a KRFFS root with it
one_prog() {
    o=$W/g/$1$2
    # shellcheck disable=SC2046
    $3 "$4" -static -nostdlib -nostartfiles -O2 -isystem "$5/include" -o "$o" \
        "$5/lib/crt1.o" "$5/lib/crti.o" "$P/$1.c" "$5/lib/libc.a" \
        $($3 "$4" -print-libgcc-file-name) "$5/lib/crtn.o" || return 1
    printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    dd if=/dev/zero of="$o.krffs" bs=1M count=8 status=none
    "$T/build/krffs/mkfs.krffs" "$o.krffs" > /dev/null &&
        "$T/build/krffs/stageimage.krffs" "$o.list" "$o.krffs" > /dev/null
}

# prog NAME: both architectures of it
prog() {
    one_prog "$1" 64 x86_64-elf-gcc -m64 "$T/build/x86_64/vendor-work/musl/install" & a=$!
    one_prog "$1" 32 i686-elf-gcc -m32 "$T/vendor/musl/install" & b=$!
    wait $a && wait $b
}

# run NAME KERNEL ROOT: one guest; a kernel named 32 runs as a 32-bit machine
run() {
    d=$W/r/$1
    q=qemu-system-x86_64
    case $2 in *32) q=qemu-system-i386 ;; esac
    rm -rf "$d"
    mkdir -p "$d"
    truncate -s 64M "$d/ext"
    "$MKE2FS" -q -t ext2 -b 4096 -U $ID -E hash_seed=$ID -F "$d/ext" 2> /dev/null
    disk="driver=file,filename=$d/ext,node-name=e"
    log=
    if [ -n "$LOG" ]; then
        : > "$d/requests"
        disk="driver=file,filename=$d/ext,node-name=f"
        log="-blockdev driver=file,filename=$d/requests,node-name=l
             -blockdev driver=blklogwrites,file=f,log=l,node-name=e"
    fi
    # shellcheck disable=SC2086
    timeout 90 $q -accel kvm -cpu max -smp "${CPUS:-4}" -m 512 -kernel "$W/k/$2" \
        -initrd "$W/g/$3.krffs" -blockdev "$disk" $log -device virtio-blk-pci,drive=e \
        -display none -serial "file:$d/log" -no-reboot > "$d/qemu" 2>&1 ||
        echo "guest: $1: qemu ended $?"
    tr -d '\r' < "$d/log" > "$d/text"
}

# requests NAME: a digest of the kind, place and length of the disk's requests
requests() {
    python3 -I - "$W/r/$1/requests" << 'END'
import hashlib
import struct
import sys

raw = open(sys.argv[1], "rb").read()
_, _, count, size = struct.unpack_from("<QQQI", raw, 0)
at, out = size, []
for _ in range(count):
    sector, length, flags, _ = struct.unpack_from("<QQQQ", raw, at)
    at += size + (0 if flags & 4 else length * size)
    out.append("%d %d %d" % (flags, sector, length))
flushes = sum(e.startswith("1 ") for e in out)
print(len(out) - flushes, "writes,", flushes, "flushes,",
      hashlib.sha256("\n".join(out).encode()).hexdigest()[:12])
END
}

case $1 in
compare)
    prog "$2" || exit 1
    for k in "$3" "$4"; do
        run "$2-$k-64" "${k}64" "${2}64" &
        run "$2-$k-32" "${k}32" "${2}32" &
        run "$2-$k-3264" "${k}64" "${2}32" &
    done
    wait
    for a in 64 32 3264; do
        for k in "$3" "$4"; do
            grep -a "^$2" "$W/r/$2-$k-$a/text" > "$W/r/$2-$k-$a/lines"
        done
        echo "== $a: $(wc -l < "$W/r/$2-$3-$a/lines") and $(wc -l < "$W/r/$2-$4-$a/lines") lines"
        diff "$W/r/$2-$3-$a/lines" "$W/r/$2-$4-$a/lines"
    done
    ;;
each)
    prog "$2" || exit 1
    run "$2-64" "${3}64" "${2}64" &
    run "$2-32" "${3}32" "${2}32" &
    run "$2-dep" "${3}dep" "${2}64" &
    wait
    for a in 64 32 dep; do
        echo "== $a"
        grep -aE "^$2|panic|lockdep:|^ report" "$W/r/$2-$a/text"
        "$E2FSCK" -fn "$W/r/$2-$a/ext" > "$W/r/$2-$a/fsck" 2>&1
        echo "e2fsck $?"
    done
    ;;
writes)
    shift
    prog writes || exit 1
    LOG=1
    for k in "$@"; do
        for a in 64 32; do
            for n in 1 2; do
                run "writes-$k$a-$n" "$k$a" "writes$a" &
            done
        done
    done
    wait
    for k in "$@"; do
        for a in 64 32; do
            for n in 1 2; do
                echo "$k$a run $n: $(requests "writes-$k$a-$n")"
            done
        done
    done
    ;;
*)
    echo "usage: guest.sh compare PROG OLD NEW | each PROG TAG | writes TAG.." >&2
    exit 2
    ;;
esac
