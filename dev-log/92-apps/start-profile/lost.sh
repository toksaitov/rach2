#!/bin/sh
#
# lost.sh: whether the compositor loses windows of X11 programs, with its own
# wlroots and with another one, by turns.
#
# Usage: lost.sh [-t TURNS] LIBS|own PROGRAM [ARGUMENT...]
#
# LIBS is a directory with the other libwlroots; the word own leaves the second
# desktop of each turn out. Each of the TURNS, four
# without -t, has two desktops of desk.sh one after the other, the first with
# labwc as it is and the second with LIBS, and runs PROGRAM on each as root,
# with ENV and XUID as ../x11-lost-window/xmap.py wants them. A turn's line
# has PROGRAM's last line, its status and the wlroots that labwc has mapped.
# labwc's logs are out/lost-TURN-WAY.log. SIGTERM ends all of it, and so does
# somebody who signs in.
set -u
cd "$(dirname "$0")" || exit 1
turns=4
[ "${1:-}" != -t ] || { turns=$2; shift 2; }
[ $# -ge 2 ] || { sed -n 's/^# Usage: /usage: /p' "$0" >&2; exit 2; }
libs=$1
shift
C=/sys/fs/cgroup/start6858

# alone: whether no person's account is signed in.
alone()
{
    ! loginctl list-sessions --no-legend | awk '$2 >= 1000 && $3 != "startbench" { someone = 1 } END { exit !someone }'
}

trap 'sh desk.sh down 2> /dev/null' EXIT
trap 'exit 143' INT TERM HUP
ways='own other'
[ "$libs" != own ] || ways=own
i=0
while [ $i -lt "$turns" ]; do
    i=$((i + 1))
    for way in $ways; do
        alone || { echo "lost: somebody is signed in" >&2; exit 1; }
        with=
        [ $way = own ] || with=$libs
        START_DEBUG=1 START_LIBS=$with sh desk.sh up || exit 1
        ENV=/run/start6858/env XUID=1622 sh -c 'echo 0 > "$0"; exec "$@"' $C/run/cgroup.procs "$@" > out/lost.txt 2>&1 &
        run=$!
        while kill -0 $run 2> /dev/null; do
            alone || { echo "lost: somebody signed in" >&2; exit 1; }
            sleep 1
        done
        wait $run
        status=$?
        lib=
        for pid in $(cat $C/desk/cgroup.procs); do
            [ "$(cat /proc/"$pid"/comm)" != labwc ] || lib=$(sed -n 's/.* \(\/.*wlroots.*\)$/\1/p' /proc/"$pid"/maps | head -n 1)
        done
        echo "$(date +%T) turn $i, $way: $(tail -n 1 out/lost.txt), status $status, $lib"
        cp /run/start6858/x/labwc.log out/lost-$i-$way.log
        sh desk.sh down 2> /dev/null
    done
done
