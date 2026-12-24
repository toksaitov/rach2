#!/bin/sh
# races.sh TAG: races.c as the init of a guest on TAG's three kernels, which
# ../attributes/build.sh makes with hold.py, once with the protections and once
# with the word race=off, all six at once. Prints what each found, with a panic
# or a report of the lock checker. W holds the kernels and the results; TREE is
# a built tree, for its musl.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/attributes}
T=${TREE:-$(git -C "$S" rev-parse --show-toplevel)}
tag=${1:?usage: races.sh TAG}
mkdir -p "$W/r"

# compile BITS: the static program and an ext2 root of 32 MiB with it
compile() {
    case $1 in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    d=$W/r/root-$1
    rm -rf "$d" && mkdir -p "$d/sbin" "$d/dev" "$d/proc" "$d/sys" || return 1
    # shellcheck disable=SC2046
    $cc -m"$1" -std=gnu11 -static -nostdlib -nostartfiles -O1 -w -isystem "$m/include" \
        -Wl,-z,max-page-size=0x1000 -o "$d/sbin/init" "$m/lib/crt1.o" "$m/lib/crti.o" \
        "$S/races.c" "$m/lib/libc.a" $($cc -m"$1" -print-libgcc-file-name) "$m/lib/crtn.o" &&
        /usr/sbin/mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -F -d "$d" "$W/r/part-$1" 32M
}

# run KERNEL WORD: one guest, whose root is partition 1 of its disk
run() {
    o=$W/r/races-$tag$1-$2 bits=64 q=qemu-system-x86_64
    case $1 in 32) bits=32 q=qemu-system-i386 ;; esac
    rm -f "$o.disk" && truncate -s 34M "$o.disk" && printf '2048,65536,L\n' | /usr/sbin/sfdisk -q "$o.disk"
    dd if="$W/r/part-$bits" of="$o.disk" bs=1M seek=1 conv=notrunc status=none
    timeout -s KILL "${LIMIT:-60}" $q -nodefaults -display none -accel kvm -cpu host -smp 3 -m 1G -no-reboot \
        -kernel "$W/k/$tag$1" -append "console=ttyS0 loglevel=5 rach2.root=ext2 race=$2" \
        -drive "file=$o.disk,format=raw,if=virtio,cache=unsafe" -serial "file:$o.log" < /dev/null > "$o.qemu" 2>&1 ||
        echo "races: qemu ended $?" >> "$o.log"
    dd if="$o.disk" of="$o.part" bs=1M skip=1 status=none
    /usr/sbin/debugfs -R 'cat /out' "$o.part" > "$o" 2> /dev/null
    rm -f "$o.disk" "$o.part"
}

compile 64 & a=$!
compile 32 & b=$!
wait $a && wait $b || exit 1
for k in 64 32 dep; do run $k on & run $k off & done
wait
for w in on off; do
    for k in 64 32 dep; do
        echo "== $k, the protections $w"
        cat "$W/r/races-$tag$k-$w"
        grep -aE 'panic|lockdep:|BUG|lockup|qemu ended' "$W/r/races-$tag$k-$w.log"
    done
done
