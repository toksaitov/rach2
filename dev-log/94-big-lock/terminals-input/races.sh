#!/bin/sh
# races.sh TAG PROG LETTERS: the races of PROG on the held kernels TAG of
# build.sh: pts cbdojtgvmuwn, con ralkye or inp bmoqgwkpnxcu. All with their
# protection, one after another, and then each alone without it, on x86-64, i686
# and the lock checker's kernel. A guest that prints no row stopped or panicked,
# and a line says so. For con's r and e lines.py reads the port's file.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/terminals-input}
export W
echo "=== with"
sh "$S/guest.sh" "$2" "$3" "$1" | grep -v HOLDS
echo "=== without"
for l in $(echo "$3" | tr a-z A-Z | sed 's/./& /g'); do
    LIMIT=20 sh "$S/guest.sh" "$2" "$l" "$1" > /dev/null 2>&1
    for k in 64 32 dep; do
        f=$W/r/$2-$l-$1-$k
        row=$(tr -d '\r' < "$f" | grep -aE 'right:|WRONG:' | head -1)
        echo "$k: ${row:-no row} $(grep -aoE 'panic: stopped.*|lockdep: .*|hard LOCKUP.*' "$f" | head -1 | cut -c1-90)"
    done
done
