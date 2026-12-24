#!/bin/bash
# ovwrites.sh TREE...: ovwrites on one processor, its disk behind blklogwrites
cd /tmp/6921 || exit 1
P=/home/testing/rach2/build/worktrees/prepare/build
./prog.sh x86_64 ovwrites64 ovwrites.c || exit 1
for k in "$@"; do
    t=$(mktemp -d /tmp/6921/g.XXXXXX)
    printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' ovwrites64 > $t/list
    truncate -s 4M $t/root && $P/krffs/mkfs.krffs $t/root > /dev/null && STAGEIMAGE_DEPS=/dev/null $P/krffs/stageimage.krffs $t/list $t/root > /dev/null
    truncate -s 32M $t/disk && E2FSPROGS_FAKE_TIME=1700000000 mke2fs -q -t ext2 -b 4096 -U 00000000-0000-0000-0000-000000000001 -E hash_seed=00000000-0000-0000-0000-000000000002 -F $t/disk
    truncate -s 256M $t/log
    timeout 120 qemu-system-x86_64 -nodefaults -display none -machine pc -accel kvm -cpu host -m 256M -smp 1 -no-reboot \
        -kernel $k/build/x86_64/rach2/kernel -initrd $t/root \
        -blockdev driver=file,filename=$t/disk,node-name=d0 -blockdev driver=file,filename=$t/log,node-name=l0 \
        -blockdev driver=blklogwrites,file=d0,log=l0,node-name=w0,log-sector-size=512 -device ide-hd,drive=w0 \
        -serial file:$t/con -monitor none < /dev/null 2> $t/err
    tr -d '\r\000' < $t/con > ovw-$k.log; head -3 $t/err
    python3 cutlog.py $t/log > ovw-$k.cut; cp $t/log ovw-$k.raw
    e2fsck -fn $t/disk > ovw-$k.fsck 2>&1; echo "$k: $(grep "^OVWRITES\|stop" ovw-$k.log), fsck $?, writes $(grep -vc '^1 ' ovw-$k.cut), flushes $(grep -c '^1 ' ovw-$k.cut), last at $(grep -o '^<6>\[[0-9.]*' ovw-$k.log | tail -1)"
    rm -rf $t
done
