#!/bin/sh
# bindpath.sh TREE OUT TAG...: the guests of bindpath.c on the kernels OUT/k/TAG.64
# and OUT/k/TAG.32, made with bindpath.patch, for a 64-bit program, a 32-bit one
# and a 32-bit one on the 64-bit kernel. TREE is a built tree, for its musl and
# its KRFFS tools. It prints what each guest found; the consoles stay in
# OUT/r/bindpath-TAG-BITS.log.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
if [ "$1" = guest ]; then
    o=$2/r/bindpath-$3-$4
    root=$4 kernel=64 q=qemu-system-x86_64
    case $4 in
    32) kernel=32 q=qemu-system-i386 ;;
    mixed) root=32 ;;
    esac
    trap 'rm -f "$o.ext4"' EXIT
    truncate -s 64M "$o.ext4"
    "${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext4 -b 4096 -F "$o.ext4"
    timeout "${LIMIT:-150}" "$q" -nodefaults -accel kvm -cpu max -smp 2 -m 256 -kernel "$2/k/$3.$kernel" \
        -append "rach2.framefail rach2.loglevel=3" -initrd "$2/r/bindpath-$root.root" \
        -drive "file=$o.ext4,format=raw,if=virtio,cache=unsafe" \
        -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 ||
        echo "bindpath: $3, $4: qemu ended $?"
    grep -aq '^BIND end' "$o.log" || echo "bindpath: $3, $4: the guest did not end"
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
    o=$out/r/bindpath-$bits
    "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
        -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu -Wl,-z,max-page-size=0x1000 \
        -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/bindpath.c" "$m/lib/libc.a" \
        "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root"
    truncate -s 4M "$o.root"
    "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
done
for tag in "$@"; do
    printf "guest $out $tag %s\n" 64 32 mixed
done | xargs -P "${JOBS:-3}" -L1 sh "$0"
for tag in "$@"; do
    for bits in 64 32 mixed; do
        echo "== $tag $bits"
        tr -d '\r' < "$out/r/bindpath-$tag-$bits.log" | grep -aE '^BIND|panic|BUG|WARN' || :
    done
done
