#!/bin/sh
# io.sh TAG CPUS PORT: Steam twice in the guest of steam-window; the disk requests of the second start to nc/io/TAG.log; the overlay stays as nc/TAG.qcow2
# NC, a folder in memory with kernel-TAG; D, the guest of the case steam-window with its first.qcow2; the cwd is a checkout
N=${NC:?}; D=${D:?}; P=$3; t=$1; mkdir -p $N/io
rm -f $N/$t.qcow2; qemu-img create -q -f qcow2 -b $D/first.qcow2 -F qcow2 $N/$t.qcow2 || exit 1
RACH2_WORKERS=1 RACH2_MEMORY_MIB=6656 RACH2_CPUS=4 taskset -c $2 /usr/local/libexec/rach2/etude-launch legacy sh $D/guest.sh $N/kernel-$t $N/$t.qcow2 $P $N/io/$t.con 420 > $N/io/$t.out 2>&1 &
q=$!
sleep 1; kill -0 $q 2>/dev/null || { cat $N/io/$t.out; exit 1; }
sh $D/up.sh $P | tail -1
one() { sh $D/on.sh $P "cd /data/bench && python3 start.py $2 -n -w 120 -s 3 -m 30 -t 'Sign in' $t-$1 steam" > $N/io/$t.start$1 2>&1; tail -n 1 $N/io/$t.start$1; }
one 1; sleep 6
sh $D/on.sh $P 'echo 0 > /sys/kernel/debug/bkl/iolog; cat /proc/uptime'
one 2 -k
sh $D/on.sh $P 'cat /sys/kernel/debug/bkl/iolog' > $N/io/$t.log 2>&1
sh $D/on.sh $P 'cat /data/bench/out/'$t-2'.json' > $N/io/$t-2.json 2>/dev/null
sh $D/on.sh $P 'sync; sync; cat /proc/partitions; grep " ext2 \| ext4 " /proc/mounts | head' > $N/io/$t.parts 2>&1
pkill -f "file=$N/$t.qcow2"
wait $q
