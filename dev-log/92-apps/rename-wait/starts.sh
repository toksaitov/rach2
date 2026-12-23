#!/bin/sh
#
# starts.sh: starts of programs in two guests in turn, with flushes of the
# disk that cost nothing and flushes that cost COST microseconds.
#
# Usage: starts.sh OUT COST ROUNDS PROGRAM... -- DIR...
#
# Each DIR is a guest that guest.sh started, with measure.py and its files in
# /data/bench. A round starts each PROGRAM in each DIR once at 0 and once at
# COST, warm, and round 0, before the others, does so cold, each start in a
# guest just started again; the order of 0 and COST changes from round to
# round. ROUNDS is the last round, or `cold` for round 0 alone. The records
# come to OUT/DIR's last name/. One line a start says when its window came and
# was drawn.
set -u
here=$(cd "$(dirname "$0")" && pwd)
out=$1 cost=$2 rounds=$3
shift 3
programs=
while [ "$1" != -- ]; do programs="$programs $1"; shift; done
shift

desk()
{
    sh "$here/guest.sh" ssh "$1" 'cd /data/bench; mkdir -p out; START_SOFTWARE=1 PATH=/data/bench/bin:$PATH sh desk.sh up' < /dev/null
}

# one DIR COST TAG PROGRAM
one()
{
    sh "$here/guest.sh" flush "$1" "$2"
    sh "$here/guest.sh" ssh "$1" "cd /data/bench; PATH=/data/bench/bin:\$PATH python3 measure.py $3 $4" < /dev/null |
        sed "s/^/$(basename "$1") /"
    sh "$here/guest.sh" flush "$1" 0
}

for dir; do
    mkdir -p "$out/$(basename "$dir")"
    desk "$dir"
done
for program in $programs; do
    for c in 0 "$cost"; do
        for dir; do
            sh "$here/guest.sh" restart "$dir" > /dev/null && desk "$dir"
            one "$dir" "$c" "$program-cold-$c-0" "$program"
        done
    done
done
[ "$rounds" != cold ] || rounds=0
round=1
while [ "$round" -le "$rounds" ]; do
    costs="0 $cost"
    [ $((round % 2)) -eq 1 ] || costs="$cost 0"
    for program in $programs; do
        for c in $costs; do
            for dir; do one "$dir" "$c" "$program-warm-$c-$round" "$program"; done
        done
    done
    round=$((round + 1))
done
for dir; do
    sh "$here/guest.sh" ssh "$dir" 'cd /data/bench && tar -cf - out' < /dev/null | tar -C "$out/$(basename "$dir")" -xf -
done
