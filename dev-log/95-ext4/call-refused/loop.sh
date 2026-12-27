#!/bin/sh
# loop.sh OUT TAG BITS LOW WORDS: one guest with loop.c as its init on the kernel
# OUT/k/TAG.BITS, the image files on a volume of the type LOW; WORDS go on the
# kernel's line, the load last, as c.load=burst. It prints the program's lines,
# any panic and how many writes and flushes of the loop device failed, and
# leaves the console in OUT/r/loop-TAG-BITS-LOW-LOAD.log and what the trial
# kernel wrote in .inj. MEM is the memory in MiB, 256 unless set, and LIMIT the
# seconds the guest may take. OVER is the type of the volume under an overlay,
# ext4 unless set.
# With LOW `build` and a built tree as TAG it makes the root and the volumes.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$S" rev-parse --show-toplevel)
R=$1/r
if [ "$4" = build ]; then
    T=$(cd "$2" && pwd)
    mkdir -p "$R/files"
    for bits in 64 32; do
        case $bits in
        64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
        *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
        esac
        o=$R/loop-$bits
        "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
            -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" "$S/loop.c" \
            "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" "$m/lib/crtn.o"
        printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
        rm -f "$o.root"
        truncate -s 4M "$o.root"
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
    done
    volume() { # TYPE FILE SIZE
        rm -f "$2"
        truncate -s "$3" "$2"
        case $1 in
        ext*) "${MKE2FS:-/usr/sbin/mke2fs}" -q -t "$1" -b 4096 -F "$2" ;;
        vfat) mkfs.vfat -F 32 "$2" > /dev/null ;;
        exfat) mkfs.exfat "$2" > /dev/null ;;
        krffs) "$T/build/krffs/mkfs.krffs" "$2" > /dev/null ;;
        esac
    }
    for type in ext4 ext2 vfat exfat krffs; do
        volume "$type" "$R/files/up.$type" 36M
        volume "$type" "$R/low.$type" 96M
    done
    yes "a line of the big file" | head -c 160M > "$R/files/big"
    rm -f "$R/images.disk"
    truncate -s 420M "$R/images.disk"
    "${MKE2FS:-/usr/sbin/mke2fs}" -q -t ext2 -b 4096 -d "$R/files" -F "$R/images.disk"
    rm -rf "$R/files"
    exit
fi
load=$(printf %s "${5#*c.load=}" | tr ' =' '--')
o=$R/loop-$2-$3-$4-$load
case $3 in
64) q=qemu-system-x86_64 ;;
*) q=qemu-system-i386 ;;
esac
trap 'rm -f "$o.disk"' EXIT
case $4 in
tmpfs | overlay) disk=${OVER:-ext4} ;;
*) disk=$4 ;;
esac
cp --sparse=always "$R/low.$disk" "$o.disk"
python3 "$top/tests/system/guest_limit.py" "${LIMIT:-60}" "$o.stopped" "$q" -nodefaults -accel kvm -cpu max \
    -smp 2 -m "${MEM:-256}" -kernel "$1/k/$2.$3" -append "$5 c.low=$4" -initrd "$R/loop-$3.root" \
    -drive "file=$R/images.disk,format=raw,if=virtio,cache=unsafe,snapshot=on" \
    -drive "file=$o.disk,format=raw,if=virtio,cache=unsafe" -debugcon "file:$o.inj" \
    -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 ||
    echo "loop: $4 on $2, $3: qemu ended $?: $(tail -n 1 "$o.qemu")"
echo "== loop on $4, $2, $3: $5"
tr -d '\r' < "$o.log" | grep -aE '^LOOP |panic|BUG|lockdep:' || echo "loop: no line of the program"
echo "failed in the device: $(grep -ac 'loop.*the sync failed\|loop.*short by' "$o.log")"
