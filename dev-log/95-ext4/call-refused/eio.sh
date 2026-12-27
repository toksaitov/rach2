#!/bin/sh
# eio.sh TREE OUT TAG...: the guests of eio.c on the kernels OUT/k/TAG.64 and
# OUT/k/TAG.32, made with eio.patch, for a 64-bit program, a 32-bit one and a
# 32-bit one on the 64-bit kernel, with the first request of each place refused
# and with none. TREE is a built tree, for its musl and its KRFFS tools. It
# prints what each guest found; the consoles stay in
# OUT/r/eio-TAG-BITS-HOW.log.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
if [ "$1" = guest ]; then
    o=$2/r/eio-$3-$4-$5
    root=$4 kernel=64 q=qemu-system-x86_64
    case $4 in
    32) kernel=32 q=qemu-system-i386 ;;
    mixed) root=32 ;;
    esac
    trap 'rm -f "$o.ext4" "$o.swap" "$o.stick"' EXIT
    truncate -s 64M "$o.ext4" "$o.stick"
    truncate -s 16M "$o.swap"
    "${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext4 -b 4096 -F "$o.ext4"
    "${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext4 -b 4096 -F "$o.stick"
    chmod 0600 "$o.swap"
    /usr/sbin/mkswap "$o.swap" > /dev/null
    : > "$o.log"
    (
        n=0
        while ! grep -aq '^EIO pull' "$o.log" && [ $n -lt 300 ]; do
            sleep 0.1
            n=$((n + 1))
        done
        echo device_del stick
        while ! grep -aq '^EIO end' "$o.log" && [ $n -lt 600 ]; do
            sleep 0.1
            n=$((n + 1))
        done
    ) | timeout "${LIMIT:-90}" "$q" -nodefaults -accel kvm -cpu max -smp 2 -m 256 -kernel "$2/k/$3.$kernel" \
        -append "eio.$5 rach2.loglevel=5" -initrd "$2/r/eio-$root.root" \
        -drive "file=$o.ext4,format=raw,if=virtio,cache=unsafe" \
        -drive "file=$o.swap,format=raw,if=virtio,cache=unsafe" \
        -drive "file=$o.stick,format=raw,if=none,id=stick,cache=unsafe" \
        -device qemu-xhci -device usb-storage,drive=stick,id=stick \
        -monitor stdio -vga none -display none -serial "file:$o.log" -no-reboot > "$o.qemu" 2>&1 ||
        echo "eio: $3, $4, $5: qemu ended $?"
    grep -aq '^EIO end' "$o.log" || echo "eio: $3, $4, $5: the guest did not end"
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
    o=$out/r/eio-$bits
    "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
        -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu -Wl,-z,max-page-size=0x1000 \
        -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/eio.c" "$m/lib/libc.a" \
        "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root"
    truncate -s 4M "$o.root"
    "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
done
for tag in "$@"; do
    for how in once none; do
        printf "guest $out $tag %s $how\n" 64 32 mixed
    done
done | xargs -P "${JOBS:-4}" -L1 sh "$0"
for tag in "$@"; do
    for log in "$out/r/eio-$tag-"*.log; do
        name=${log##*/eio-}
        tr -d '\r' < "$log" | grep -aE '^EIO|eio: place|panic|BUG' | grep -v '^EIO pull' | sed "s/^/${name%.log}: /"
    done
done
