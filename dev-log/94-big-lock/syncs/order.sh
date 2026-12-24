#!/bin/sh
# order.sh KERNEL...: the requests a disk of the type FS, ext2, vfat or krffs, by
# default the first, gets under writes.c on each of
# build.sh's KERNELs, such as old64 or new32, twice, compared by order.py; then
# the type's check of the disk. RUNS changes how often. TREE and W are as for last-reads/guest.sh.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/syncs}
ID=11111111-2222-3333-4444-555555555555
FS=${FS:-ext2}
mkdir -p "$W/r"
compile() {
    case $1 in
    64) cc=x86_64-elf-gcc m=$TREE/build/x86_64/vendor-work/musl/install ;;
    *) cc=i686-elf-gcc m=$TREE/vendor/musl/install ;;
    esac
    o=$W/r/order-$1
    # shellcheck disable=SC2046
    $cc -m"$1" -std=gnu11 -static -nostdlib -nostartfiles -O1 -w -isystem "$m/include" \
        -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" \
        "$S/writes.c" "$m/lib/libc.a" $($cc -m"$1" -print-libgcc-file-name) "$m/lib/crtn.o" || return 1
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
    rm -f "$o.root" && truncate -s 4M "$o.root" && "$TREE/build/krffs/mkfs.krffs" "$o.root" > /dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$TREE/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
}
run() {
    o=$W/r/order-$1-$2 q=qemu-system-x86_64 bits=64
    case $1 in *32) q=qemu-system-i386 bits=32 ;; esac
    rm -f "$o.disk" && truncate -s 64M "$o.disk" && : > "$o.requests"
    case $FS in
    ext2) /usr/sbin/mke2fs -q -t ext2 -b 4096 -U $ID -E hash_seed=$ID -F "$o.disk" 2> /dev/null ;;
    vfat) /usr/sbin/mkfs.fat -F 32 --invariant "$o.disk" > /dev/null ;;
    krffs) "$TREE/build/krffs/mkfs.krffs" "$o.disk" > /dev/null ;;
    esac
    timeout 60 $q -nodefaults -accel kvm -cpu max -smp 4 -m 512 -kernel "$W/k/$1" -append "rounds=1 panic=-1 fs=$FS" \
        -initrd "$W/r/order-$bits.root" -blockdev "driver=file,filename=$o.disk,node-name=f" \
        -blockdev "driver=file,filename=$o.requests,node-name=l" \
        -blockdev driver=blklogwrites,file=f,log=l,node-name=e -device virtio-blk-pci,drive=e \
        -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 || echo "order: $1: qemu ended $?"
    tr -d '\r' < "$o.log" | sed '1,/^begun all 1/d' | grep -a '^writes' > "$o.second"
    tr -d '\r' < "$o.log" | grep -aE '^writes|panic: stopped' > "$o.text"
    grep -aE 'wrong:|panic' "$o.text"
    case $FS in
    ext2) /usr/sbin/e2fsck -fn "$o.disk" ;;
    vfat) /usr/sbin/fsck.fat -n "$o.disk" ;;
    krffs) "$TREE/build/krffs/fsck.krffs" "$o.disk" ;;
    esac > "$o.fsck" 2>&1 || echo "order: $1: the check of the disk: $?"
    rm -f "$o.disk"
}
compile 64 & a=$!
compile 32 & b=$!
wait $a && wait $b || exit 1
for k in "$@"; do for n in $(seq "${RUNS:-2}"); do run "$k" "$n" & done; done
wait
set -- $(for k in "$@"; do for n in $(seq "${RUNS:-2}"); do echo "$k-$n $W/r/order-$k-$n.requests $W/r/order-$k-$n.text"; done; done)
python3 -I "$S/order.py" "$@"
