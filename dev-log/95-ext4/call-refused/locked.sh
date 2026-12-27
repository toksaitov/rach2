#!/bin/sh
# locked.sh TREE OUT TAG: the guests of locked.c on the lockdep kernels
# OUT/k/TAG.64 and OUT/k/TAG.32, made with locked.patch: beside a load, and
# with memory refused for as long as each place waits. once-disk swaps to the
# disk without the pool of compressed pages, once-v to once-w put the volume's
# file on another file system. TREE is a built tree, for its musl and its KRFFS
# tools. The consoles stay in OUT/r/locked-BITS-MODE.log.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
if [ "$1" = guest ]; then
    o=$2/r/locked-$4-$5
    q=qemu-system-x86_64 mem=256
    [ "$4" = 64 ] || q=qemu-system-i386
    extra=
    case $5 in
    vain*) mem=1024 ;;
    once-disk) extra=zswap.enabled=0 ;;
    once-*) extra=l.on=${5#once-} ;;
    esac
    trap 'rm -f "$o.ext4" "$o.swap" "$o.fat"' EXIT
    cp --sparse=always "$2/r/locked.ext4" "$o.ext4"
    cp --sparse=always "$2/r/locked.swap" "$o.swap"
    truncate -s 64M "$o.fat"
    mkfs.vfat -F 32 "$o.fat" > /dev/null
    timeout "${LIMIT:-150}" "$q" -nodefaults -accel kvm -cpu max -smp 2 -m $mem -kernel "$2/k/$3.$4" \
        -append "rach2.framefail rach2.loglevel=4 l.mode=$5 $extra" -initrd "$2/r/locked-$4.root" \
        -drive "file=$o.ext4,format=raw,if=virtio,cache=unsafe" \
        -drive "file=$o.swap,format=raw,if=virtio,cache=unsafe" \
        -drive "file=$o.fat,format=raw,if=virtio,cache=unsafe" \
        -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 ||
        echo "locked: $4 $5: qemu ended $?"
    exit 0
fi
T=$(cd "$1" && pwd) out=$2 tag=$3 modes=${MODES:-once once-disk once-v once-t once-o once-w vain-files vain-rest}
mkdir -p "$out/r"
for bits in 64 32; do
    case $bits in
    64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
    esac
    o=$out/r/locked-$bits
    "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
        -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu -Wl,-z,max-page-size=0x1000 \
        -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/locked.c" "$m/lib/libc.a" \
        "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root"
    truncate -s 4M "$o.root"
    "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
    STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
done
rm -rf "$out/files" "$out/r/locked.ext4" "$out/r/locked.swap"
mkdir "$out/files"
truncate -s 48M "$out/files/volume"
"${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext2 -b 4096 -F "$out/files/volume"
truncate -s 256M "$out/r/locked.ext4"
"${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext4 -b 4096 -d "$out/files" -F "$out/r/locked.ext4"
rm -rf "$out/files"
truncate -s 256M "$out/r/locked.swap"
chmod 600 "$out/r/locked.swap"
mkswap "$out/r/locked.swap" > /dev/null
for mode in $modes; do
    printf "guest $out $tag %s $mode\n" ${BITS:-64 32}
done | xargs -P "${JOBS:-6}" -L1 sh "$0"
for bits in ${BITS:-64 32}; do
    for mode in $modes; do
        echo "== $bits $mode"
        tr -d '\r' < "$out/r/locked-$bits-$mode.log" | grep -aE '^LOCKED|trial:|panic|BUG|lockdep:' || :
    done
done
