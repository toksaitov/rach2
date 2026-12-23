#!/bin/sh
# login.sh: say what the last login at the machine took and what the reading
# ahead did after it. Runs as root in the guest, after the login.
#
# It prints the seconds from the session's start to the panel's answer, which
# rach2-xfce marks with the file rach2-shown.ID, then waits for the end of the
# service rach2-read-ahead, when the system has it, and prints its lines and
# the processor time it took.
set -eu
id=$(loginctl show-seat seat0 -P ActiveSession)
mark=/run/user/1000/rach2-shown.$id
while [ ! -e "$mark" ]; do sleep 0.2; done
# logind's date has whole seconds alone, so the start is had from its count.
start=$(loginctl show-session "$id" -P TimestampMonotonic)
read -r up _ < /proc/uptime
echo "$start $up $(date +%s.%N) $(stat -c %.2Y "$mark")" |
    awk '{ printf "login: panel after %.2f s\n", $4 - ($3 - $2 + $1 / 1000000) }'
unit=rach2-read-ahead.service
[ -e /etc/systemd/user/$unit ] || exit 0
while systemctl --user -M test@ is-active -q $unit; do sleep 0.5; done
systemctl --user -M test@ show $unit -p CPUUsageNSec -p ExecMainStartTimestamp -p ExecMainExitTimestamp
journalctl -b --no-pager -o cat _SYSTEMD_USER_UNIT=$unit
