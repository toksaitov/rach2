#!/bin/sh
# test_lenovo_lock.sh: cases of lenovo_lock.sh on the Lenovo itself, which
# prove that its lock keeps one holder and that board.sh reads it.
#
#   race   two loops take the lock at once, ROUNDS times: each time exactly
#          one wins, the lock names it, the loser's free is refused and
#          leaves the lock, and the winner's removes it
#   busy   board.sh's lenovo_busy, given a board with a step on the Lenovo
#          Ready, reads the lock held while a loop holds it, so that `next`
#          offers no such card, and free once the loop has freed it
#
# Usage: sh tools/flow/test_lenovo_lock.sh [ROUNDS]
#
# ROUNDS is 20 by default. The cases reach the machine as lenovo_lock.sh
# does, through RACH2_MACHINE_ADDRESS and RACH2_MACHINE_KEY, or work on the
# directory RACH2_LENOVO_LOCK names. They run only while the lock is free,
# hold it for a moment at a time as the loops `test-lenovo-lock/a` and
# `test-lenovo-lock/b` of this account, and free it on every exit. Each case
# prints `test_lenovo_lock: CASE: pass` or its failure, and the status is 1
# after any.

flow=$(cd "$(dirname "$0")" && pwd)
lock=$flow/lenovo_lock.sh
rounds=${1:-20}
case $rounds in '' | *[!0-9]*) echo 'usage: test_lenovo_lock.sh [ROUNDS]' >&2; exit 2 ;; esac
mkdir -p "${TMPDIR:-build/tmp}" || exit 1
w=$(mktemp -d "$(cd "${TMPDIR:-build/tmp}" && pwd)/lenovolock.XXXXXX") || exit 1
card='#test-lenovo-lock'

# as LOOP COMMAND...: run lenovo_lock.sh COMMAND as the loop LOOP.
as()
{
    as_loop=$1
    shift
    RACH2_WORKER_STATE=test-lenovo-lock/$as_loop sh "$lock" "$@"
}

trap 'as a free "$card" 2> /dev/null; as b free "$card" 2> /dev/null; rm -rf "$w"' EXIT
trap 'exit 1' HUP INT TERM
status=0

# verdict CASE [FAILURE]: print the case's outcome.
verdict()
{
    if [ -z "$2" ]; then
        echo "test_lenovo_lock: $1: pass"
    else
        echo "test_lenovo_lock: $1: failed: $2"
        status=1
    fi
}

rc=0
holder=$(sh "$lock" read 2> "$w/err") || rc=$?
case $rc in
    0) ;;
    1) echo "test_lenovo_lock: the lock is held by $holder; run the cases while it is free" >&2; exit 1 ;;
    *) echo "test_lenovo_lock: the lock cannot be read: $(cat "$w/err")" >&2; exit 1 ;;
esac

failure=
i=0
while [ "$i" -lt "$rounds" ] && [ -z "$failure" ]; do
    i=$((i + 1))
    rm -f "$w/go"
    for l in a b; do
        (
            until [ -e "$w/go" ]; do :; done
            rc=0
            as "$l" take "$card" 2> /dev/null || rc=$?
            echo "$rc" > "$w/$l"
        ) &
    done
    : > "$w/go"
    wait
    ra=$(cat "$w/a") rb=$(cat "$w/b")
    case $ra$rb in
        01) win=a lose=b ;;
        10) win=b lose=a ;;
        *) failure="round $i: the takes exited $ra and $rb"; break ;;
    esac
    held=$(sh "$lock" read)
    case $held in
        *", loop test-lenovo-lock/$win, for $card since "*) ;;
        *) failure="round $i: $win won, but the lock is held by $held"; break ;;
    esac
    rc=0
    as "$lose" free "$card" 2> /dev/null || rc=$?
    [ "$rc" -eq 1 ] || { failure="round $i: the loser's free exited $rc"; break; }
    [ "$(sh "$lock" read)" = "$held" ] ||
        { failure="round $i: the loser's free changed the lock"; break; }
    as "$win" free "$card" || { failure="round $i: the winner's free failed"; break; }
    rc=0
    sh "$lock" read > /dev/null || rc=$?
    [ "$rc" -eq 0 ] || failure="round $i: the lock reads $rc after the winner's free"
done
verdict race "$failure"

# The board of one Ready step on the Lenovo, in the fields that board.sh's
# items prints: number, Status, state, labels, assignees.
t=$(printf '\t')
# shellcheck disable=SC2034 # lenovo_busy, read from board.sh, reads it
board="47${t}Ready${t}47${t}OPEN${t}bug,lenovo${t}${t}0${t}${t}${t}OPEN${t}m${t}a step"
# lenovo_busy, read from board.sh, sets busy.
busy=
eval "$(sed -n "/^LIB='/,/^}'\$/p; /^lenovo_busy()\$/,/^}\$/p" "$flow/board.sh")"
failure=
if ! as a take "$card" 2> "$w/err"; then
    failure="the take failed: $(cat "$w/err")"
else
    lenovo_busy
    held=$busy
    as a free "$card" || failure="the free failed"
    lenovo_busy
    free=$busy
    [ -n "$failure" ] || [ "$held" = 1 ] ||
        failure="lenovo_busy read '$held' while the lock was held"
    [ -n "$failure" ] || [ "$free" = 0 ] ||
        failure="lenovo_busy read '$free' once the lock was free"
fi
verdict busy "$failure"
exit "$status"
