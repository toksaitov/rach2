#!/bin/sh
#
# walk.sh: time small writes into a large file of the root image, first with
# none of its pages in the file cache and then with all of them, and how long
# a reader of /proc waits meanwhile.
#
# Usage: walk.sh MIB WRITES [LISTERS]
#
# Runs as root in the guest, as `run.sh ssh sh -s MIB WRITES < walk.sh` gives
# it. The file is /root/rach2-walk, of MIB MiB, removed at the end. Each pass
# writes WRITES pages of 4 KiB at its start, one write(2) each, and prints
# `walk: PASS: N writes in T ms, longest wait of the reader W ms`; the reader
# reads /proc/loadavg every 20 ms. `cat` of the whole file fills the cache
# between the passes. LISTERS loops of `ls -l /proc/*/fd`, 0 by default, run
# beside the passes, as in the boot loop's load.

set -u

mib=${1:?usage: walk.sh MIB WRITES}
writes=${2:?usage: walk.sh MIB WRITES}
listers=${3:-0}
file=/root/rach2-walk
gaps=
pids=
now() { date +%s%3N; }
trap 'rm -f ${gaps:+"$gaps.list"}; [ -z "$pids" ] || wait $pids; rm -f "$file" ${gaps:+"$gaps"}' EXIT

gaps=$(mktemp -p /run)
touch "$gaps.list"
i=0
while [ "$i" -lt "$listers" ]; do
    (while [ -e "$gaps.list" ]; do ls -l /proc/*/fd > /dev/null 2>&1; done) &
    pids="$pids $!"
    i=$((i + 1))
done

# pass NAME: the writes, with the reader beside them.
pass()
{
    : > "$gaps"
    touch "$gaps.on"
    (
        last=$(now)
        most=0
        while [ -e "$gaps.on" ]; do
            cat /proc/loadavg > /dev/null
            sleep 0.02
            t=$(now)
            [ $((t - last)) -le "$most" ] || most=$((t - last))
            last=$t
        done
        echo "$most" > "$gaps"
    ) &
    reader=$!
    t0=$(now)
    dd if=/dev/zero of="$file" bs=4k count="$writes" conv=notrunc status=none
    took=$(($(now) - t0))
    rm -f "$gaps.on"
    wait "$reader"
    echo "walk: $1: $writes writes in $took ms, longest wait of the reader $(cat "$gaps") ms"
}

dd if=/dev/zero of="$file" bs=1M count="$mib" status=none
sync
pass uncached
cat "$file" > /dev/null
pass cached
pass "cached again"
