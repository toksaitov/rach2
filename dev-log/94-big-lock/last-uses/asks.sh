#!/bin/sh
# asks.sh OLD NEW: asks.c on the kernels of two tags of build.sh, 64, 32 and mix,
# and the answers in which they differ, which it leaves in $W/r/asks-TAG-KIND.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/last-reads}; export W
export PROGS="$S" QUIET=1 WORDS="panic=-1 rach2.loglevel=4"
sh "$S/../last-reads/guest.sh" asks "$1" 64 32 mix && sh "$S/../last-reads/guest.sh" asks "$2" 64 32 mix || exit 1
for k in 64 32 mix; do
    echo "$k: $(wc -l < "$W/r/asks-$2-$k") lines, $(tail -1 "$W/r/asks-$2-$k")"
    diff "$W/r/asks-$1-$k" "$W/r/asks-$2-$k" && echo "$k: the same"
done
