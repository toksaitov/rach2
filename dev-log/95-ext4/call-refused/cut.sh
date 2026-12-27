#!/bin/sh
# cut.sh OUT TAG BITS WORDS: one guest with cut.c as its init on the kernel
# OUT/k/TAG.BITS; WORDS go on the kernel's line, the load first, as
# "c.load=cache c.time=12". BITS is 64, 32, or mixed for the i386 program on the
# x86-64 kernel. It prints the program's lines and any panic, and leaves the
# console in OUT/r/cut-TAG-BITS-LOAD.log. MEM is the memory in MiB, 256 unless
# set, and LIMIT the seconds the guest may take.
#
# With BITS `build` and a built tree as TAG it makes the roots and the volume.
# With BITS `linux` it runs the x86-64 program on the Linux whose bzImage is
# TAG, with its modules in the directory MODULES, as
# /nix/store/HASH-linux-6.18.67-modules/lib/modules/6.18.67.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$S" rev-parse --show-toplevel)
R=$1/r
if [ "$3" = build ]; then
    T=$(cd "$2" && pwd)
    mkdir -p "$R/files"
    for bits in 64 32; do
        case $bits in
        64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
        *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
        esac
        o=$R/cut-$bits
        "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
            -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/cut.c" \
            "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
        printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
        rm -f "$o.root"
        truncate -s 4M "$o.root"
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
    done
    yes "a line of the big file" | head -c 320M > "$R/files/big" # no holes, which need no cache
    rm -f "$R/cut.disk"
    truncate -s 384M "$R/cut.disk"
    "${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext2 -b 4096 -d "$R/files" -F "$R/cut.disk"
    rm -rf "$R/files"
    exit
fi
load=${4#c.load=}
tag=$2 words="rach2.loglevel=4 $4"
case $3 in
linux)
    q=qemu-system-x86_64 kernel=$2 tag=linux words="console=ttyS0 quiet panic=-1 $4"
    rm -rf "$R/linux"
    mkdir -p "$R/linux/m"
    cp "$R/cut-64" "$R/linux/init"
    n=0
    for m in lib/crc/crc16 fs/mbcache fs/jbd2/jbd2 fs/ext4/ext4 drivers/virtio/virtio_ring \
        drivers/virtio/virtio drivers/virtio/virtio_pci_legacy_dev \
        drivers/virtio/virtio_pci_modern_dev drivers/virtio/virtio_pci drivers/block/virtio_blk; do
        xz -dc "$MODULES/kernel/$m.ko.xz" > "$R/linux/m/$n.ko"
        n=$((n + 1))
    done
    root=$R/linux.initrd
    (cd "$R/linux" && find . | cpio -o -H newc --quiet) > "$root"
    ;;
32) q=qemu-system-i386 kernel=$1/k/$2.32 root=$R/cut-32.root ;;
mixed) q=qemu-system-x86_64 kernel=$1/k/$2.64 root=$R/cut-32.root ;;
*) q=qemu-system-x86_64 kernel=$1/k/$2.64 root=$R/cut-64.root ;;
esac
o=$R/cut-$tag-$3-${load%% *}
python3 "$top/tests/system/guest_limit.py" "${LIMIT:-60}" "$o.stopped" "$q" -nodefaults -accel kvm -cpu max \
    -smp 4 -m "${MEM:-256}" -kernel "$kernel" -append "$words" -initrd "$root" \
    -drive "file=$R/cut.disk,format=raw,if=virtio,cache=unsafe,snapshot=on" \
    -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 ||
    echo "cut: $tag, $3: qemu ended $?: $(tail -n 1 "$o.qemu")"
echo "== cut on $tag, $3: $4"
tr -d '\r' < "$o.log" | grep -aE '^CUT |panic|BUG|lockdep:' || echo "cut: no line of the program"
