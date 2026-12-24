#!/bin/sh
# guest.sh each PROG TAG: PROG on TAG's three kernels of build.sh.
# guest.sh compare PROG OLD NEW: PROG's lines on the kernels OLD and NEW, as an
# x86-64 program, an i686 one and the i686 one on x86-64; prints what differs.
# The programs are the .c files beside this one, each the init of a guest under
# KVM that powers off at its end. MEM is the guest's memory in MiB, 512 without
# it, and DISK the size in MiB of an empty disk, none without it, a swap area
# with SWAP. TREE is a built tree, for its musl and its KRFFS tools; the logs
# are $W/r/NAME/text.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/memory-files}
T=${TREE:-$(git -C "$S" rev-parse --show-toplevel)}
mkdir -p "$W/g" "$W/r"

# one_prog NAME BITS CC FLAG MUSL: the static program and a KRFFS root with it
one_prog() {
    o=$W/g/$1$2
    # shellcheck disable=SC2046
    $3 "$4" -static -nostdlib -nostartfiles -O2 -Wall -isystem "$5/include" -o "$o" \
        "$5/lib/crt1.o" "$5/lib/crti.o" "$S/$1.c" "$5/lib/libc.a" \
        $($3 "$4" -print-libgcc-file-name) "$5/lib/crtn.o" || return 1
    printf 'dir 0755 /sbin\ndir 0755 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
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
    disk=
    if [ -n "$DISK" ]; then
        truncate -s "${DISK}M" "$d/disk"
        [ -z "$SWAP" ] || /sbin/mkswap "$d/disk" > /dev/null 2>&1
        disk="-drive file=$d/disk,format=raw,if=virtio,cache=unsafe"
    fi
    # shellcheck disable=SC2086
    timeout "${LIMIT:-90}" $q -accel kvm -cpu max -smp "${CPUS:-4}" -m "${MEM:-512}" \
        -kernel "$W/k/$2" -append "$APPEND" -initrd "$W/g/$3.krffs" $disk \
        -display none -serial "file:$d/log" -no-reboot > "$d/qemu" 2>&1 ||
        echo "guest: $1: qemu ended $?"
    tr -d '\r' < "$d/log" > "$d/text"
    rm -f "$d/disk"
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
    done
    ;;
*)
    echo "usage: guest.sh each PROG TAG | compare PROG OLD NEW" >&2
    exit 2
    ;;
esac
