#!/bin/sh
#
# lenovo_lock.sh: take, read and give back the Lenovo's lock, which lets one
# holder at a time work on the machine, whichever account reaches it.
#
# Usage: lenovo_lock.sh take CARD
#        lenovo_lock.sh free CARD
#        lenovo_lock.sh read
#        lenovo_lock.sh clear
#
# The lock is the directory /data/rach2-lock on the Lenovo's data partition,
# which one mkdir makes for one caller alone, and the file `holder` in it,
# which the shell's noclobber makes with O_EXCL, so that two callers whose
# mkdir both succeed, as uutils' mkdir 0.10.0 lets them, still make one. It
# has four lines: `account` and the caller's user name; `loop` and the state
# directory of the caller's worker loop, RACH2_WORKER_STATE, or `-` outside a
# loop; `card` and CARD, what the holder works on, such as `#N` for a task,
# `release M` or `checkpoint NN`; and `since` and the time of the take in UTC.
# The lock is the caller's when its first three lines are the caller's. A
# character of these fields other than a letter, a digit, a blank or one of
# `#./:@_-` is written as `_`.
#
# `take` makes the lock with the caller's holder, or finds it the caller's,
# and exits 0; while another holds it, it says the holder on stderr and exits
# 1. `free` removes the lock when it is the caller's, and exits 0, as it does
# when the lock is free; while another holds it, it says the holder on stderr,
# changes nothing and exits 1. `read` exits 0 when the lock is free, and 1,
# with the holder on stdout, while it is held. `clear` removes the lock
# whoever holds it, prints its holder and exits 0; it is the manager's alone,
# for a stale lock, once `session.pl -q` says that the holder's session has
# ended. The holder is said in one line, `ACCOUNT, loop LOOP, for CARD since
# TIME`, without the loop outside one, or as `an unnamed holder` while the
# taker is still writing it.
#
# Each command is one ssh, as root, to RACH2_MACHINE_ADDRESS, 192.168.0.106
# by default, with the private key RACH2_MACHINE_KEY,
# ~/.ssh/id_ed25519_rach2_lenovo by default, bounded to 30 seconds by
# bound.pl. The team's accounts on the testing host name the Lenovo's
# Tailscale name and their own keys in these two variables, or, when the
# address is not set, as shell assignments in ~/.config/rach2/machine,
# which a loop reads since it starts without the login shell. A command exits
# 3, with the reason on stderr, when the lock cannot be read or changed: there
# is no key, the machine does not answer, it runs a system that has not
# mounted /data, or the ssh fails; a caller counts that as held. Exit 2 is a
# usage error.
#
# RACH2_LENOVO_LOCK, when set, names a directory of this machine that stands
# for the lock, and the command runs here, with no ssh and no mount checked,
# for the host tests.

set -u

usage()
{
    sed -n 's/^# Usage: /usage: /p; s/^#        /       /p' "$0" >&2
    exit 2
}

# clean TEXT: print TEXT with each character that the header does not allow
# turned to `_`, so that it can go between single quotes in a script.
clean()
{
    printf '%s' "$1" | tr -c 'A-Za-z0-9 #./:@_-' '_'
}

# holder: print the holder of the lock file on stdin as one line, as the
# header says.
holder()
{
    awk '$1 == "account" { a = $2 }
        $1 == "loop" { l = $2 }
        $1 == "card" { c = substr($0, 6) }
        $1 == "since" { t = $2 }
        END {
            if (a == "")
                print "an unnamed holder"
            else
                print a (l != "-" ? ", loop " l : "") ", for " c " since " t
        }'
}

op=${1:-}
case $op in
    take | free)
        [ $# -eq 2 ] && [ -n "$2" ] || usage
        card=$(clean "$2") ;;
    read | clear)
        [ $# -eq 1 ] || usage
        card= ;;
    *) usage ;;
esac
account=$(clean "$(id -un)")
loop=$(clean "${RACH2_WORKER_STATE:--}")
since=$(date -u '+%Y-%m-%dT%H:%MZ')

# The script that runs on the machine, with the lock and the mount that must
# hold it, or nothing, as its arguments. It exits as the header says, and
# prints the lock's file for the holder the header says.
# shellcheck disable=SC2016 # the machine's shell expands it
body='L=$1
if [ -n "$2" ] && ! grep -q " $2 " /proc/mounts; then
    echo "lenovo-lock: $2 is not mounted" >&2
    exit 3
fi
if [ ! -d "${L%/*}" ]; then
    echo "lenovo-lock: ${L%/*} is missing" >&2
    exit 3
fi
mine="account $account
loop $loop
card $card"
gone()
{
    rm -f "$L/holder" && rmdir "$L" && return 0
    echo "lenovo-lock: $L could not be removed" >&2
    exit 3
}
case $op in
take)
    if mkdir "$L" 2> /dev/null &&
        (set -C && printf "%s\nsince %s\n" "$mine" "$since" > "$L/holder") 2> /dev/null; then
        exit 0
    fi
    if [ ! -d "$L" ]; then
        echo "lenovo-lock: $L could not be made" >&2
        exit 3
    fi
    [ "$(sed -n 1,3p "$L/holder" 2> /dev/null)" != "$mine" ] || exit 0
    cat "$L/holder" 2> /dev/null
    exit 1 ;;
free)
    [ -d "$L" ] || exit 0
    if [ "$(sed -n 1,3p "$L/holder" 2> /dev/null)" = "$mine" ]; then
        gone
        exit 0
    fi
    cat "$L/holder" 2> /dev/null
    exit 1 ;;
read)
    [ -d "$L" ] || exit 0
    cat "$L/holder" 2> /dev/null
    exit 1 ;;
clear)
    [ -d "$L" ] || exit 0
    cat "$L/holder" 2> /dev/null
    gone
    exit 0 ;;
esac'
script=$(printf "op='%s' account='%s' loop='%s' card='%s' since='%s'\n%s\n" \
    "$op" "$account" "$loop" "$card" "$since" "$body")

if [ -n "${RACH2_LENOVO_LOCK:-}" ]; then
    out=$(printf '%s\n' "$script" | sh -s -- "$RACH2_LENOVO_LOCK" '')
    rc=$?
else
    # An account's loops run without its login shell, so the account names
    # the machine in this file as well as in its environment.
    conf=$HOME/.config/rach2/machine
    if [ -z "${RACH2_MACHINE_ADDRESS:-}" ] && [ -f "$conf" ]; then
        # shellcheck source=/dev/null
        . "$conf"
    fi
    address=${RACH2_MACHINE_ADDRESS:-192.168.0.106}
    key=${RACH2_MACHINE_KEY:-$HOME/.ssh/id_ed25519_rach2_lenovo}
    if [ ! -f "$key" ]; then
        echo "lenovo-lock: no key at $key; name it in RACH2_MACHINE_KEY" >&2
        exit 3
    fi
    out=$(printf '%s\n' "$script" | perl "$(dirname "$0")/bound.pl" 30 \
        ssh -i "$key" -o BatchMode=yes -o ConnectTimeout=10 \
        -o ServerAliveInterval=5 -o ServerAliveCountMax=2 -o LogLevel=ERROR \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no \
        "root@$address" sh -s -- /data/rach2-lock /data)
    rc=$?
fi
case $op.$rc in
    take.0 | free.0) ;;
    take.1 | free.1) echo "lenovo-lock: held by $(printf '%s\n' "$out" | holder)" >&2 ;;
    read.1) printf '%s\n' "$out" | holder ;;
    clear.0) [ -z "$out" ] || printf '%s\n' "$out" | holder ;;
    read.0) ;;
    *)
        [ "$rc" -eq 3 ] || echo "lenovo-lock: the lock could not be read or changed: status $rc" >&2
        rc=3 ;;
esac
exit "$rc"
