#!/bin/sh
# races.sh TREE: races.c on TREE's x86-64, i686 and lock checker's kernels with
# hold.py's holds: every race with its protection in one guest, then each
# without it in a guest of its own, since what it breaks stays broken. Needs
# TREE clean; ../memory-files/build.sh builds the kernels into $W/k.
S=$(cd "$(dirname "$0")" && pwd)
export W="${W:-/tmp/page-lists}"
[ -n "$BUILT" ] || sh "$S/../memory-files/build.sh" "$1" hold "$S/hold.py" || exit 1
one() {
    for r in 0 1 2 3 4 5 6; do
        LIMIT=30 T="$r" sh "$S/guest.sh" hold "$1" races "$(echo "$r" | sed "s/[1-9]/&,1/")" > "$W/races.$1.$r" 2>&1
        grep -a "^races: \|panic\|lockdep: " "$W/races.$1.$r" | grep -v "^races: end: 0 wrong" ||
            echo "races: race $r: the guest stopped with no answer"
    done > "$W/races.$1"
}
one 64 & one 32 & one dep & wait
for k in 64 32 dep; do echo "== $k"; cat "$W/races.$k"; done
