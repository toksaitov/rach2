#!/bin/sh
# Boot a private test machine, prepare its swap device, and run the load.

set -eu
export PATH=/bin:/sbin
mode=none
server=
swap=
mounted=no

# The scenario takes the final record, then stops the machine.
finish()
{
    rc=$?
    trap - EXIT
    [ -z "$server" ] || { kill "$server" || :; wait "$server" || :; }
    [ -z "$swap" ] || busybox swapoff "$swap" || rc=1
    if [ "$mounted" = yes ]; then
        busybox rm -f /swapdata/swap
        busybox umount /swapdata || rc=1
    fi
    busybox rm -f /tmp/pressure-key /tmp/pressure-server /tmp/pressure-public /root/.ssh/authorized_keys
    echo "memory-pressure: status $rc"
    while :; do busybox sleep 60; done
}
trap finish EXIT
cmdline=$(busybox cat /proc/cmdline)
for arg in $cmdline; do
    case "$arg" in
        pressure=*) mode=${arg#pressure=} ;;
    esac
done
case "$mode" in
    none) ;;
    partition) swap=/dev/disk0p1 ;;
    file)
        busybox mount -t ext2 /dev/disk0p1 /swapdata
        mounted=yes
        busybox dd if=/dev/zero of=/swapdata/swap bs=1048576 count=128
        busybox chmod 600 /swapdata/swap
        busybox sync
        swap=/swapdata/swap
        ;;
    zram)
        echo 134217728 > /sys/block/zram0/disksize
        swap=/dev/zram0
        ;;
    *) exit 1 ;;
esac
if [ -n "$swap" ]; then
    busybox mkswap "$swap"
    busybox swapon "$swap"
fi
# The listener and its login children stay protected, as sshd does on the
# installed system. The six load processes reset their adjustment to zero.
echo -1000 > /proc/self/oom_score_adj
/bin/dropbearmulti dropbearkey -t ed25519 -f /tmp/pressure-key > /tmp/pressure-public
busybox grep '^ssh-ed25519 ' /tmp/pressure-public > /root/.ssh/authorized_keys
busybox rm /tmp/pressure-public
/bin/dropbearmulti dropbear -F -R -s -p 127.0.0.1:2222 -P /tmp/pressure-server &
server=$!
while [ ! -f /tmp/pressure-server ]; do
    kill -0 "$server"
    busybox sleep 1
done
echo "memory-pressure: ready $mode"
/bin/memory-pressure "$mode"
