#!/bin/sh
# short.sh TREE OUT TAG [PLACE...]: the guests of short.c on the kernels
# OUT/k/TAG.64 and OUT/k/TAG.32, made with short.patch, one for each PLACE, all
# unless named, and for each of a 64-bit program, a 32-bit one and a 32-bit one
# on the 64-bit kernel, JOBS at once, 6 unless set. TREE is a built tree, for its
# musl and its KRFFS tools. It prints every row that is not whole and the count
# of those that are; the consoles stay in OUT/r/short-TAG-BITS-PLACE.log.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
if [ "$1" = guest ]; then
    o=$2/r/short-$3-$4-$5
    root=$4 kernel=64 q=qemu-system-x86_64
    case $4 in
    32) kernel=32 q=qemu-system-i386 ;;
    mixed) root=32 ;;
    esac
    trap 'rm -f "$o.ext4" "$o.fat" "$o.exfat"' EXIT
    truncate -s 64M "$o.ext4" "$o.fat" "$o.exfat"
    "${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext4 -b 4096 -F "$o.ext4"
    mkfs.vfat -F 32 "$o.fat" > /dev/null
    mkfs.exfat "$o.exfat" > /dev/null
    timeout "${LIMIT:-60}" "$q" -nodefaults -accel kvm -cpu max -smp 2 -m 256 -kernel "$2/k/$3.$kernel" \
        -append "rach2.framefail rach2.loglevel=3 short.place=$5" -initrd "$2/r/short-$root.root" \
        -drive "file=$o.ext4,format=raw,if=virtio,cache=unsafe" \
        -drive "file=$o.fat,format=raw,if=virtio,cache=unsafe" \
        -drive "file=$o.exfat,format=raw,if=virtio,cache=unsafe" \
        -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 ||
        echo "short: $5 on $3, $4: qemu ended $?"
    grep -aq '^SHORT end' "$o.log" || echo "short: $5 on $3, $4: the guest did not end"
    exit 0
fi
T=$(cd "$1" && pwd) out=$2 tag=$3
shift 3
[ $# -gt 0 ] || set -- ext4 FAT32 exFAT KRFFS tmpfs overlay fuse-cached fuse-back fuse-direct
mkdir -p "$out/r"
for bits in 64 32; do
    case $bits in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    o=$out/r/short-$bits
    "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
        -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu -Wl,-z,max-page-size=0x1000 \
        -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/short.c" "$m/lib/libc.a" \
        "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root"
    truncate -s 4M "$o.root"
    "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
done
rm -f "$out/r/short-$tag-"*.log
for place in "$@"; do
    printf "guest $out $tag %s $place\n" 64 32 mixed
done | xargs -P "${JOBS:-6}" -L1 sh "$0"
for log in "$out/r/short-$tag-"*.log; do
    name=${log##*/short-"$tag"-}
    tr -d '\r' < "$log" | grep -aE '^SHORT|panic|BUG' | sed "s/^/${name%.log}: /"
done > "$out/r/short-$tag.txt"
grep -v ' 0 short, 0 failed, 0 wrong\|SHORT end$' "$out/r/short-$tag.txt" || :
echo "short: $tag: $(grep -c ' 0 short, 0 failed, 0 wrong' "$out/r/short-$tag.txt") rows whole"
