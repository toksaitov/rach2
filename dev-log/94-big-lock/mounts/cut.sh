#!/bin/bash
# cut.sh KERNEL WORDS LOG: boot cut.c with WORDS, kill the guest when it says
# CUT, and judge its second disk: whether /file is whole and the volume clean.
set -u
d=$(mktemp -d /dev/shm/cut.XXXXXX); trap 'rm -rf "$d"' EXIT
mkdir -p $d/root/{sbin,dev,proc,sys,m}
cp ${INIT:-cut} $d/root/sbin/init
mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -d $d/root $d/part 16M
mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 $d/second 16M
truncate -s 20M $d/disk; printf '2048,32768,L\n' | sfdisk -q $d/disk
dd if=$d/part of=$d/disk bs=1M seek=1 conv=notrunc status=none
: > $3
timeout -s KILL ${LIMIT:-45} qemu-system-${QARCH:-x86_64} -nodefaults -display none -accel kvm -cpu host -smp 4 -m 1G \
  -no-reboot -kernel $1 -serial file:$3 -drive file=$d/disk,format=raw,if=virtio,cache=unsafe \
  -drive file=$d/second,format=raw,if=virtio,cache=unsafe -append "console=ttyS0 rach2.root=ext2 $2" </dev/null 2>/dev/null &
q=$!
case "$2" in *off=1*) ;; *) ( while kill -0 $q 2>/dev/null; do if grep -a -q -E '^(CUT|FAIL)' $3; then pkill -KILL -P $q; break; fi; sleep 0.05; done ) & ;; esac
s=$SECONDS; wait $q 2>/dev/null; took=$((SECONDS - s))
want=$(for i in $(seq 0 63); do c=$(printf "\\$(printf %o $((97 + i % 26)))"); head -c 65536 /dev/zero | tr '\0' "$c"; done | md5sum | cut -d' ' -f1)
got=$(debugfs -R "dump /file $d/out" $d/second >/dev/null 2>&1; [ -f $d/out ] && md5sum < $d/out | cut -d' ' -f1)
state=$(dumpe2fs -h $d/second 2>/dev/null | sed -n 's/^Filesystem state: *//p')
fsck=$(e2fsck -fn $d/second >/dev/null 2>&1; echo $?)
printf '%-28s | %-34s | file %s, volume %s, e2fsck %s | %ss\n' "$2" "$(grep -a -E '^(CUT|FAIL)' $3 | tr -d '\r' | head -1)" "$([ "$want" = "$got" ] && echo whole || echo LOST)" "$state" "$fsck" $took
