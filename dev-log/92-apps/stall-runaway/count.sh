#!/bin/sh
# count.sh OUT DEBUG [HOST_S CLOCK_US]: task 6671's counts of one run of
# memaccept's accept.sh, whose records are in OUT, with bkl/long drained into
# OUT/bkl-long.log as i686.sh's run drains it:
#
#   ssh   each SSH probe over 3 s or failed, by its case and its start in it
#   ping  each gap of over 1 s between ping's replies, the same way
#   hold  each hold of the big lock that bkl/long sampled at 16 ms or more,
#         once, by its processor, thread and take, at its largest age, with
#         its stack's functions from the kernel's symbols DEBUG
#
# bkl/long's clock is the guest's TSC in microseconds; HOST_S and CLOCK_US, a
# reading of the host's epoch seconds and of that clock at one moment, place
# a hold in its case, and without them a hold is given by that clock alone.

set -u
[ $# -ge 2 ] || {
    echo "usage: count.sh OUT DEBUG [HOST_S CLOCK_US]" >&2
    exit 2
}
out=$1 debug=$2 host=${3:-} clock=${4:-}

# The cases' windows: CASE START END in host epoch seconds.
awk '{ print "case", $1, $2, $3 }' "$out/windows" > "$out/.windows"

awk 'FNR == NR { c[++n] = $2; s[n] = $3; e[n] = $4; next }
    function at(t,   i) { for (i = 1; i <= n; i++) if (t >= s[i] && t <= e[i]) return "case " c[i] " +" sprintf("%.1f", t - s[i]) " s"; return "outside the cases" }
    NF >= 3 && $1 ~ /^[0-9.]+$/ {
        d = $2 - $1
        for (i = 1; i <= n; i++) if ($1 >= s[i] && $1 <= e[i]) all[i]++
        if (d > 3 || $3 != 0) { printf "ssh: %s: %.2f s, status %s\n", at($1), d, $3; for (i = 1; i <= n; i++) if ($1 >= s[i] && $1 <= e[i]) bad[i]++ }
    }
    END { for (i = 1; i <= n; i++) printf "ssh: case %s: %d probes, %d over 3 s or failed\n", c[i], all[i], bad[i] }' \
    "$out/.windows" "$out/ssh.log"

awk 'FNR == NR { c[++n] = $2; s[n] = $3; e[n] = $4; next }
    function at(t,   i) { for (i = 1; i <= n; i++) if (t >= s[i] && t <= e[i]) return "case " c[i] " +" sprintf("%.1f", t - s[i]) " s"; return "outside the cases" }
    /bytes from/ {
        t = substr($1, 2, length($1) - 2) + 0
        if (p && t - p > 1) { printf "ping: %s: gap %.2f s\n", at(p), t - p; for (i = 1; i <= n; i++) if (p >= s[i] && p <= e[i]) gaps[i]++ }
        for (i = 1; i <= n; i++) if (t >= s[i] && t <= e[i]) { r[i]++; if (p >= s[i] && t - p > g[i]) g[i] = t - p }
        p = t
    }
    END { for (i = 1; i <= n; i++) printf "ping: case %s: %d replies, %d gaps over 1 s, the longest %.2f s\n", c[i], r[i], gaps[i], g[i] }' \
    "$out/.windows" "$out/ping.log"

# A hold's record: clock_us age_us steal_us gap_us cpu pid comm vector
# syscall pc[8]. The same hold appears in each drain while it lasts, and
# once more for each later sample; samples of one processor and thread whose
# takes lie within 2 ms are one hold, kept at its largest age.
awk '$1 ~ /^[0-9]+$/ && NF == 17 { print $5, $6, $1 - $2, $0 }' "$out/bkl-long.log" |
    sort -k1,1n -k2,2n -k3,3n |
    awk '{ if ($1 != c || $2 != p || $3 - t > 2000) { if (r != "") print r; a = -1 }
            c = $1; p = $2; t = $3
            if ($5 + 0 > a) { a = $5 + 0; r = $0; sub(/^[^ ]+ [^ ]+ [^ ]+ /, "", r) } }
        END { if (r != "") print r }' | sort -n > "$out/.holds"
while read -r t a st gp cpu pid comm vec sc p1 p2 p3 p4 p5 p6 p7 p8; do
    take=$(awk -v t="$t" -v a="$a" 'BEGIN { printf "%.3f", (t - a) / 1e6 }')
    where="clock $take s"
    if [ -n "$host" ]; then
        h=$(awk -v t="$t" -v a="$a" -v h="$host" -v c="$clock" 'BEGIN { printf "%.3f", h + (t - a - c) / 1e6 }')
        where=$(awk -v h="$h" '{ if (h >= $3 && h <= $4) { printf "case %s +%.1f s", $2, h - $3; f = 1 } }
            END { if (!f) printf "outside the cases" }' "$out/.windows")
        where="$where, host $h"
    fi
    stack=$(addr2line -f -s -e "$debug" "$p1" "$p2" "$p3" "$p4" "$p5" "$p6" "$p7" "$p8" |
        paste - - | awk '{ printf "%s%s (%s)", (NR > 1 ? " < " : ""), $1, $2 }')
    printf 'hold: %s: %.1f ms, steal %s us, longest without a tick %s us, cpu %s, %s %s, vector %s syscall %s: %s\n' \
        "$where" "$(awk -v a="$a" 'BEGIN { print a / 1000 }')" "$st" "$gp" "$cpu" "$pid" "$comm" "$vec" "$sc" "$stack"
done < "$out/.holds"
echo "hold: $(wc -l < "$out/.holds") holds of 16 ms or more"
rm -f "$out/.windows" "$out/.holds"
