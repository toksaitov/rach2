#!/bin/sh
# run.sh OUT TREE LINUX TUN TAG...: tunpack.c as init of one guest after the
# other on the kernels OUT/k/TAG, whose names end in 64 or 32, and, for the TAG
# linux, on the bzImage LINUX with its module TUN, a tun.ko.xz. TREE is a built
# tree, for its musl and its KRFFS tools. ROUNDS is 3 unless given.
set -e
S=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$S" rev-parse --show-toplevel)
O=$1 T=$2 linux=$3 module=$4
shift 4
mkdir -p "$O/m" "$O/dev"
for bits in 64 32; do
    case $bits in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    o=$O/tunpack$bits
    "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
        -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/tunpack.c" \
        "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root"
    truncate -s 4M "$o.root"
    "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
done
cp "$O/tunpack64" "$O/init"
xz -dc "$module" > "$O/m/tun.ko"
(cd "$O" && printf 'init\ndev\nm\nm/tun.ko\n' | cpio -o -H newc --quiet > linux.root)
for tag in "$@"; do
    q=qemu-system-x86_64 k=$O/k/$tag words="rach2.loglevel=4"
    case $tag in
    linux) k=$linux root=$O/linux.root words="console=ttyS0 quiet panic=-1" ;;
    *32) root=$O/tunpack32.root q=qemu-system-i386 ;;
    *) root=$O/tunpack64.root ;;
    esac
    python3 "$top/tests/system/guest_limit.py" 40 "$O/$tag.stopped" "$q" -nodefaults -accel kvm \
        -cpu max -smp 2 -m 512 -kernel "$k" -append "$words t.rounds=${ROUNDS:-3}" -initrd "$root" \
        -vga none -display none -serial "file:$O/$tag.log" -no-reboot < /dev/null > "$O/$tag.qemu" 2>&1 ||
        echo "run: $tag: qemu ended $?"
    tr -d '\r' < "$O/$tag.log" | grep -aE '^TUN|panic:' | sed "s/^/$tag: /"
done
