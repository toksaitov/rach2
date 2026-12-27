#!/bin/sh
# krffs_left.sh: what pid 1 does in memory after krffs_leave.sh: put the KRFFS
# root at /old, write to it once the host has typed a line, unmount it, fill
# with digits the memory that its record had, sync and restart. A kernel that
# still uses the record then follows the digits as an address and panics.
set -e
/left/bin/busybox pivot_root /left /left/old
cd /
exec < /dev/console > /dev/console 2>&1
b=/bin/busybox
old=
while read -r _ at _; do
    case $at in /old/*) old="$at $old" ;; esac
done < /proc/mounts
for at in $old; do $b umount "$at"; done
echo "left: type a line"
read -r _
(echo late > /old/root/late) || echo "left: the write failed"
# The file is made before the unmount, since its node may take the record's
# place in the heap. A value of 900 bytes has the record's size class.
echo > /fill
value=$($b printf "%0900d" 0)
$b umount /old
$b sleep 1 # the record is freed a grace period later
i=0
while [ $i -lt 60 ]; do
    $b setfattr -n user.$i -v "$value" /fill
    i=$((i + 1))
done
echo "left: filled"
$b sync
$b reboot -f
