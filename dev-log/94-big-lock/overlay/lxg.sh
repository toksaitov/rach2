#!/bin/bash
# lxg.sh NAME PROGRAM LIMIT DISK [WORD...]: PROGRAM as /init of a guest on the
# Linux kernel that WSL runs, the console in NAME.log
cd /tmp/6921 || exit 1
n=$1 i=$2 l=$3 d=$4; shift 4
[ -f wslkernel ] || cp "/mnt/c/Program Files/WSL/tools/kernel" wslkernel || exit 1
t=$(mktemp -d /tmp/6921/g.XXXXXX) || exit 1
trap 'rm -rf "$t"' EXIT
mkdir -p $t/r/dev && cp $i $t/r/init && chmod 755 $t/r/init && mknod $t/r/dev/console c 5 1 || exit 1
(cd $t/r && find . | cpio -o -H newc --quiet) > $t/initrd || exit 1
truncate -s $d $t/disk && mke2fs -q -t ext2 -b 4096 -F $t/disk || exit 1
s=$(date +%s)
timeout $l qemu-system-x86_64 -nodefaults -display none -machine q35 -accel kvm -cpu host -m ${MEM:-512M} \
    -smp ${CPUS:-4} -no-reboot -kernel wslkernel -initrd $t/initrd -drive file=$t/disk,format=raw,if=virtio \
    -append "console=ttyS0 init_on_alloc=0 panic=-1 $*" -serial file:$t/log -monitor none < /dev/null > $t/err 2>&1
r=$?
tr -d '\r\000' < $t/log > $n.log
echo "== $n: qemu status $r after $(( $(date +%s) - s )) s"; head -5 $t/err
