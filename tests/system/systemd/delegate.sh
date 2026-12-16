#!/usr/bin/env bash
# A unit that systemd gives a part of the group tree to: what its user may do
# there, and that it may do nothing outside.
# shellcheck disable=SC2016 # the units' shells expand these lines

# A group of the user nobody, whose service divides it, and one of another
# user beside it, whose process it must not reach.
cat > /run/divide.sh <<'X'
g=/sys/fs/cgroup$(sed s/0::// /proc/self/cgroup)
mkdir "$g/main" "$g/work" && echo $$ > "$g/main/cgroup.procs" || exit 1
echo "+pids +memory" > "$g/cgroup.subtree_control" || exit 1
sleep 1010 & echo $! > "$g/work/cgroup.procs" || exit 1
systemd-notify --ready
wait
X
unit yard.service <<X
[Service]
Type=notify
NotifyAccess=all
User=nobody
Delegate=pids memory
Environment=PATH=$B
ExecStart=$B/bash /run/divide.sh
X
unit neighbor.service <<X
[Service]
User=1000
ExecStart=$B/sleep 1011
X
systemctl daemon-reload
systemctl start yard neighbor
yard=$C/yard.service
other=$(show neighbor MainPID)

# below GROUP: the names of the groups in it, on one line.
below() {
    (cd "$1" && printf '%s\n' */ | tr -d / | paste -sd ' ')
}

# as_user LINE: run a shell line as the unit's user, inside its group, with the
# unit's group in $g, and print what it wrote, on one line.
as_user() {
    local out
    out=$(setpriv --reuid=nobody --regid=nogroup --clear-groups \
        "$B/bash" -c "echo \$\$ > $yard/main/cgroup.procs; g=$yard; $1" 2>&1)
    echo "${out//$'\n'/ }" | sed 's/[^ ]*: line [0-9]*: //g; s/echo: write error: //g'
}
echo $$ > "$yard/main/cgroup.procs"

is "a delegated service divides its group" "active main work" \
    "$(show yard ActiveState) $(below "$yard")"
is "its user owns the group's files for processes" "nobody nobody root" \
    "$(stat -c %U "$yard" "$yard/cgroup.procs" "$yard/memory.max" | paste -sd ' ')"
is "it has the controllers it asked for" "memory pids" "$(cat "$yard/work/cgroup.controllers")"
is "a limit it sets below holds" "2 refused" "$(as_user 'mkdir $g/few; echo 2 > $g/few/pids.max
    cat $g/few/pids.max; echo $$ > $g/few/cgroup.procs
    perl -e "for (1, 2) { \$p = fork; print(q(refused)), last if !defined \$p; sleep(1), exit if !\$p }"')"
is "it may not raise its own limit" "Permission denied" \
    "$(as_user 'echo max > $g/memory.max' | sed 's/.*: //')"
is "it may not take another user's process" "Permission denied still there" \
    "$(as_user "echo $other > \$g/work/cgroup.procs" | sed 's/.*: //') $(
        grep -q neighbor.service "/proc/$other/cgroup" && echo still there)"
is "nor put its own into another's group" "Permission denied" \
    "$(as_user "echo \$\$ > $C/neighbor.service/cgroup.procs" | sed 's/.*: //')"
is "nor end another's" "Permission denied" \
    "$(as_user "echo 1 > $C/neighbor.service/cgroup.kill" | sed 's/.*: //')"
echo $$ > /sys/fs/cgroup/cgroup.procs

systemctl daemon-reload
is "systemd leaves the groups below alone" "few main work" "$(below "$yard")"
systemctl stop yard
is "a stop ends what is in every one" "" "$(pgrep -f 'sleep 1010')"
is "and removes them" gone "$([ -d "$yard" ] || echo gone)"
is "the neighbor runs on" active "$(systemctl is-active neighbor)"
systemctl stop neighbor

# systemd can start the service in a group below itself.
unit below.service <<X
[Service]
User=nobody
Delegate=yes
DelegateSubgroup=first
ExecStart=$B/sleep 1012
X
systemctl daemon-reload
systemctl start below
is "DelegateSubgroup=" "0::/system.slice/below.service/first" \
    "$(cat "/proc/$(show below MainPID)/cgroup")"
systemctl stop below
rm -f /run/divide.sh
