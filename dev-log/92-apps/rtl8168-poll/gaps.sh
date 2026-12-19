#!/bin/sh
# gaps.sh LOG [FROM TO]: the replies, the longest interval between two of
# them and where it ended, from `ping -D` output, optionally only between the
# Unix times FROM and TO.
awk -v from="${2:-0}" -v to="${3:-9999999999}" -F'[][]' '
/bytes from/ { t = $2 + 0; if (t < from || t > to) next; n++; if (p && t - p > m) { m = t - p; at = t } p = t }
/transmitted/ { tx = $0 }
END { printf "replies %d longest gap %.3f s ending %s; %s\n", n, m, strftime("%H:%M:%S", at, 1), tx }' "$1"
