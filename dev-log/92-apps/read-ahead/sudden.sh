#!/bin/sh
# sudden.sh: start a program after another one has suddenly taken the memory,
# with the reading ahead and without it. Runs as root in the guest, in
# /tmp/study, with start.py, cached.py and their files there, after the account
# test has logged in.
#
# Usage: sudden.sh ROUNDS MIB PROGRAM
#
# Each start begins from a cache without the lists' files. `with` starts the
# service; 3 s later, in both ways, a program takes MIB of memory as fast as it
# goes and keeps it, and PROGRAM, the name of a menu entry, is started beside
# it. It prints what the reader read and why it stopped, how long the taking
# took and its slowest MiB, the pages the kernel had taken back from anybody by
# then, and start.py's line.
set -eu
cd /tmp/study
[ $# = 3 ] || { sed -n 's/^# Usage: /usage: /p' "$0" >&2; exit 2; }
unit=rach2-read-ahead.service
line=$(sed -n 's/^ExecStart=//p' /etc/systemd/user/$unit)
taker=
trap '[ -z "$taker" ] || kill $taker; rm -f taken' EXIT
# reclaimed: the pages taken back since the boot.
reclaimed()
{
    awk '/^pgsteal_(anon|file)/ { n += $2 } END { print n + 0 }' /proc/vmstat
}
round=0
while [ $round -lt "$1" ]; do
    round=$((round + 1))
    ways="with without"
    [ $((round % 2)) = 1 ] || ways="without with"
    for way in $ways; do
        # shellcheck disable=SC2086
        ./python3 cached.py drop ${line#* }
        since=$(date '+%Y-%m-%d %H:%M:%S')
        sleep 1
        [ "$way" = without ] || systemctl --user -M test@ start $unit
        sleep 3
        before=$(reclaimed)
        : > taken
        ./python3 -c '
import mmap, signal, sys, time
size, slowest, begin = int(sys.argv[1]), 0, time.monotonic()
held = mmap.mmap(-1, size << 20)
for i in range(size):
    at = time.monotonic()
    held[i << 20:(i + 1) << 20] = b"x" * (1 << 20)
    slowest = max(slowest, time.monotonic() - at)
print("%.2f s, the slowest MiB %.0f ms" % (time.monotonic() - begin, slowest * 1000), flush=True)
signal.pause()' "$2" > taken &
        taker=$!
        while [ ! -s taken ] && kill -0 $taker 2> /dev/null; do sleep 0.1; done
        after=$(reclaimed)
        start=$(./python3 start.py "$3" "$3.desktop" 3 2> /dev/null || echo "$3 failed")
        kill $taker
        wait $taker 2> /dev/null || :
        taker=
        journalctl --sync
        read=$(journalctl -q -o cat --since "$since" _SYSTEMD_USER_UNIT=$unit |
            awk '/ MiB of / { n += $3 } /stopped: / { sub(/.*stopped: /, ""); why = ", " $0 }
                END { print n + 0 " MiB" why }')
        printf '%s\t%s\t%s\t%s pages\t%s\n' "$way" "$read" "$(cat taken)" $((after - before)) "$start"
    done
done
