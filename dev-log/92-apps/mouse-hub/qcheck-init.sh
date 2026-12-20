#!/bin/sh
# qcheck-init.sh: the init of qcheck.sh's guest: the mouse-hub step's stall
# load from /data/trial/6638 as the LENOVO runs it, then camload for 20 s,
# then power off.
export PATH=/bin:/sbin
busybox mount -t ext2 /dev/disk0p1 /data || echo "qcheck: no data disk"
busybox mkdir -p /data/trial/6638
busybox cp /bin/stall-load /bin/camload /data/trial/6638/
busybox mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null
busybox cat /proc/usb
busybox ls -l /dev/input /dev/video0
cd /data/trial/6638 && ./stall-load run
echo "qcheck: stall-load status $?"
./camload 20 /data/trial/6638 256
echo "qcheck: camload status $?"
busybox rm -rf /data/trial/6638/load /data/trial/6638/camload.*
busybox cat /proc/usb
busybox dmesg | busybox grep -e 'usb' -e 'hub' | busybox tail -40
busybox sync
echo "qcheck: done"
busybox poweroff -f
