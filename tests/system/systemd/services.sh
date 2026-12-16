#!/usr/bin/env bash
# Services of every common type, started, supervised, restarted and stopped.
# shellcheck disable=SC2016 # the units' shells expand these lines

# The DHCP client, which starts only once it holds a lease, and systemd's own
# setup of the loopback, which names it by the index 1.
is "the DHCP client is running" "active running" "$(show dhcpcd ActiveState) $(show dhcpcd SubState)"
is "the card has its lease's address alone" "10.0.2.15/24 dynamic" \
    "$(ip -4 -o addr show eth0 | awk '{ print $4, $9 }')"
is "and the lease's default route" "default via 10.0.2.2" \
    "$(ip route show default proto dhcp | cut -d' ' -f1-3)"

# A service whose shell leaves two more processes behind, one of them in a
# session of its own: the stop ends all three and removes the group.
unit tree.service <<X
[Service]
ExecStart=$B/bash -c '$B/sleep 1000 & ($B/setsid $B/sleep 1001 &); exec $B/sleep 1002'
X
systemctl daemon-reload
systemctl start tree
until_ok '[ $(wc -l < $C/tree.service/cgroup.procs) = 3 ]'
is "a service's processes are in its group" 3 "$(wc -l < "$C/tree.service/cgroup.procs")"
old=$(show tree MainPID)
systemctl restart tree
is "a restart replaces the main process" new "$([ "$old" != "$(show tree MainPID)" ] && echo new)"
systemctl stop tree
is "a stopped service is inactive" inactive "$(systemctl is-active tree)"
is "a stop leaves no process" "" "$(pgrep -f 'sleep 100[012]')"
is "a stop removes the group" gone "$([ -d "$C/tree.service" ] || echo gone)"

# The main process dies and its children stay: systemd ends them too.
systemctl start tree
until_ok '[ $(wc -l < $C/tree.service/cgroup.procs) = 3 ]'
kill -9 "$(show tree MainPID)"
until_ok '[ "$(systemctl is-active tree)" = failed ]'
is "a killed service has failed" "failed signal" "$(show tree ActiveState) $(show tree Result)"
is "its children died with it" "" "$(pgrep -f 'sleep 100[012]')"
systemctl reset-failed tree

# Children that die at once, orphans among them, while the service starts: a
# group that empties must be heard each time.
unit brief.service <<X
[Unit]
StartLimitBurst=0
[Service]
ExecStart=$B/bash -c '$B/false & ($B/false &); exec $B/false'
X
systemctl daemon-reload
stuck=
for i in $(seq 30); do
    systemctl start brief
    until_ok '[ "$(systemctl is-active brief)" = failed ]' || stuck="at start $i"
done
is "a group that empties at once is heard" "" "$stuck"
systemctl reset-failed brief
is "no zombie is left" "" "$(pgrep -r Z)"

# A service that systemd starts again after each death.
unit again.service <<X
[Service]
Restart=on-failure
RestartSec=50ms
ExecStart=$B/sleep 1003
X
systemctl daemon-reload
systemctl start again
systemctl kill -s KILL again
until_ok '[ "$(show again NRestarts)" = 1 ] && systemctl is-active again'
is "a killed service starts again" "1 active" "$(show again NRestarts) $(show again ActiveState)"
systemctl stop again

# A service that says when it is ready, and one that stops feeding its
# watchdog.
unit ready.service <<X
[Service]
Type=notify
NotifyAccess=all
ExecStart=$B/bash -c '$B/systemd-notify --ready --status=going; exec $B/sleep 1004'
X
unit watched.service <<X
[Service]
Type=notify
NotifyAccess=all
WatchdogSec=300ms
ExecStart=$B/bash -c '$B/systemd-notify --ready; exec $B/sleep 1005'
X
systemctl daemon-reload
systemctl start ready
is "a notified start" "active going" "$(show ready ActiveState) $(show ready StatusText)"
systemctl stop ready
systemctl start watched
until_ok '[ "$(systemctl is-active watched)" = failed ]'
is "a silent service meets its watchdog" watchdog "$(show watched Result)"
systemctl reset-failed watched

# A socket that starts its service, with its owner and mode, and one that
# starts an instance for each connection.
cat > /run/answer.pl <<'X'
use IO::Socket;
open(my $s, "+<&=", 3) or die;
accept(my $c, $s) or die;
my $l = <$c>;
syswrite($c, "$ENV{LISTEN_FDS} " . ($ENV{LISTEN_PID} == $$ ? "mine" : "not mine") . " $l");
X
cat > /run/ask.pl <<'X'
use IO::Socket::UNIX;
my $s = IO::Socket::UNIX->new($ARGV[0]) or die;
syswrite($s, "hello\n");
print scalar <$s>;
X
unit answer.socket <<X
[Socket]
ListenStream=/run/answer.sock
SocketUser=nobody
SocketMode=0600
RemoveOnStop=yes
X
unit answer.service <<X
[Service]
ExecStart=$B/perl /run/answer.pl
X
unit each.socket <<X
[Socket]
ListenStream=127.0.0.1:7007
Accept=yes
X
unit each@.service <<X
[Service]
StandardInput=socket
ExecStart=$B/head -n 1
X
systemctl daemon-reload
systemctl start answer.socket each.socket
is "a socket's owner and mode" "nobody 600" "$(stat -c '%U %a' /run/answer.sock)"
is "its service waits" inactive "$(systemctl is-active answer)"
is "a connection starts it" "1 mine hello" "$(perl /run/ask.pl /run/answer.sock)"
until_ok '[ "$(systemctl is-active answer)" = inactive ]'
is "the next starts it again" "1 mine hello" "$(perl /run/ask.pl /run/answer.sock)"
for i in 1 2; do
    exec 9<> /dev/tcp/127.0.0.1/7007
    echo "line $i" >&9
    is "instance $i answers" "line $i" "$(head -n 1 <&9)"
    exec 9>&-
done
is "each connection was one instance" 2 "$(show each.socket NAccepted)"
systemctl stop answer.socket each.socket
is "a stop removes the socket" gone "$([ -e /run/answer.sock ] || echo gone)"

# A path and a timer that start a service.
unit seen.service <<X
[Service]
Type=oneshot
ExecStart=$B/touch /run/seen.ran
X
unit seen.path <<X
[Path]
PathExists=/run/seen.go
X
unit soon.service <<X
[Service]
Type=oneshot
ExecStart=$B/touch /run/soon.ran
X
unit soon.timer <<X
[Timer]
OnActiveSec=200ms
AccuracySec=10ms
X
systemctl daemon-reload
systemctl start seen.path soon.timer
is "a path waits" "" "$(ls /run/seen.ran 2>/dev/null)"
touch /run/seen.go
until_ok '[ -e /run/seen.ran ] && [ -e /run/soon.ran ]'
is "a path and a timer start their services" "both ran" \
    "$([ -e /run/seen.ran ] && [ -e /run/soon.ran ] && echo both ran)"
systemctl stop seen.path soon.timer
rm -f /run/seen.go

# The journal has what a service writes, with the unit's name and priority.
unit says.service <<X
[Service]
Type=oneshot
ExecStart=$B/bash -c 'echo plain words; echo "<3>bad words"'
X
systemctl daemon-reload
systemctl start says
journalctl --sync
is "the journal has a service's output" "plain words bad words" \
    "$(journalctl -u says -o cat _TRANSPORT=stdout | paste -sd ' ')"
is "and its priority" "bad words" "$(journalctl -u says -p err -o cat _TRANSPORT=stdout)"
logger -t spoken through syslog
journalctl --sync
is "and what syslog(3) sends" "through syslog" "$(journalctl -t spoken -o cat)"
