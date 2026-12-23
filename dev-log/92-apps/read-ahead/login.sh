#!/bin/sh
# login.sh: say what the last login at the machine took and what the reading
# ahead did after it. Runs as root in the guest, after the login.
#
# It prints the seconds from the session's start to the panel's answer, which
# rach2-xfce marks with the file rach2-shown.ID, then waits for the end of the
# service rach2-read-ahead, when the system has it, and prints the journal's
# lines of it and the processor time it took, to the last second.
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
lines()
{
    journalctl -b -q -o short-monotonic _SYSTEMD_USER_UNIT=$unit
}
# The session's autostart entries run after the panel's answer. The wait for
# the end starts one sleep(1) a second, since a busy processor makes the
# reader rest.
until pid=$(pgrep -x rach2-read-ahea) || [ -n "$(lines)" ]; do sleep 0.5; done
stat=
while [ -n "$pid" ] && read -r now 2> /dev/null < "/proc/$pid/stat"; do
    stat=$now
    sleep 1
done
lines | cut -d ' ' -f 2-
echo "$stat" | awk 'NF { printf "login: the reader took %.2f s of a processor\n", ($14 + $15) / 100 }'
