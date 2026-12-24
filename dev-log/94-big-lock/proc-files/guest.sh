#!/bin/sh
# guest.sh PROG TAG [KIND...]: PROG.c of this directory as the init of a guest on
# TAG's kernels of build.sh, all at once: 64, 32 and dep, or the KINDs. Its lines,
# with a panic's and the lock checker's, are left in $W/r/PROG-TAG-KIND and
# printed. The root is a KRFFS image, and for `start` an ext2 partition, as an
# installed system has. TREE is a built tree, for its musl and its KRFFS tools.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/proc-files}
T=${TREE:-$(git -C "$S" rev-parse --show-toplevel)}
prog=$1 tag=$2
shift 2
mkdir -p "$W/r"

# compile BITS: the static program $W/r/PROG-BITS
compile() {
    case $1 in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    # shellcheck disable=SC2046
    $cc -m"$1" -std=gnu11 -static -nostdlib -nostartfiles -O1 -w -isystem "$m/include" \
        -Wl,-z,max-page-size=0x1000 -o "$W/r/$prog-$1" "$m/lib/crt1.o" "$m/lib/crti.o" \
        "$S/$prog.c" "$m/lib/libc.a" $($cc -m"$1" -print-libgcc-file-name) "$m/lib/crtn.o"
}

# krffs BITS OUT: an image with the program as its init, for -initrd
krffs() {
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$W/r/$prog-$1" > "$2.list"
    rm -f "$2" && truncate -s 4M "$2" && "$T/build/krffs/mkfs.krffs" "$2" > /dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$2.list" "$2" > /dev/null
}

# ext2 BITS OUT: a disk whose first partition is an ext2 root with the same
ext2() {
    rm -rf "$2.tree" && mkdir -p "$2.tree/sbin" "$2.tree/proc" "$2.tree/sys" "$2.tree/dev" "$2.tree/tmp"
    cp "$W/r/$prog-$1" "$2.tree/sbin/init"
    truncate -s 63M "$2.fs" && mke2fs -q -t ext2 -b 4096 -O none,filetype,sparse_super -F -d "$2.tree" "$2.fs"
    truncate -s 64M "$2" && echo "2048,,83" | sfdisk -q "$2" && dd if="$2.fs" of="$2" bs=1M seek=1 conv=notrunc status=none
    rm -rf "$2.tree" "$2.fs"
}

# run KIND: one guest
run() {
    bits=64 q=qemu-system-x86_64 o=$W/r/$prog-$tag-$1
    [ "$1" != 32 ] || { bits=32 q=qemu-system-i386; }
    if [ "$prog" = start ]; then
        ext2 $bits "$o.root" && set -- "$1" -append rach2.root=ext2 -drive "file=$o.root,format=raw,if=virtio,cache=unsafe"
    else
        krffs $bits "$o.root" && set -- "$1" -initrd "$o.root"
    fi
    kind=$1
    shift
    timeout "${LIMIT:-90}" $q -nodefaults -accel kvm -cpu max -smp "${CPUS:-4}" -m "${MEM:-512}" \
        -kernel "$W/k/$tag$kind" "$@" -device pci-testdev,addr=0x0a -device edu,addr=0x0b \
        -device virtio-gpu-pci,addr=0x0c -device bochs-display,addr=0x0d -netdev user,id=n \
        -device virtio-net-pci,netdev=n -vga none -display none -serial "file:$o.log" -no-reboot \
        < /dev/null > "$o.qemu" 2>&1 || echo "guest: $prog on $tag$kind: qemu ended $?"
    tr -d '\r' < "$o.log" | grep -aE "^($prog|file|free|[A-Z] )|panic:|lockdep:" > "$o"
    rm -f "$o.root" "$o.root.list"
}

compile 64 && compile 32 || exit 1
[ $# -gt 0 ] || set -- 64 32 dep
for k in "$@"; do run "$k" & done
wait
for k in "$@"; do
    echo "== $k"
    cat "$W/r/$prog-$tag-$k"
done
