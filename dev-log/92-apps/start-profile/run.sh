#!/bin/sh
#
# run.sh: the starts of six programs, in an order that is always the same, so
# that two kernels compare.
#
# Usage: run.sh first|cold|warm|counting [PROGRAM...]
#        run.sh install
#        run.sh copies
#        run.sh arm|disarm
#        run.sh clean
#
# `first` starts each PROGRAM, or all of PROGRAMS below, once in the account's
# home, which it makes when it is missing; what it sets up there is the state
# the others start from. `cold` starts each once and is run right after a
# restart, before anything else has read their files. `warm` starts each once
# without a count and then three times. `counting` starts each eight times,
# with and without the profile and the samples of the waits in turn, to show
# what these cost. `install` has Steam's updater install its last update once
# more, from the packages that it keeps (install.py). `copies` starts Steam
# three times as it is and three times with the copies of its container's
# files, which a start removes and makes anew, removed before it, in turn.
# `arm` has the next start
# of Rach2, and that one alone, carry `rach2.cycleaccount`, with which the
# kernel counts each call's time, and leaves the restart to the caller;
# `disarm` puts the menu back. `clean` removes the account, its home and this
# directory. ahead.sh gives it modes of its own, each one start of a PROGRAM.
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
    steam) python3 start.py "$@" -u -w 600 -s 8 -t 'Sign in' "$tag" steam ;;
    idea) python3 start.py "$@" -n -w 120 "$tag" idea ;;
    blender) python3 start.py "$@" -n -s 8 "$tag" blender ;;
    *) echo "start: no program $program" >&2; exit 2 ;;
    esac
}

mode=${1:-}
[ $# -eq 0 ] || shift
case $mode in
first | cold | warm | counting | install | copies | without-* | ahead-*) ;;
arm)
    set -e
    slot=$(rach2-bootctl status | sed -n 's/^bootctl: boot.cfg: first sector \([0-9]*\), \([0-9]*\) sectors.*/skip=\1 count=\2/p')
    # shellcheck disable=SC2086 # two words
    dd if=/dev/bootpart bs=512 status=none $slot | tr -d '\000' > menu.before
    line=
    for word in $(cat /proc/cmdline); do
        case $word in rach2.generation=* | rach2.cycleaccount) ;; *) line="$line $word" ;; esac
    done
    cat > menu.counted <<X
# One start of the installed kernel that counts each call's time.
if [ "\${next_entry}" = "recovery" ]; then
    set next_entry=
    save_env next_entry
    search --no-floppy --fs-uuid --set=root 1ACE-F00D
    multiboot2 /boot/kernel$line rach2.cycleaccount
    boot
fi
X
    rach2-bootctl config menu.counted
    rach2-bootctl trial recovery
    exit
    ;;
disarm)
    rach2-bootctl config menu.before && rm menu.before menu.counted
    exit
    ;;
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
if [ "$(uname -s)" = Linux ] && [ ! -e /sys/kernel/debug/bkl ] && [ ! -x kprof ]; then
    gcc -dM -E -include sys/syscall.h -x c /dev/null |
        sed -n 's/^#define __NR_\([a-z0-9_]*\) \([0-9]*\)$/[\2] = "\1",/p' > calls.h
    gcc -O2 -o kprof kprof.c || exit 1
fi
alone || { echo "start: somebody is signed in" >&2; exit 1; }
systemctl is-system-running --wait > /dev/null
trap 'sh desk.sh down; [ ! -e $lock ] || echo 0 > $lock' EXIT
trap 'exit 130' INT TERM HUP
sh desk.sh up || exit 1
[ ! -e $lock ] || echo 1 > $lock
echo "start: $mode: up $(cut -d ' ' -f 1 /proc/uptime) s, $(cut -c 1-100 /proc/version)"
if [ "$mode" = install ]; then
    python3 install.py steam-install
    exit
fi
if [ "$mode" = copies ]; then
    one steam-again steam
    for i in 1 2 3; do
        for way in kept gone; do
            alone || exit 1
            [ $way = kept ] || rm -rf /home/startbench/.local/share/Steam/steamrt64/pv-runtime/*/var/tmp-*
            sync
            sleep 2
            one "steam-$way$i" steam -k -x
        done
    done
    exit
fi
for program in ${*:-$PROGRAMS}; do
    alone || { echo "start: somebody signed in" >&2; exit 1; }
    case $mode in
    first | cold | without-* | ahead-*) one "$program-$mode" "$program" -k -x ;;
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
