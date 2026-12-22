#!/bin/sh
# run.sh NAME KERNEL WORDS: boot ssinit.c's guest on KERNEL with WORDS on the
# kernel's line, in QEMU under KVM; the console goes to $OUT/NAME.out and the
# kernel's calls that each late start waited in to $OUT/NAME.stacks, OUT being
# build/tmp/6787 unless set. KERNEL.debug beside KERNEL gives gdb the names.
#
# The disk is in /dev/shm and goes at the end. It is on AHCI, with its writes
# held to WRITE_BPS bytes a second, 58000000 unless set, the LENOVO's rate, and
# IOPS requests a second when that is set: 6 GiB of data, then SWAP_GIB of
# swap, 4 unless set. MEMORY is the guest's, 4G unless
# set, and SMP its processors, 2 unless set. With FLUSH_MS the disk is
# served by ../punch-sync-counts/slownbd.py, which holds each flush so long, and
# FLUSH_PER_MIB ms more for each MiB written since the flush before.
# Run from the top of a clone whose x86-64 musl and KRFFS tools are built, or
# set MUSL and KRFFS to those of one that has them.
set -eu
name=$1 kernel=$2 words=$3
here=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-$PWD/build/tmp/6787}
MUSL=${MUSL:-build/x86_64/vendor-work/musl/install}
KRFFS=${KRFFS:-build/krffs}
rate=throttling.bps-write=${WRITE_BPS:-58000000}
[ -z "${IOPS:-}" ] || rate=$rate,throttling.iops-total=$IOPS
d=/dev/shm/slow-start-$name
nbd=
mkdir -p "$OUT"
rm -rf "$d"
trap '[ -z "$nbd" ] || kill "$nbd"; rm -rf "$d"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$d/root/home" "$d/root/var" "$d/data/home/near" "$d/data/nix"

cc() # OUTPUT SOURCE
{
    x86_64-elf-gcc -m64 -Wl,-z,max-page-size=0x1000 -O2 -Wall -Wextra -Werror -static -nostdlib \
        -isystem "$MUSL/include" -Wl,-z,noexecstack -o "$1" "$MUSL/lib/crt1.o" "$MUSL/lib/crti.o" \
        "$2" "$MUSL/lib/libc.a" -lgcc "$MUSL/lib/crtn.o"
}
cc "$d/init" "$here/ssinit.c"
printf 'static const char pad[3000000] = {1};\nint main(int c, char **v) { (void)v; return pad[c * 4096]; }\n' > "$d/helper.c"
cc "$d/data/nix/helper" "$d/helper.c"
printf 'int main(void) { return 0; }\n' > "$d/small.c"
cc "$d/small" "$d/small.c"
i=0
while [ $i -lt 2000 ]; do
    mkdir -p "$d/data/nix/c/$i"
    cp "$d/small" "$d/data/nix/c/$i/helper"
    cp "$d/small" "$d/data/home/near/$i"
    i=$((i + 1))
done
ln -s /data/nix "$d/root/run"
mke2fs -q -F -t ext2 -b 4096 -I 256 -d "$d/root" "$d/data/root.ext2" 1G
truncate -s "$((6 + ${SWAP_GIB:-4}))G" "$d/disk"
printf 'start=2048,size=12580864,type=83\nstart=12582912,type=82\n' | sfdisk -q "$d/disk"
mke2fs -q -F -t ext2 -b 4096 -I 256 -E offset=1048576 -d "$d/data" "$d/disk" 6290432K
mkswap -q -o 6442450944 "$d/disk" "$((${SWAP_GIB:-4} * 1048576 - 4))"
printf 'dir 0755 /sbin\ndir 0755 /data\ndir 0755 /root\nfile 0755 /sbin/init %s\n' "$d/init" > "$d/manifest"
dd if=/dev/zero of="$d/root.krffs" bs=1048576 count=4 2> /dev/null
"$KRFFS/mkfs.krffs" "$d/root.krffs" > /dev/null
"$KRFFS/stageimage.krffs" "$d/manifest" "$d/root.krffs" > /dev/null

port=$(python3 -I -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
target=$d/disk
if [ -n "${FLUSH_MS:-}" ]; then
    python3 -I "$here/../punch-sync-counts/slownbd.py" "$d/disk" "$d/nbd.sock" "$FLUSH_MS" "${FLUSH_PER_MIB:-0}" &
    nbd=$!
    sleep 1
    target=nbd:unix:$d/nbd.sock
fi
python3 -I "$here/catch.py" "$OUT/$name" "$kernel.debug" "127.0.0.1:$port" \
    nice -n 19 qemu-system-x86_64 -accel kvm -cpu host -smp "${SMP:-2}" -m "${MEMORY:-4G}" \
    -nodefaults -display none -no-reboot -monitor none -serial stdio -gdb "tcp:127.0.0.1:$port" \
    -kernel "$kernel" -initrd "$d/root.krffs" -append "console=ttyS0 panic=-1 $words" \
    -device ahci,id=ahci0 \
    -drive "file=$target,format=raw,if=none,id=d0,$rate" -device ide-hd,drive=d0,bus=ahci0.0
