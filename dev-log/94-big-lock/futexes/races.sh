#!/bin/sh
# races.sh TAG [LETTERS]: the races of races.c on the held kernels TAG of
# build.sh, abcdefghijkl or the LETTERS: all with their protection, one after
# another, and then each alone without it, on x86-64, i686 and the lock checker's
# kernel. A guest that prints no row stopped or panicked, and a line says so.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/futexes}
export W
letters=${2:-abcdefghijkl}
echo "=== with"
sh "$S/guest.sh" races "$letters" "$1"
echo "=== without"
for l in $(echo "$letters" | tr a-z A-Z | sed 's/./& /g'); do
    LIMIT=15 sh "$S/guest.sh" races "$l" "$1" > /dev/null 2>&1
    for k in 64 32 dep; do
        f=$W/r/races-$l-$1-$k
        row=$(tr -d '\r' < "$f" | grep -aE 'right:|WRONG:' | head -1)
        echo "$k: ${row:-$l: no row} $(grep -aoE 'race: .*|panic: stopped.*|kheap: .*|lockdep: .*' "$f" | head -1 | cut -c1-90)"
    done
done
