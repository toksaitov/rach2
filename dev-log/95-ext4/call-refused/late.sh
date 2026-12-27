#!/bin/sh
# late.sh TREE OUT PROG TAG...: a guest with PROG, late or threads, as its
# process 1 on each kernel OUT/k/TAG.64 and OUT/k/TAG.32, those for late made
# with late.patch. TREE is a built tree, for its musl and its KRFFS tools. It
# prints the program's lines; the consoles stay in OUT/r/PROG-TAG-BITS.log.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
if [ "$1" = guest ]; then
    o=$2/r/$3-$4-$5
    trap 'rm -f "$o.ext4"' EXIT
    truncate -s 128M "$o.ext4"
    "${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext4 -b 4096 -F "$o.ext4"
    timeout "${LIMIT:-90}" qemu-system-x86_64 -nodefaults -accel kvm -cpu max -smp 2 -m 512 \
        -kernel "$2/k/$4.$5" -append "rach2.loglevel=5" -initrd "$2/r/$3-$5.root" \
        -drive "file=$o.ext4,format=raw,if=virtio,cache=unsafe" \
        -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 ||
        echo "late: $3, $4, $5: qemu ended $?"
    exit 0
fi
T=$(cd "$1" && pwd) out=$2 prog=$3
shift 3
mkdir -p "$out/r"
for bits in 64 32; do
    case $bits in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    o=$out/r/$prog-$bits
    "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
        -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu -Wl,-z,max-page-size=0x1000 \
        -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/$prog.c" "$m/lib/libc.a" \
        "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root"
    truncate -s 4M "$o.root"
    "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
done
for tag in "$@"; do
    printf "guest $out $prog $tag %s\n" 64 32
done | xargs -P "${JOBS:-4}" -L1 sh "$0"
for tag in "$@"; do
    for bits in 64 32; do
        tr -d '\r' < "$out/r/$prog-$tag-$bits.log" | grep -aE '^(LATE|THREADS)|panic' | sed "s/^/$tag-$bits: /"
    done
done
