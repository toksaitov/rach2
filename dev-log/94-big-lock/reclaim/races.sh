#!/bin/sh
# races.sh TREE: races.c on TREE's x86-64, i686 and lock checker's kernels with
# hold.py's holds: every race with its protection in one guest, then each
# without it in a guest of its own, since what it breaks stays broken. Needs
# TREE clean; ../proc-files/build.sh builds the kernels into $W/k.
S=$(cd "$(dirname "$0")" && pwd)
export W="${W:-/tmp/reclaim}"
[ -n "$HELD" ] || sh "$S/../proc-files/build.sh" "$1" hold "$S/hold.py" || exit 1
one() {
    for r in ${ROWS:-0 1 2 3 4 5 6 7 8 9 10 11 12 13}; do
        arg=$r
        [ "$r" = 0 ] || arg=$r,1
        LIMIT=30 T="$r" sh "$S/guest.sh" hold "$1" races "$arg" > "$W/races.$1.$r" 2>&1
        grep -a "^races: \|panic: \|lockdep: \|^guest: " "$W/races.$1.$r" "$W/r/hold$1-races-$r/log" -h | tr -d '\r' |
            grep -v "panic: timeout" | awk '!seen[$0]++' | grep -v "^races: end: 0 wrong" ||
            echo "races: race $r: the guest stopped with no answer"
    done > "$W/races.$1"
}
one 64 & one 32 & one dep & wait
for k in 64 32 dep; do echo "== $k"; cat "$W/races.$k"; done
