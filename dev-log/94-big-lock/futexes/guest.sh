#!/bin/sh
# guest.sh PROG ARG TAG [KIND...]: PROG.c of this folder with the argument ARG,
# in a guest of four processors on each of TAG's kernels of build.sh, all at
# once: 64, 32 and dep, or the KINDs. What the serial port prints is left in
# $W/r/PROG-ARG-TAG-KIND, and its rows are printed. name gets 128 MiB of memory
# and a swap disk of 1000 MiB. TREE is a built tree, for its musl and its KRFFS
# tools.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/futexes}
T=${TREE:-$(git -C "$S" rev-parse --show-toplevel)}
prog=$1 arg=$2 tag=$3
shift 3
[ $# -gt 0 ] || set -- 64 32 dep
mkdir -p "$W/r"

# compile NAME BITS: the static program $W/r/NAME-BITS
compile() {
    case $2 in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    # shellcheck disable=SC2046
    $cc -m"$2" -std=gnu11 -static -nostdlib -nostartfiles -O1 -w -isystem "$m/include" \
        -Wl,-z,max-page-size=0x1000 -o "$W/r/$1-$2.$$" "$m/lib/crt1.o" "$m/lib/crti.o" \
        "$S/$1.c" "$m/lib/libc.a" $($cc -m"$2" -print-libgcc-file-name) "$m/lib/crtn.o" &&
        mv "$W/r/$1-$2.$$" "$W/r/$1-$2"
}

# run KIND: one guest
run() {
    bits=64 o=$W/r/$prog-$arg-$tag-$1 mem=512 D=
    [ "$1" != 32 ] || bits=32
    if [ "$prog" = name ]; then
        mem=128 D="-drive file=$o.swap,format=raw,if=virtio"
        rm -f "$o.swap" && truncate -s 1000M "$o.swap" && chmod 600 "$o.swap" && mkswap "$o.swap" > /dev/null || return 1
    fi
    printf '%s\n' "$arg" > "$o.arg"
    printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\nfile 0755 /sbin/prog %s\nfile 0644 /sbin/arg %s\n' \
        "$W/r/init-$bits" "$W/r/$prog-$bits" "$o.arg" > "$o.list"
    rm -f "$o.root" && truncate -s 4M "$o.root" &&
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null || return 1
    # shellcheck disable=SC2086
    timeout "${LIMIT:-60}" qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m $mem \
        -kernel "$W/k/$tag$1" -initrd "$o.root" $D -serial stdio -display none -no-reboot \
        > "$o" 2>&1 < /dev/null
    echo "guest: qemu ended $?" >> "$o"
    rm -f "$o.root" "$o.list" "$o.arg" "$o.swap"
}

for b in 64 32; do compile init $b && compile "$prog" $b || exit 1; done
for k in "$@"; do run "$k" & done
wait
for k in "$@"; do
    echo "== $k"
    tr -d '\r' < "$W/r/$prog-$arg-$tag-$k" |
        grep -aE '^(name|holds|[a-zA-Z]): |lockdep: |race: |panic: (stopped|report)|init: status'
done
