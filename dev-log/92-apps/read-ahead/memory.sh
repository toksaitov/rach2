#!/bin/sh
# memory.sh: see that the reading ahead ends when memory gets short. Runs as
# root in the guest, in /tmp/study, with cached.py there, after the service of
# the last login has ended.
#
# Usage: memory.sh MIB
#
# It drops the files of the system's lists from the cache, starts the
# service's program on them as the service does, and has another program take
# MIB of memory, 64 MiB each 20 ms, once the first list has been read. It
# prints the reader's lines, the free memory when the reader ended, and the
# pages that the kernel took back from anybody meanwhile.
set -eu
cd /tmp/study
unit=/etc/systemd/user/rach2-read-ahead.service
line=$(sed -n 's/^ExecStart=//p' $unit)
# shellcheck disable=SC2086
./python3 cached.py drop ${line#* }
# taken: the pages reclaimed since the boot.
taken()
{
    awk '/^pgsteal_(anon|file)/ { n += $2 } END { print n + 0 }' /proc/vmstat
}
before=$(taken)
# shellcheck disable=SC2086
chrt -i 0 $line 2> memory.lines &
reader=$!
until [ -s memory.lines ]; do sleep 0.1; done
./python3 -c '
import signal, sys, time
held = []
for _ in range(int(sys.argv[1]) // 64):
    held.append(bytearray(b"x") * (64 << 20))
    time.sleep(0.02)
signal.pause()' "$1" &
taker=$!
trap 'kill $taker 2> /dev/null || :' EXIT
wait $reader || :
awk '/^Mem(Total|Free)/ { m[$1] = $2 / 1024 }
    END { printf "memory: %d MiB free of %d as the reader ended\n", m["MemFree:"], m["MemTotal:"] }' /proc/meminfo
cat memory.lines
echo "memory: $(($(taken) - before)) pages reclaimed"
