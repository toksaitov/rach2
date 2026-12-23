#!/bin/sh
#
# remote.sh: one connection to the installed system's remote desktop by the
# account startbench, whose credential is in no file of the system's own.
#
# Usage: remote.sh CLIENT
#
# CLIENT is rdp/measure's rdp-measure. A second rdpd runs as the unit
# start-remote, a copy of rdpd.service that listens on the loopback alone, with
# a certificate, a password and a credentials file made for this run. The
# client connects twice, 20 s apart, so that the second connection finds the
# desktop of the first. Each keeps its picture, out/remote-N.ppm. The service's
# lines go to out/remote.log and the session's to the output. At the end the
# account's sessions are ended, its password is locked again and the unit is
# removed. It ends at once when somebody signs in. Runs as root on Rach2.
set -u
umask 077
cd "$(dirname "$0")" || exit 1
[ $# -eq 1 ] || { sed -n 's/^# Usage: /usage: /p' "$0" >&2; exit 2; }
client=$1 at=/run/start-remote unit=/run/systemd/system/start-remote.service port=13389 run=/run/start-remote-run

# alone: whether no person's account is signed in.
alone()
{
    ! loginctl list-sessions --no-legend | awk '$2 >= 1000 && $3 != "startbench" { someone = 1 } END { exit !someone }'
}

# undo: end the desktop and the listener and take away what they had.
undo()
{
    trap - EXIT
    systemctl stop start-remote
    journalctl -b -o cat -u start-remote > out/remote.log
    loginctl terminate-user startbench 2> /dev/null
    usermod -L startbench
    rm -rf "$unit" "$at" "$run"
    systemctl daemon-reload
}

alone || { echo "remote: somebody is signed in" >&2; exit 1; }
mkdir -p out "$at/home"
trap undo EXIT
trap 'exit 143' INT TERM HUP
openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=start -days 2 -keyout $at/key.pem -out $at/cert.pem 2> /dev/null || exit 1
password=$(od -An -N12 -tx1 /dev/urandom | tr -d ' \n')
printf 'startbench:%s\n' "$password" | chpasswd || exit 1
printf '%s\n' "$password" | rdp-cred -f $at/credentials -p $at/pid add -s startbench || exit 1
rdpd=$(tr '\0' '\n' < "/proc/$(systemctl show -P MainPID rdpd)/cmdline" | head -n 1)
{
    systemctl cat rdpd | grep -vE '^(#|ExecStart=|ConditionPathExists=|StateDirectory|Restart|WantedBy=|\[Install\])'
    printf '\n[Service]\nExecStart=%s -c %s -k %s -f %s -r %s -P %s -a 127.0.0.1 -p %s -F 30 -d xfce -U off -C both -S rdp-session -K rdp-keyring\n' \
        "$rdpd" $at/cert.pem $at/key.pem $at/credentials $run $at/pid $port
} > $unit
systemctl daemon-reload
systemctl start start-remote || exit 1
sleep 2
status=0
for n in 1 2; do
    alone || { echo "remote: somebody signed in" >&2; exit 1; }
    begun=$(cut -d ' ' -f 1 /proc/uptime)
    printf '%s\n' "$password" | HOME=$at/home timeout 90 "$client" -o $at look -- /v:127.0.0.1:$port /u:startbench \
        /size:1366x768 /cert:tofu /from-stdin:force > out/remote-$n.log 2>&1
    echo "remote: connection $n: status $?, $(cut -d ' ' -f 1 /proc/uptime | awk -v b="$begun" '{ printf "%.1f", $1 - b }') s"
    mv $at/look.ppm out/remote-$n.ppm || status=1
    loginctl list-sessions --no-legend | awk '$3 == "startbench" { print $1 }' | while read -r s; do
        loginctl show-session "$s" -p Id -p Name -p Remote -p Service -p Type -p State | tr '\n' ' '
        echo
    done
    [ $n -eq 2 ] || sleep 20
done
exit $status
