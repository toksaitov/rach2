#!/bin/sh
# run.sh PROG KERNEL..: PROG, a .c file beside this one, as the init of a guest
# of four processors on each KERNEL of memory-files/build.sh in $W/k, such as
# base64, base32 or basedep, side by side; prints its lines and the kernel's
# complaints. The guest has a FAT, an exFAT and an ext2 disk, and a FAT and an
# exFAT USB stick that take SLOW ms for a request, 200 without it. With LOG the
# first two disks' requests are written to $W/r/NAME/*.requests, and the volumes
# are checked at the end. With ROOT=ext2 the guest starts from an ext2 disk, the
# last before the sticks, and not from a KRFFS image in memory, whose nodes move
# under the big lock. TREE is a built tree, for its musl and KRFFS tools.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/other-volumes}
T=${TREE:-$(git -C "$S" rev-parse --show-toplevel)}
SLOW=${SLOW:-200}
prog=$1
shift
mkdir -p "$W/g" "$W/r"

# make_image KIND FILE: an empty volume of 64 MiB
make_image() {
    rm -f "$2"
    truncate -s 64M "$2"
    case $1 in
    fat) mkfs.vfat -F 32 -s 1 -i 12345678 "$2" > /dev/null ;;
    exfat) mkfs.exfat -c 4096 -L V --volume-serial=0x12345678 "$2" > /dev/null 2>&1 ||
        mkfs.exfat "$2" > /dev/null ;;
    ext2) mke2fs -q -b 4096 "$2" 2> /dev/null ;;
    esac
}

# one_prog BITS CC FLAG MUSL: the static program and a KRFFS root with it
one_prog() {
    o=$W/g/$prog$1
    # shellcheck disable=SC2046
    $2 "$3" -static -nostdlib -nostartfiles -O2 -Wall -isystem "$4/include" -I "$S" -o "$o" \
        "$4/lib/crt1.o" "$4/lib/crti.o" "$S/$prog.c" "$4/lib/libc.a" \
        $($2 "$3" -print-libgcc-file-name) "$4/lib/crtn.o" || return 1
    if [ -n "$ROOT" ]; then
        rm -rf "$o.root"
        mkdir -p "$o.root/sbin" "$o.root/dev" "$o.root/proc" "$o.root/sys" "$o.root/tmp"
        cp "$o" "$o.root/sbin/init"
        rm -f "$o.part"
        mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -d "$o.root" "$o.part" 48M || return 1
        rm -rf "$o.root"
        return
    fi
    printf 'dir 0755 /sbin\ndir 0755 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    dd if=/dev/zero of="$o.krffs" bs=1M count=8 status=none
    "$T/build/krffs/mkfs.krffs" "$o.krffs" > /dev/null &&
        "$T/build/krffs/stageimage.krffs" "$o.list" "$o.krffs" > /dev/null
}

# run KERNEL: one guest; a kernel named 32 runs as a 32-bit machine
run() {
    d=$W/r/$prog-$1
    q=qemu-system-x86_64 root=64
    case $1 in *32) q=qemu-system-i386 root=32 ;; esac
    rm -rf "$d"
    mkdir -p "$d"
    for i in fat exfat ext2 slowfat slowexfat; do
        make_image "${i#slow}" "$d/$i"
    done
    set --
    for i in fat exfat; do
        if [ -n "$LOG" ]; then
            : > "$d/$i.log"
            set -- "$@" -blockdev "driver=file,filename=$d/$i,node-name=f$i" \
                -blockdev "driver=file,filename=$d/$i.log,node-name=l$i" \
                -blockdev "driver=blklogwrites,file=f$i,log=l$i,node-name=$i" \
                -device "virtio-blk-pci,drive=$i"
        else
            set -- "$@" -drive "file=$d/$i,format=raw,if=virtio,cache=unsafe"
        fi
    done
    set -- "$@" -drive "file=$d/ext2,format=raw,if=virtio,cache=unsafe"
    if [ -n "$ROOT" ]; then
        truncate -s 52M "$d/root"
        echo "2048,98304,L" | sfdisk -q "$d/root" > /dev/null
        dd if="$W/g/$prog$root.part" of="$d/root" bs=1M seek=1 conv=notrunc status=none
        set -- "$@" -drive "file=$d/root,format=raw,if=virtio,cache=unsafe"
        boot="rach2.root=/dev/disk3p1 $APPEND"
    else
        set -- "$@" -initrd "$W/g/$prog$root.krffs"
        boot=$APPEND
    fi
    timeout "${LIMIT:-110}" $q -accel kvm -cpu max -smp 4 -m "${MEM:-512}" -kernel "$W/k/${d##*-}" \
        -append "$boot" "$@" -device qemu-xhci \
        -drive "file=$d/slowfat,format=raw,if=none,id=s1,cache=unsafe,throttling.iops-total=$((1000 / SLOW))" \
        -drive "file=$d/slowexfat,format=raw,if=none,id=s2,cache=unsafe,throttling.iops-total=$((1000 / SLOW))" \
        -device usb-storage,drive=s1 -device usb-storage,drive=s2 \
        -display none -serial "file:$d/log" -no-reboot > "$d/qemu" 2>&1 || echo "run: $prog on ${d##*-}: qemu ended $?"
    tr -d '\r' < "$d/log" > "$d/text"
    if [ -n "$LOG" ]; then
        fsck.vfat -n "$d/fat" > "$d/fat.fsck" 2>&1 || echo "run: ${d##*-}: fsck.vfat $?"
        fsck.exfat -n "$d/exfat" > "$d/exfat.fsck" 2>&1 || echo "run: ${d##*-}: fsck.exfat $?"
        for i in fat exfat; do
            python3 -I "$S/../kernel-threads/requests.py" "$d/$i.log" > "$d/$i.requests"
            echo "${d##*-} $i: $(head -n 1 "$d/$i.requests")" >> "$d/text.log"
        done
        cat "$d/text.log"
    fi
    rm -f "$d/fat" "$d/exfat" "$d/ext2" "$d/root" "$d/slowfat" "$d/slowexfat" "$d"/*fat.log
}

one_prog 64 x86_64-elf-gcc -m64 "$T/build/x86_64/vendor-work/musl/install" &
a=$!
one_prog 32 i686-elf-gcc -m32 "$T/vendor/musl/install" &
b=$!
wait $a || exit 1
wait $b || exit 1
for k in "$@"; do
    run "$k" &
done
wait
for k in "$@"; do
    echo "== $k"
    grep -aE "^$prog|panic|lockdep:|^ report|^fuse:" "$W/r/$prog-$k/text"
done
