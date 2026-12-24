#!/bin/sh
# sizes.sh: the size limits, judged over the changed C files of the working tree
set -u
T=build/tmp/ends
[ -x $T/sizecheck ] || cc -o $T/sizecheck tools/verify/sizecheck.c || exit 2
main=$(cd "$(git rev-parse --git-common-dir)/.." && pwd)
pm=$main/build/host-tools/native/bin/pmccabe
[ -x "$pm" ] || pm=pmccabe
{ git diff --name-only HEAD; git ls-files -o --exclude-standard rach2 tests; } | grep '\.c$' | sort -u > $T/sizefiles
"$pm" $(cat $T/sizefiles) > $T/pmccabe.txt 2>/dev/null
awk -F: 'NR == FNR { want[$0] = 1; next } $1 in want' $T/sizefiles tools/verify/sizes.reasons > $T/reasons
$T/sizecheck --pmccabe $T/pmccabe.txt $T/reasons $(cat $T/sizefiles)
