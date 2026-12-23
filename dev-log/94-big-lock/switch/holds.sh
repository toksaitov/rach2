#!/bin/sh
# holds.sh PROGRAM KERNEL...: each counting kernel (holds.py) in turn under 1, 2
# and 4 pairs of futexes.c, built as PROGRAM, for 4 s each; the counts of a
# second in the middle, for a take of the run queues' lock.
here=$(cd "$(dirname "$0")" && pwd)
o=$(mktemp "${TMPDIR:-/tmp}/holds.XXXXXX") || exit 1
trap 'rm -f "$o"' EXIT
p=$1
shift
for n in 1 2 4; do
    for k; do
        LIMIT=5 sh "$here/guest.sh" "$k" "$p" "$o" "fx.trace=1 fx.pairs=$n" >/dev/null 2>&1
        grep -a takes "$o" | tail -n +2 | python3 -c "
import re, sys
v = [list(map(int, re.findall(r'(?:takes|met|waited|held) (\d+)', l))) for l in sys.stdin]
v = sorted((x for x in v if len(x) == 4 and x[0] > 1000), key=lambda x: x[3] / x[0])
x = v[len(v) // 4] if v else [1, 0, 0, 0]
print('%-24s %d pairs: %7d takes a 10^9 cycles, met %4.1f%%, waited %5.0f, held %5.0f cycles a take; waited %4.1f%% of 4 processors'
      % (sys.argv[1], int(sys.argv[2]), x[0], 100 * x[1] / x[0], 1000 * x[2] / x[0], 1000 * x[3] / x[0], x[2] / 4e4))" "$k" "$n"
    done
done
