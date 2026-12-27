#!/bin/sh
# handed.sh TREE OUT TAG...: the guests of handed.c on the kernels OUT/k/TAG.64
# and OUT/k/TAG.32, made with handed.patch, for a 64-bit program and a 32-bit
# one, with the large requests of a delivery refused and with none. TREE is a
# built tree, for its musl and its KRFFS tools. It prints what each guest lost;
# the consoles stay in OUT/r/handed-TAG-BITS-HOW.log.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
if [ "$1" = guest ]; then
    o=$2/r/handed-$3-$4-$5
    case $4 in
    32) q=qemu-system-i386 ;;
    *) q=qemu-system-x86_64 ;;
    esac
    timeout "${LIMIT:-240}" "$q" -nodefaults -accel kvm -cpu max -smp 2 -m 256 -kernel "$2/k/$3.$4" \
        -append "handed.$5 rach2.loglevel=3" -initrd "$2/r/handed-$4.root" -vga none -display none \
        -serial "file:$o.log" -no-reboot > "$o.qemu" 2>&1 || echo "handed: $3, $4, $5: qemu ended $?"
    grep -aq '^HANDED end' "$o.log" || echo "handed: $3, $4, $5: the guest did not end"
    exit 0
fi
T=$(cd "$1" && pwd) out=$2
shift 2
mkdir -p "$out/r"
for bits in 64 32; do
    case $bits in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    o=$out/r/handed-$bits
    "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
        -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu -Wl,-z,max-page-size=0x1000 \
        -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/handed.c" "$m/lib/libc.a" \
        "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root"
    truncate -s 4M "$o.root"
    "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
done
for tag in "$@"; do
    for how in refuse none; do
        printf "guest $out $tag %s $how\n" 64 32
    done
done | xargs -P "${JOBS:-4}" -L1 sh "$0"
for tag in "$@"; do
    for log in "$out/r/handed-$tag-"*.log; do
        name=${log##*/handed-}
        tr -d '\r' < "$log" | grep -aE '^HANDED|panic|BUG' | grep -v '^HANDED end' |
            sed "s/^HANDED/${name%.log}:/"
    done
done
