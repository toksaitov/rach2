#!/bin/sh
# places.sh TREE OUT LINUX TAG...: a guest with places.c as its process 1 on the
# kernel LINUX, a bzImage, and on each kernel OUT/k/TAG.64 and OUT/k/TAG.32,
# made with places.patch, all at once. TREE is a built tree, for its musl and
# its KRFFS tools. It prints the program's lines; the consoles stay in
# OUT/r/places-TAG-BITS.log.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
if [ "$1" = guest ]; then
    o=$2/r/places-$4-$5
    trap 'rm -f "$o.ext4" "$o.fat"' EXIT
    truncate -s 64M "$o.ext4" "$o.fat"
    "${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext4 -b 4096 -F "$o.ext4"
    "${MKFAT:-/usr/sbin/mkfs.fat}" -F 32 "$o.fat" > /dev/null
    timeout "${LIMIT:-90}" qemu-system-x86_64 -nodefaults -accel kvm -cpu max -smp 2 -m 256 \
        -kernel "$3" -append "$6" -initrd "$2/r/places-$5.root" \
        -drive "file=$o.ext4,format=raw,if=virtio,cache=unsafe" \
        -drive "file=$o.fat,format=raw,if=virtio,cache=unsafe" -vga none -display none \
        -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 || echo "places: $4, $5: qemu ended $?"
    exit 0
fi
T=$(cd "$1" && pwd) out=$2 linux=$3
shift 3
mkdir -p "$out/r"
for bits in 64 32; do
    case $bits in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    o=$out/r/places-$bits
    "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
        -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/places.c" "$m/lib/libc.a" \
        "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\ndir 0755 /fat\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root"
    truncate -s 4M "$o.root"
    "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
done
d=$(mktemp -d "$out/r/linux.XXXXXX")
trap 'rm -rf "$d"' EXIT
chmod 0755 "$d"
mkdir "$d/tmp" "$d/mnt" "$d/fat" "$d/proc" "$d/dev"
cp "$out/r/places-64" "$d/init"
(cd "$d" && find . | cpio -o -H newc -R 0:0 2> /dev/null) > "$out/r/places-linux.root"
sh "$0" guest "$out" "$linux" linux linux "console=ttyS0 quiet panic=-1" &
for tag in "$@"; do
    for bits in 64 32; do
        sh "$0" guest "$out" "$out/k/$tag.$bits" "$tag" "$bits" "rach2.loglevel=5" &
    done
done
wait
for one in linux-linux $(for tag in "$@"; do echo "$tag-64" "$tag-32"; done); do
    tr -d '\r' < "$out/r/places-$one.log" | grep -aE '^PLACES|panic' | sed "s/^/$one: /"
done
