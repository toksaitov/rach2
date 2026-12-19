#!/bin/sh
# Prepare the stall suite's machine: its data disk, its SSH listener and echo
# service running from that disk, debugfs and the kernel's tracing; then run
# the load. The scenario reads the status line and stops the machine.

set -eu
export PATH=/bin:/sbin
server=
echo=
swap=

finish()
{
    rc=$?
    trap - EXIT
    [ -z "$server" ] || kill "$server" || :
    [ -z "$echo" ] || kill "$echo" || :
    [ -z "$swap" ] || busybox swapoff "$swap" || rc=1
    echo "stall-load: status $rc"
    busybox sync || :
    while :; do busybox sleep 60; done
}
trap finish EXIT

# The listener, the echo service and the programs they start are read from
# the ext2 disk, as the installed system's are, so that reclaim can evict
# their pages.
busybox mount -t ext2 /dev/disk0p1 /data
cmdline=$(busybox cat /proc/cmdline)
for arg in $cmdline; do
    case "$arg" in
        stall.swap=partition)
            busybox mkswap /dev/disk0p2
            busybox swapon /dev/disk0p2
            swap=/dev/disk0p2
            ;;
    esac
done
busybox cp /bin/busybox /data/busybox
busybox cp /bin/dropbearmulti /data/dropbearmulti
[ -f /sys/kernel/debug/reclaim ] || busybox mount -t debugfs debugfs /sys/kernel/debug || :

# Tracing: time the sleeping locks' holds, report a task blocked for 10 s
# with its stack, and back trace every processor at a soft lockup.
for setting in kernel/lock_stat=1 kernel/hung_task_timeout_secs=10 \
    kernel/softlockup_all_cpu_backtrace=1; do
    file=/proc/sys/${setting%=*}
    [ ! -w "$file" ] || echo "${setting#*=}" > "$file" || :
done

# The services are protected, as sshd is on the installed system; the load's
# workers set their own adjustment back to zero. The host times sshd's
# identification on port 22 and streams through the echo service on port 7.
echo -1000 > /proc/self/oom_score_adj
/data/dropbearmulti dropbearkey -t ed25519 -f /etc/dropbear/dropbear_ed25519_host_key > /dev/null
/data/dropbearmulti dropbear -F -s -p 22 -r /etc/dropbear/dropbear_ed25519_host_key \
    -P /tmp/stall-server &
server=$!
/data/busybox inetd -f /etc/inetd.conf &
echo=$!
while [ ! -f /tmp/stall-server ]; do
    kill -0 "$server"
    busybox sleep 1
done
echo "stall-load: ready"
/bin/stall-load run
