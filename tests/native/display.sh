#!/bin/sh
# display.sh: the Lenovo's display, touchpad and kept file, as the native
# cases display/* of gpu.cases check them on the release's trial boot: the
# rows of 76's checkpoint slice that need the machine.
#
#   display.sh drm
#   display.sh weston
#   display.sh touchpad
#   display.sh kept SUMS
#
# Run as root by etude-guest in the case's workspace, which holds the
# programs the case stages:
#
#   drm       drmprobe on the panel's card with any desktop session ended
#             first, so that the probe takes the card's master: every mode
#             of the panel set, 1366x768 among them, a flip and the CRC rows,
#             `DRMPROBE OK`
#   weston    `desktopctl choose kiosk` and `start` run the desktop's
#             kiosk session, then SIGKILL to its
#             Weston: five seconds later no Weston runs, the session's
#             supervisor runs and has started none, and the kernel's log has
#             the console's return, `console: cardN: taken back from a
#             master`
#   touchpad  evprobe touchpad: the Synaptics pad's event device and each
#             axis as Debian's kernel gives them, `EVPROBE OK`
#   kept      the data partition, /dev/disk0p6, read where it is mounted
#             already, as on a root whose fstab mounts it, and otherwise
#             mounted read-only in the case's own mount namespace, and its
#             `kept` file, written by 76-15c before an update of the root,
#             with the SHA-256 that SUMS, kept.sha256, gives it
#
# The session is the desktop's (vendor/gnu/desktop): user `desktop`, the
# kiosk's socket /run/user/1001/wayland-0, its supervisor's pid in
# /run/rach2-desktop.pid. Every check leaves the session as it found it:
# the kiosk running when it ran, another session when one ran, either
# started again with desktopctl start, and otherwise none, which SIGUSR2
# leaves.
# Prints `display: result: CHECK: pass` or `fail: why`, and exits 0 on a pass.
set -eu

socket=/run/user/1001/wayland-0
pidfile=/run/rach2-desktop.pid
data=/dev/disk0p6
check=${1:-}
found=0 mounted='' found_session='' found_choice=''

fail()
{
    echo "display: result: $check: fail: $*"
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$mounted" ] || umount "$mounted" 2> /dev/null || :
    session_restore || echo "display: session: not left as it was found" >&2
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# wait_for TEST...: run TEST every 0.1 s until it succeeds, 600 tries at
# most; the status is TEST's last.
wait_for()
{
    tries=0
    until "$@"; do
        tries=$((tries + 1))
        [ "$tries" -lt 600 ] || return 1
        sleep 0.1
    done
}

session_up() { [ -S "$socket" ] && pgrep -x weston > /dev/null; }

# desktop_state KEY: the value of KEY in the supervisor's state, as
# desktopctl current prints it, or nothing when there is no supervisor.
desktop_state()
{
    [ -f "$pidfile" ] || return 0
    desktopctl current 2> /dev/null | awk -v k="$1" '$1 == k { print $2 }'
}

# no_session: whether no Weston is left and the supervisor, when there is
# one that has written its state, runs no session.
no_session()
{
    ! pgrep -x weston > /dev/null || return 1
    s=$(desktop_state session)
    [ -z "$s" ] || [ "$s" = none ]
}

# session_end: have the supervisor end whatever session it runs, so that a
# program may take the card's master, and wait until none runs; 1 when a
# Weston runs that is not the desktop's or the session does not end.
session_end()
{
    ! no_session || return 0
    [ -f "$pidfile" ] || return 1
    kill -USR2 "$(cat "$pidfile")"
    wait_for no_session
}

# desktop_start: have the supervisor start its session, and wait until the
# one it starts for this request serves; 1 when that one ends first. An
# earlier session, about to end, may have the same socket and a Weston.
desktop_start()
{
    reply=$(desktopctl start) || return 1
    desktopctl wait "${reply#accepted }" > /dev/null
}

# session_start: have the supervisor start the kiosk, in place of its saved
# choice until the session's stop, and wait until it serves.
session_start()
{
    session_up && return 0
    [ -f "$pidfile" ] || return 1
    desktopctl choose kiosk > /dev/null || return 1
    desktop_start && session_up
}

# session_restore: leave the session as the check found it.
session_restore()
{
    if [ "$found" = 1 ]; then
        session_start
        return
    fi
    session_end || return 1
    [ -n "$found_session" ] || return 0
    [ "$found_session" = "$found_choice" ] || desktopctl choose "$found_session" > /dev/null || return 1
    desktop_start
}

if session_up; then
    found=1
else
    found_session=$(desktop_state session) found_choice=$(desktop_state choice)
    [ "$found_session" != none ] || found_session=''
fi

# new_log LAST: the kernel's lines after the line LAST, which the log, a
# ring, may already have dropped; then every line it has.
new_log()
{
    dmesg | awk -v last="$1" '$0 == last { n = 0; next } { line[++n] = $0 }
        END { for (i = 1; i <= n; i++) print line[i] }'
}

case $check in
    drm)
        [ -x ./drmprobe ] || fail "no drmprobe in the workspace"
        session_end || fail "a Weston not the desktop's holds the display, or the session did not end"
        status=0
        ./drmprobe > drmprobe.out 2>&1 || status=$?
        cat drmprobe.out
        [ "$status" = 0 ] || fail "drmprobe exited $status: $(tail -n 1 drmprobe.out)"
        grep -qx 'DRMPROBE MODE 1366x768' drmprobe.out || fail "no mode 1366x768 was set"
        grep -q '^DRMPROBE FLIP ' drmprobe.out || fail "no flip"
        grep -qx 'DRMPROBE OK' drmprobe.out || fail "no DRMPROBE OK"
        ;;
    weston)
        [ -f "$pidfile" ] || fail "no desktop supervisor"
        sup=$(cat "$pidfile")
        session_start || fail "the session did not start"
        westons=$(pgrep -x weston | tr '\n' ' ')
        [ -n "$westons" ] || fail "no weston runs"
        last=$(dmesg | tail -n 1)
        # shellcheck disable=SC2086 # process ids
        kill -KILL $westons
        sleep 5
        new_log "$last" > kill.log
        cat kill.log
        left=$(pgrep -x weston | tr '\n' ' ')
        [ -z "$left" ] || fail "weston runs 5 s after the kill: $left"
        kill -0 "$sup" 2> /dev/null || fail "the supervisor $sup has gone"
        grep -q 'console: card[0-9]*: taken back from a master' kill.log ||
            fail "the kernel's log has no console return"
        ;;
    touchpad)
        [ -x ./evprobe ] || fail "no evprobe in the workspace"
        status=0
        ./evprobe touchpad > evprobe.out 2>&1 || status=$?
        cat evprobe.out
        [ "$status" = 0 ] || fail "evprobe exited $status"
        grep -qx 'EVPROBE OK' evprobe.out || fail "no EVPROBE OK"
        ;;
    kept)
        [ -b "$data" ] || fail "no data partition $data"
        want=$(sed -n 's/^\([0-9a-f]\{64\}\)  kept$/\1/p' "${2:-/dev/null}")
        [ -n "$want" ] || fail "no list that names kept"
        # The kernel refuses a second mount of a mounted device, so the file
        # is read through the mount that holds it.
        from=$(awk -v d="$data" '$1 == d { print $2; exit }' /proc/mounts)
        if [ -z "$from" ]; then
            mkdir -p data
            mount -t ext4,ext3,ext2 -o ro "$data" data || fail "$data would not mount read-only"
            mounted=$PWD/data from=$PWD/data
        fi
        [ -f "$from/kept" ] || fail "no kept file on $data"
        got=$(sha256sum "$from/kept" | cut -d ' ' -f 1)
        echo "display: kept: $(cat "$from/kept"), sha256 $got"
        [ "$got" = "$want" ] || fail "kept's SHA-256 is $got, not $want"
        ;;
    *)
        echo "usage: display.sh drm|weston|touchpad|kept SUMS" >&2
        exit 2
        ;;
esac
echo "display: result: $check: pass"
