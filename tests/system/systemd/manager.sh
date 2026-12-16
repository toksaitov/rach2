#!/usr/bin/env bash
# The manager replaces itself while services run: it keeps them and goes on
# supervising, and it follows the mounts made meanwhile.
# shellcheck disable=SC2016 # the units' shells expand these lines

unit stays.service <<X
[Unit]
StartLimitBurst=0
[Service]
Type=notify
NotifyAccess=all
Restart=on-failure
RestartSec=50ms
FileDescriptorStoreMax=1
ExecStart=$B/bash -c '$B/sleep 1020 & $B/systemd-notify --ready --status=up; exec $B/sleep 1021'
X
unit late.socket <<X
[Socket]
ListenStream=127.0.0.1:7008
Accept=yes
X
unit late@.service <<X
[Service]
StandardInput=socket
ExecStart=$B/head -n 1
X
systemctl daemon-reload
systemctl start stays late.socket
pid=$(show stays MainPID)
exe=$(readlink /proc/1/exe)

# reexecs: how many times process 1 has said this boot that it replaces
# itself, which it says just before each re-execution.
reexecs() {
    journalctl --sync
    journalctl -q -b _PID=1 -o cat | grep -cx 'Reexecuting[.]'
}
before=$(reexecs)

# Mounts come and go through the whole re-execution. systemd makes a unit of
# each from /proc/self/mountinfo.
mkdir -p /run/came /run/passing /run/went
mount -t tmpfs none /run/went
until_ok 'systemctl is-active run-went.mount'
is "a mount becomes a unit" "active /run/went" \
    "$(show run-went.mount ActiveState) $(show run-went.mount Where)"
(
    while [ ! -e /run/settled ]; do
        mount -t tmpfs none /run/passing && umount /run/passing || echo 'bad: the passing mount'
    done
) &
umount /run/went
systemctl daemon-reexec || echo 'bad: daemon-reexec failed'
mount -t tmpfs none /run/came
touch /run/settled
wait
is "process 1 replaced itself" $((before + 1)) "$(reexecs)"
is "process 1 is systemd still" "$exe" "$(readlink /proc/1/exe)"
is "it answers" running "$(systemctl is-system-running)"
is "a mount made meanwhile is a unit" ok \
    "$(until_ok 'systemctl is-active run-came.mount' && echo ok)"
is "one taken away is none" ok \
    "$(until_ok '! systemctl is-active run-went.mount && ! systemctl is-active run-passing.mount' && echo ok)"
systemctl stop run-came.mount
is "systemd unmounts one" gone "$(mountpoint -q /run/came || echo gone)"

is "a service kept its process" "$pid active up" \
    "$(show stays MainPID) $(show stays ActiveState) $(show stays StatusText)"
kill -9 "$pid"
until_ok '[ "$(show stays NRestarts)" = 1 ] && systemctl is-active stays'
is "and is started again when it dies" "1 active" \
    "$(show stays NRestarts) $(show stays ActiveState)"
exec 9<> /dev/tcp/127.0.0.1/7008
echo after >&9
is "a socket goes on listening" after "$(head -n 1 <&9)"
exec 9>&-

# Ten more, one after another, with a service stopped and started by each.
# The first that fails is named.
failed=
for i in $(seq 10); do
    old=$(show stays MainPID)
    if ! systemctl daemon-reexec; then
        failed="daemon-reexec $i failed"
    elif [ "$(reexecs)" != $((before + 1 + i)) ]; then
        failed="process 1 did not replace itself at daemon-reexec $i"
    elif ! systemctl restart stays; then
        failed="restart $i failed"
    elif [ "$(show stays MainPID)" = "$old" ]; then
        failed="restart $i kept the process $old"
    fi
    [ -z "$failed" ] || break
done
is "ten more re-execute and restart" "" "$failed"
is "and leave it as it was" "running active" \
    "$(systemctl is-system-running) $(show stays ActiveState)"
is "and mount nothing a second time" "" \
    "$(cut -d ' ' -f 5 /proc/self/mountinfo | sort | uniq -d)"
systemctl stop stays late.socket
is "a stop leaves no process" "" "$(pgrep -f 'sleep 102[01]')"
is "nor a zombie" "" "$(pgrep -r Z)"
rm -f /run/settled
