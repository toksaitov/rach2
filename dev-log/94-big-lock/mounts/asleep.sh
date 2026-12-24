#!/bin/bash
# asleep.sh KERNEL WORDS LOG: boot asleep.c, the program at $INIT, with WORDS on
# the kernel's line and two empty ext2 disks, and print its rows. With row=cut
# the guest is killed at its line CUT, and the first disk must then be clean
# and have the file whole. The disks are in memory and go at the end.
set -u
d=$(mktemp -d /dev/shm/asleep.XXXXXX); q=
trap '[ -z "$q" ] || kill -9 $q 2>/dev/null; rm -rf "$d"' EXIT
mkdir -p $d/root/{sbin,dev,proc,sys,m}
cp $INIT $d/root/sbin/init
mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -d $d/root $d/part 16M
for i in 1 2; do mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 $d/disk$i 16M; done
truncate -s 20M $d/disk; printf '2048,32768,L\n' | sfdisk -q $d/disk
dd if=$d/part of=$d/disk bs=1M seek=1 conv=notrunc status=none
: >$3
qemu-system-${QARCH:-x86_64} -nodefaults -display none -accel kvm -cpu host -smp 4 -m 512M \
  -no-reboot -kernel $1 -serial file:$3 -drive file=$d/disk,format=raw,if=virtio,cache=unsafe \
  -drive file=$d/disk1,format=raw,if=virtio,cache=unsafe -drive file=$d/disk2,format=raw,if=virtio,cache=unsafe \
  -append "console=ttyS0 rach2.root=ext2 $2" </dev/null &
q=$!
for ((i = 0; i < 1200; i++)); do
  kill -0 $q 2>/dev/null || break
  grep -a -q '^CUT' $3 && break
  sleep 0.05
done
[ $i -lt 1200 ] || echo "asleep: no end in 60 s"
kill -9 $q 2>/dev/null; wait $q 2>/dev/null; q=
grep -a -E '^(ROW|FAIL|CUT|  [a-z]|ASLEEP)|panic|lockdep|vfs: unmount: ' $3 | tr -d '\r'
if grep -a -q '^CUT' $3; then
  for ((i = 0; i < 64; i++)); do printf -v c "\\x$(printf %x $((97 + i % 26)))"; head -c 65536 /dev/zero | tr '\0' "$c"; done >$d/want
  debugfs -R "dump /file $d/got" $d/disk1 2>/dev/null; touch $d/got
  cmp -s $d/want $d/got && echo "disk: the file is whole" || echo "disk: the file is not whole, $(stat -c %s $d/got) bytes"
  echo "disk: $(dumpe2fs -h $d/disk1 2>/dev/null | grep '^Filesystem state')"
else
  for i in 1 2; do e2fsck -fn $d/disk$i >$d/fsck 2>&1 || { echo "asleep: disk $i:"; tail -n 3 $d/fsck; }; done
fi
