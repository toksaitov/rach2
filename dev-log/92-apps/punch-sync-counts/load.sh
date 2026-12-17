#!/bin/sh
# Unpack a source tree three times while a small file is saved once a second.
B=/bin/busybox
$B mount -t proc proc /proc 2>/dev/null
echo "LOAD START"
( for n in 1 2 3; do $B mkdir /out/$n; $B tar -xf /src.tar -C /out/$n || echo "LOAD FAIL tar $n"; echo "LOAD UNPACKED $n"; done; : > /out/done ) &
i=0
while [ ! -e /out/done ]; do
    i=$((i + 1))
    $B dd if=/src.tar of=/home/note.new bs=4096 count=1 skip=$i 2>/dev/null
    echo "LOAD SAVE $i begin"
    $B fsync /home/note.new || echo "LOAD FAIL fsync $i"
    $B mv /home/note.new /home/note
    echo "LOAD SAVE $i end"
    $B sleep 1
done
wait
echo "LOAD SYNC begin"; $B sync; echo "LOAD SYNC end"
echo "LOAD FILES $($B find /out -type f | $B wc -l)"
$B sync
echo "LOAD END"
$B poweroff -f
