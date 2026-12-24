#!/bin/sh
# compare.sh KERNEL ROUNDS TAG...: ../mappings/kinds.c's times of a turn, one
# process alone and four at once in microseconds, on each TAG's kernel in turn,
# one guest at a time; the least of each cell over the rounds. KERNEL is 64 or
# 32, and the kernels are $W/k/TAGKERNEL. The host must be idle: a round on two
# kernels takes half a minute.
S=$(cd "$(dirname "$0")" && pwd)
export W="${W:-/tmp/page-lists}"
bits=$1 rounds=$2
shift 2
mkdir -p "$W"
i=0
while [ "$i" -lt "$rounds" ]; do
    for t in "$@"; do
        T=$i sh "$S/guest.sh" "$t" "$bits" ../mappings/kinds r > "$W/kinds.$t$bits.$i" 2>&1
        grep -q 'kinds: OK' "$W/kinds.$t$bits.$i" || echo "compare: $t$bits: round $i failed"
    done
    i=$((i + 1))
done
for t in "$@"; do
    i=0
    while [ "$i" -lt "$rounds" ]; do
        sed -n "s/^rate: /$t|/p" "$W/kinds.$t$bits.$i"
        i=$((i + 1))
    done
done | awk -v tags="$*" '
    { split($0, at, "|"); tag = at[1]; name = substr(at[2], 1, 17); sub(/ +$/, "", name)
      split(substr(at[2], 18), v, " ")
      if (!(name in seen)) { seen[name] = 1; order[++n] = name }
      for (j = 1; j <= 2; j++)
          if (!((tag, name, j) in low) || v[j] + 0 < low[tag, name, j]) low[tag, name, j] = v[j] + 0 }
    END { m = split(tags, t, " "); printf "%-18s", "one, four at once"
      for (k = 1; k <= m; k++) printf "%16s", t[k]
      print ""
      for (i = 1; i <= n; i++) { printf "%-18s", order[i]
          for (k = 1; k <= m; k++) printf "%8.1f%8.1f", low[t[k], order[i], 1], low[t[k], order[i], 2]
          print "" } }'
