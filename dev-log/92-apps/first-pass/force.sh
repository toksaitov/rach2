#!/bin/sh
# force.sh US SECONDS PIN: task 6674's forcing load, run as root in the guest
# before memaccept's case 2 starts, on a kernel built with
# ../stall-runaway/tickdelay.patch. Once the case's stall load has filled
# memory (MemFree under 1 GB) and ended (over 6 GB), it binds kswapd0 to
# processor 0 when PIN is 1, and when the load that makes progress brings
# MemFree under 1.2 GB, some 3 s before its first shortage, has processor 0's
# tick wait US us in its handler for SECONDS, so that each tick ends past the
# next, as the host's slow ticks made them in task 6668's case 1. It prints
# the uptime at which it began. From 3 GB on it forks nothing, since a fork
# would wait for a frame that the shortage holds back.
set -u

# Wait until MemFree is under (lt) or over (gt) $2 kB.
memfree()
{
    while :; do
        while read -r key kb unit; do
            [ "$key" != MemFree: ] || break
        done < /proc/meminfo
        [ "$kb" -"$1" "$2" ] && return
        sleep 0.2
    done
}

[ -e /sys/kernel/debug/bkl/long ] || mount -t debugfs none /sys/kernel/debug
memfree lt 1000000
memfree gt 6000000
[ "$3" != 1 ] || taskset -p 1 "$(pgrep -x kswapd0)"
memfree lt 3000000
while :; do
    while read -r key kb unit; do
        [ "$key" != MemFree: ] || break
    done < /proc/meminfo
    [ "$kb" -lt 1200000 ] && break
done
echo "d $1 $2" > /sys/kernel/debug/bkl/long
read -r up idle < /proc/uptime
echo "force: $1 us for $2 s from $up s"
