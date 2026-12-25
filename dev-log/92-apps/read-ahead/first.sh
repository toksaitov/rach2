#!/bin/sh
# first.sh: start programs once each, after a login that follows a boot. Runs
# as root in the guest, in /tmp/study, with start.py and its files there.
#
# Usage: first.sh PROGRAM...
#
# It waits until rach2-read-ahead has ended, or 45 s after the panel when the
# account's session does not start it, and prints a line of start.py's fields
# for each start after `ahead` or `without`.
set -eu
cd /tmp/study
until pgrep -u test xfce4-panel > /dev/null; do sleep 0.5; done
way=without
for _ in $(seq 45); do
    if pid=$(pgrep -x rach2-read-ahea); then
        way=ahead
        tail --pid="$pid" -s 1 -f /dev/null
        break
    fi
    sleep 1
done
for program; do
    printf '%s\t' $way
    ./python3 start.py "$program" "$program.desktop" 4 2> /dev/null || echo "$program failed"
done
