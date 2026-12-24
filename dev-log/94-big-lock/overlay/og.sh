#!/bin/bash
# og.sh NAME KERNEL PROGRAM LIMIT ARCH DISK [WORD...]: PROGRAM as process 1 on
# KERNEL to its power-off, the console in NAME.log; DISK is none or the size of
# an ext2 disk, kept as NAME.img when KEEP is set
cd /tmp/6921 || exit 1
P=/home/testing/rach2/build/worktrees/prepare/build
n=$1 k=$2 i=$3 l=$4 a=$5 d=$6; shift 6
t=$(mktemp -d /tmp/6921/g.XXXXXX) || exit 1
trap 'rm -rf "$t"' EXIT
printf 'dir 0755 /sbin\ndir 1777 /tmp\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$i" > $t/list
for f in ${FILES:-}; do printf 'file 0755 /sbin/%s %s\n' "$(basename $f)" "$f" >> $t/list; done
truncate -s ${ROOT:-4M} $t/root && $P/krffs/mkfs.krffs $t/root > /dev/null &&
    STAGEIMAGE_DEPS=/dev/null $P/krffs/stageimage.krffs $t/list $t/root > /dev/null || exit 1
D=
if [ $d != none ]; then
    truncate -s $d $t/disk && mke2fs -q -t ext2 -b ${BLOCK:-4096} -F $t/disk || exit 1
    D="-drive file=$t/disk,format=raw,if=${BUS:-virtio}"
fi
s=$(date +%s)
timeout $l qemu-system-x86_64 -nodefaults -display none -machine ${MACHINE:-q35} -accel kvm -cpu host -m ${MEM:-512M} \
    -smp ${CPUS:-4} -no-reboot -kernel $k -initrd $t/root $D \
    -append "$*" -serial file:$t/log -monitor none < /dev/null > $t/err 2>&1
r=$?
tr -d '\r\000' < $t/log > $n.log
[ -n "${KEEP:-}" ] && [ $d != none ] && cp $t/disk $n.img
echo "== $n: qemu status $r after $(( $(date +%s) - s )) s"
head -5 $t/err
if [ $d != none ]; then e2fsck -fn $t/disk > $n.fsck 2>&1 || { echo "fsck: status $?"; head -20 $n.fsck; }; fi
exit 0
