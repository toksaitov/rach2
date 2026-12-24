#!/bin/sh
# races.sh TREE: races.c on TREE's three kernels with hold.py's holds, and
# what i686 and the lock checker's kernel answer otherwise than x86-64.
S=$(cd "$(dirname "$0")" && pwd)
export W="${W:-/tmp/memory-files}" LIMIT="${LIMIT:-60}"
sh "$S/build.sh" "$1" hold "$S/hold.py" || exit 1
sh "$S/guest.sh" each races hold > "$W/races.out" 2>&1
for k in 64 32 dep; do
    sed -n 's/^races: //p; /panic/p' "$W/r/races-$k/text" > "$W/races.$k"
done
cat "$W/races.64"
for k in 32 dep; do
    if diff "$W/races.64" "$W/races.$k"; then echo "$k: the same"; fi
done
