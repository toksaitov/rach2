# condense.awk: print a guest console of the stall suite without its CRs,
# each run of four or more of the kernel's "memory: reclaim: N frames" and
# "block: request pool: waiting for a slot" lines kept as its first and last
# line with their counts between them, as dev-log/92-apps/stall-load.md says.
#
#   awk -f condense.awk guest.1.console
function out(   i) {
    if (n >= 4) {
        print buf[1]
        if (n > waits)
            printf "[stall-load.md: %d more lines here; the run of %d held %d reclaims, which freed %d frames and wrote back %d with %d to %d free before, and %d waits for a request slot]\n", n - 2, n, n - waits, frames, written, lo, hi, waits
        else
            printf "[stall-load.md: %d more lines here; the run of %d held %d waits for a request slot]\n", n - 2, n, waits
        print buf[n]
    } else {
        for (i = 1; i <= n; i++) print buf[i]
    }
    n = 0; frames = 0; written = 0; waits = 0
}
{ sub(/\r$/, "") }
/memory: reclaim: [0-9]+ frames from the caches/ {
    match($0, /reclaim: [0-9]+ frames/); f = substr($0, RSTART + 9, RLENGTH - 16) + 0
    match($0, /[0-9]+ free before/); v = substr($0, RSTART, RLENGTH - 12) + 0
    if (n == waits) { lo = v; hi = v }
    if (v < lo) lo = v
    if (v > hi) hi = v
    match($0, /[0-9]+ written back/); written += substr($0, RSTART, RLENGTH - 13) + 0
    buf[++n] = $0; frames += f
    next
}
/block: request pool: waiting for a slot/ {
    buf[++n] = $0; waits++
    next
}
{ out(); print }
END { out() }
