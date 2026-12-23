#!/bin/sh
#
# run.sh: the starts of six programs, in an order that is always the same, so
# that two kernels compare.
#
# Usage: run.sh first|cold|warm|counting [PROGRAM...]
#        run.sh clean
#
# `first` starts each PROGRAM, or all of PROGRAMS below, once in the account's
# home, which it makes when it is missing; what it sets up there is the state
# the others start from. `cold` starts each once and is run right after a
# restart, before anything else has read their files. `warm` starts each once
# without a count and then three times. `counting` starts each eight times,
# with and without the profile and the samples of the waits in turn, to show
# what these cost. `clean` removes the account, its home and this directory.
#
# The records are out/PROGRAM-MODE*.json, which table.py reads. A run ends
# before its next program when somebody is signed in. Nobody signs in to a
# program, and each but Steam has no network. Runs as root.
set -u
cd "$(dirname "$0")" || exit 1
PROGRAMS='firefox chromium code steam idea blender'
lock=/proc/sys/kernel/lock_stat

# alone: whether no person's account is signed in.
alone()
{
    ! loginctl list-sessions --no-legend | awk '$2 >= 1000 && $3 != "startbench" { someone = 1 } END { exit !someone }'
}

# one TAG PROGRAM [OPTION...]: one start.
one()
{
    tag=$1 program=$2
    shift 2
    case $program in
    firefox) python3 start.py "$@" -n -t 'Firefox' "$tag" firefox ;;
    chromium) python3 start.py "$@" -n -t 'chromium$' "$tag" chromium ;;
    code) python3 start.py "$@" -n -s 8 "$tag" code ;;
    steam) python3 start.py "$@" -w 600 -s 8 -t 'Sign in' "$tag" steam ;;
    idea) python3 start.py "$@" -n -w 120 "$tag" idea ;;
    blender) python3 start.py "$@" -n -s 8 "$tag" blender ;;
    *) echo "start: no program $program" >&2; exit 2 ;;
    esac
}

mode=${1:-}
[ $# -eq 0 ] || shift
case $mode in
first | cold | warm | counting) ;;
clean)
    sh desk.sh down
    if pgrep -u startbench > /dev/null; then
        echo "start: processes of the account still run" >&2
        exit 1
    fi
    userdel -r startbench
    rm -rf /tmp/.org.chromium.Chromium.* "$PWD"
    exit
    ;;
*)
    sed -n 's/^# Usage: /usage: /p; s/^#        run/       run/p' "$0" >&2
    exit 2
    ;;
esac
[ -x waits ] || gcc -O2 -o waits waits.c || exit 1
alone || { echo "start: somebody is signed in" >&2; exit 1; }
systemctl is-system-running --wait > /dev/null
trap 'sh desk.sh down; [ ! -e $lock ] || echo 0 > $lock' EXIT
trap 'exit 130' INT TERM HUP
sh desk.sh up || exit 1
[ ! -e $lock ] || echo 1 > $lock
echo "start: $mode: up $(cut -d ' ' -f 1 /proc/uptime) s, $(cut -c 1-100 /proc/version)"
for program in ${*:-$PROGRAMS}; do
    alone || { echo "start: somebody signed in" >&2; exit 1; }
    case $mode in
    first | cold) one "$program-$mode" "$program" -k -x ;;
    warm)
        one "$program-again" "$program"
        for i in 1 2 3; do one "$program-warm$i" "$program" -k -x; done
        ;;
    counting)
        one "$program-again" "$program"
        for i in 1 2 3 4; do
            one "$program-plain$i" "$program"
            one "$program-count$i" "$program" -k -x
        done
        ;;
    esac
done
