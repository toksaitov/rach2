#!/bin/sh
# sync.sh OUT TAG BITS WORDS: one guest with sync.c as its init on the kernel
# OUT/k/TAG.BITS, with WORDS on the kernel's line. BITS is 64 or 32, or `linux`
# for the Linux that `sync.sh OUT TREE build` made of tests/system/ext4's guest.
# Two volumes of SIZE, 256M unless set, are on disks that write RATE bytes a
# second, 64 MiB unless set. It prints the program's lines and what e2fsck says
# of both. TREE is a built tree, for its musl, its KRFFS tools and mkcpio.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$S" rev-parse --show-toplevel)
R=$1/r
if [ "$3" = build ]; then
    T=$(cd "$2" && pwd)
    mkdir -p "$R"
    for bits in 64 32; do
        case $bits in
        64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
        *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
        esac
        o=$R/sync-$bits
        "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -Wall -Wno-unused-result \
            -isystem "$m/include" -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" \
            "$S/sync.c" "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
        printf 'dir 0755 /sbin\ndir 0755 /a\ndir 0755 /b\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
        rm -f "$o.root"
        truncate -s 4M "$o.root"
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
    done
    MKCPIO=$T/build/tools/wifi/mkcpio sh "$top/tests/system/ext4/mklinux.sh" "$R/linux" "$R/sync-64"
    exit
fi
q=qemu-system-x86_64 kernel=$1/k/$2.$3 root=$R/sync-$3.root words=rach2.loglevel=4
case $3 in
32) q=qemu-system-i386 ;;
linux) kernel=$R/linux/vmlinuz root=$R/linux/initrd words="console=ttyS0 quiet panic=-1" ;;
esac
case $4 in *s.fs=ext2*) fs=ext2 ;; *s.fs=ext3*) fs=ext3 ;; *) fs=ext4 ;; esac
o=$R/sync-$2-$3-$fs
trap 'rm -f "$o.a" "$o.b"' EXIT
for disk in a b; do
    rm -f "$o.$disk"
    truncate -s "${SIZE:-256M}" "$o.$disk"
    /usr/sbin/mke2fs -q -t $fs -b 4096 -F "$o.$disk"
done
slow=cache=unsafe,throttling.bps-write=${RATE:-67108864}
ended=0
python3 "$top/tests/system/guest_limit.py" "${LIMIT:-100}" "$o.stopped" "$q" -nodefaults -accel kvm -cpu max \
    -smp "${CPUS:-4}" -m "${MEM:-768}" -kernel "$kernel" -append "$words $4" -initrd "$root" \
    -drive "file=$o.a,format=raw,if=virtio,$slow" -drive "file=$o.b,format=raw,if=virtio,$slow" \
    -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 || ended=$?
echo "== sync on $2, $3, $fs: $4"
[ $ended -eq 0 ] || echo "qemu ended with $ended: $(tail -n 1 "$o.qemu")"
tr -d '\r' < "$o.log" | grep -aE '^SYNC |panic|BUG|lockdep:|INFO: task' || echo "no line of the program"
for disk in a b; do
    /usr/sbin/e2fsck -fn "$o.$disk" > "$o.fsck" 2>&1 || echo "e2fsck of $disk: $(tail -n 2 "$o.fsck")"
done
