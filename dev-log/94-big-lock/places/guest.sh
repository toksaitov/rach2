#!/bin/bash
# go.sh KERNEL PROGRAM LOG [WORDS]: PROGRAM as process 1; what it wrote to /out goes to LOG and the console to LOG.con.
d=$(mktemp -d /dev/shm/run.XXXXXX); trap 'rm -rf "$d"' EXIT
mkdir -p $d/root/{sbin,dev,proc,sys,m,t,ext}; cp $2 $d/root/sbin/init
mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -d $d/root $d/part 48M; mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 $d/second 16M
[ -n "$KR" ] && { rm $d/second; truncate -s 16M $d/second; $HOME/rach2/build/krffs/mkfs.krffs $d/second >/dev/null; }
truncate -s 52M $d/disk; printf '2048,98304,L\n' | sfdisk -q $d/disk; dd if=$d/part of=$d/disk bs=1M seek=1 conv=notrunc status=none
case $1 in *32) q=${QARCH:-i386} ;; *) q=x86_64 ;; esac
timeout -s KILL ${LIMIT:-50} qemu-system-$q -nodefaults -display none -accel kvm -cpu host -smp ${CPUS:-4} -m 1G -no-reboot -kernel $1 -serial file:$3.con \
  -drive file=$d/disk,format=raw,if=virtio,cache=unsafe -drive file=$d/second,format=raw,if=virtio,cache=unsafe -append "console=ttyS0 loglevel=5 rach2.root=ext2 $4" </dev/null 2>/dev/null || echo "run: qemu ended with $?" >> $3.con
dd if=$d/disk of=$d/part bs=1M skip=1 status=none; debugfs -R "cat /out" $d/part > $3 2>/dev/null
echo "$3: $(grep -c . $3) lines, console $(grep -c . $3.con)"; tail -1 $3 | cut -c1-200; grep -vE 'poweroff|^$' $3.con | tail -4
[ -n "$FSCK" ] && { e2fsck -fn $d/part >$3.fsck 2>&1; echo "root fsck $?"; e2fsck -fn $d/second >>$3.fsck 2>&1; echo "second fsck $?"; }
