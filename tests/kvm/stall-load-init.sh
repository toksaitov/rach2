#!/bin/sh
# Prepare the stall load's machine: its data disk, its SSH listener running
# from that disk and the kernel's tracing; then run the load and power off.

set -eu
export PATH=/bin:/sbin
server=

# The status line ends the host's probe; the restart ends QEMU (-no-reboot).
finish()
{
    rc=$?
    trap - EXIT
    [ -z "$server" ] || kill "$server" || :
    echo "stall-load: status $rc"
    busybox sync || :
    busybox reboot -f
    while :; do busybox sleep 60; done
}
trap finish EXIT
key=
cmdline=$(busybox cat /proc/cmdline)
for arg in $cmdline; do
    case "$arg" in
        stall.key=*) key=${arg#stall.key=} ;;
    esac
done
[ -n "$key" ]

# The listener and the shell its sessions run are read from the ext2 disk,
# as the installed system's are, so that reclaim can evict their pages.
busybox mount -t ext2 /dev/disk0p1 /data
busybox cp /bin/busybox /data/busybox
busybox cp /bin/dropbearmulti /data/dropbearmulti
busybox ln -f /data/busybox /data/sh
echo "root::0:0:root:/root:/data/sh" > /etc/passwd
echo "ssh-ed25519 $key stall-load" > /root/.ssh/authorized_keys

# Tracing: time the sleeping locks' holds, report a task blocked for 10 s
# with its stack, and back trace every processor at a soft lockup.
for setting in kernel/lock_stat=1 kernel/hung_task_timeout_secs=10 \
    kernel/softlockup_all_cpu_backtrace=1; do
    file=/proc/sys/${setting%=*}
    [ ! -w "$file" ] || echo "${setting#*=}" > "$file" || :
done

# sshd is protected, as on the installed system; the load's workers set their
# own adjustment back to zero.
echo -1000 > /proc/self/oom_score_adj
/data/dropbearmulti dropbearkey -t ed25519 -f /etc/dropbear/dropbear_ed25519_host_key > /dev/null
/data/dropbearmulti dropbear -F -s -p 22 -r /etc/dropbear/dropbear_ed25519_host_key \
    -P /tmp/stall-server &
server=$!
while [ ! -f /tmp/stall-server ]; do
    kill -0 "$server"
    busybox sleep 1
done
echo "stall-load: ready"
/bin/stall-load run
