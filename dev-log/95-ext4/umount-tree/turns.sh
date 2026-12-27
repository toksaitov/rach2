#!/bin/sh
# turns.sh TREE OUT LINUX FIRST SEEDS TURNS WHOLE TAG...: guests with turns.c as
# their process 1 on the kernel LINUX, a bzImage, and on each kernel
# OUT/k/TAG.64 and OUT/k/TAG.32, all at once. TREE is a built tree, for its musl
# and its KRFFS tools; the four numbers are those of /turns. For each kernel it
# prints how many seeds went as on Linux and the first turn at which each other
# one parted from it. The consoles stay in OUT/r/turns-TAG-BITS.log. With
# PROG=names the guests run names.c, and the files are OUT/r/names-*; APART=1
# is that program's control.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
P=${PROG:-turns}
if [ "$1" = guest ]; then
    o=$2/r/$P-$4-$5
    timeout "${LIMIT:-100}" qemu-system-x86_64 -nodefaults -accel kvm -cpu max -smp 2 -m 256 \
        -kernel "$3" -append "$6" -initrd "$2/r/$P-$5.root" -vga none -display none \
        -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 || echo "turns: $4, $5: qemu ended $?"
    grep -aq '^TURNS end' "$o.log" || echo "turns: $4, $5: the guest did not end"
    exit 0
fi
T=$(cd "$1" && pwd) out=$2 linux=$3
shift 3
mkdir -p "$out/r"
echo "$1 $2 $3 $4 ${APART:-0}" > "$out/r/$P.list"
shift 4
for bits in 64 32; do
    case $bits in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    o=$out/r/$P-$bits
    "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
        -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/$P.c" "$m/lib/libc.a" \
        "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /t\nfile 0644 /turns %s\nfile 0755 /sbin/init %s\n' \
        "$out/r/$P.list" "$o" > "$o.list"
    rm -f "$o.root"
    truncate -s 4M "$o.root"
    "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
done
d=$(mktemp -d "$out/r/linux.XXXXXX")
trap 'rm -rf "$d"' EXIT
chmod 0755 "$d"
mkdir "$d/tmp" "$d/t" "$d/proc" "$d/dev"
cp "$out/r/$P-64" "$d/init"
cp "$out/r/$P.list" "$d/turns"
(cd "$d" && find . | cpio -o -H newc -R 0:0 2> /dev/null) > "$out/r/$P-linux.root"
sh "$0" guest "$out" "$linux" linux linux "console=ttyS0 quiet panic=-1" &
for tag in "$@"; do
    for bits in 64 32; do
        sh "$0" guest "$out" "$out/k/$tag.$bits" "$tag" "$bits" "rach2.loglevel=3" &
    done
done
wait
for tag in "$@"; do
    for bits in 64 32; do
        echo "== $tag $bits"
        python3 -I "$S/parted.py" "$out/r/$P-linux-linux.log" "$out/r/$P-$tag-$bits.log"
    done
done
