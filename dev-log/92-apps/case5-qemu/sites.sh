#!/bin/sh
# sites.sh LOG DEBUG: the holds of the big lock of 16 ms or more in LOG, a
# drain of bkl/long every second such as trial.sh run keeps, by site
# (case5-qemu.md). DEBUG is the kernel.debug of the kernel that wrote LOG.
#
# A hold is counted once, by its processor and its start, at its latest
# sample. Its site is the first function of the sampled stack that is not a
# helper, and its work the kind the stack is in: reclaim, exit, exec, fork,
# fault, writeback (the thread) or other. Each line is the work, the site, the
# holds, the longest in us and its thread, and the same for the holds whose
# longest stretch without a tick was 8 ms or less, which ticked on time.
[ $# -eq 2 ] || {
    echo "usage: sites.sh LOG DEBUG" >&2
    exit 2
}
log=$1 dbg=$2
tmp=''
trap '[ -z "$tmp" ] || rm -rf "$tmp"' EXIT
tmp=$(mktemp -d "${TMPDIR:-/tmp}/rach2-sites.XXXXXX") || exit 1
awk '/^clock_us / { s = 1; next } /^(ticks|count) / { s = 0; next }
    s && $1 ~ /^[0-9]+$/ && NF >= 17 {
        k = $5 " " int(($1 - $2) / 1000)
        if (!(k in age) || $2 > age[k]) {
            age[k] = $2; gap[k] = $4; who[k] = $7
            p = ""; for (i = NF - 7; i <= NF; i++) p = p " " $i; pcs[k] = p
        }
    } END { for (k in age) print age[k], gap[k], who[k], pcs[k] }' "$log" > "$tmp/holds"
awk '{ for (i = 4; i <= NF; i++) if ($i != "0x0") print $i }' "$tmp/holds" | sort -u > "$tmp/pcs"
addr2line -f -s -e "$dbg" $(cat "$tmp/pcs") | awk 'NR % 2 == 1' | paste "$tmp/pcs" - > "$tmp/syms"
awk 'NR == FNR { f[$1] = $2; next }
    {
        site = ""; work = "other"; st = ""
        for (i = 4; i <= NF; i++) {
            fn = ($i in f) ? f[$i] : "-"
            st = st " " fn
            if (site == "" && fn !~ /^(kirq_restore|kirq_save|arch_|k_strlen|down_read_trylock|chain_lock|spin_|-$|bkl_)/) site = fn
        }
        if (st ~ / (direct_reclaim|kswapd_main|reclaim_to|reclaim_batch_round|lru_shrink|sources_round|batch_flush|shrink_)/) work = "reclaim"
        else if (st ~ / (proc_exit_cleanup|exit_current|mm_drop)/) work = "exit"
        else if (st ~ / sys_execve/) work = "exec"
        else if (st ~ / (fork_mm|clone_with|sys_clone)/) work = "fork"
        else if ($3 == "writeback") work = "writeback"
        else if (st ~ / (user_fault|page_fault|fault_)/) work = "fault"
        if (site == "") site = "-"
        key = work " " site
        n[key]++; if ($1 > m[key]) { m[key] = $1; w[key] = $3 }
        if ($2 <= 8000) { on[key]++; if ($1 > om[key]) { om[key] = $1; ow[key] = $3 } }
    }
    END {
        for (k in n) printf "%s %d %d %s %d %d %s\n", k, n[k], m[k], w[k], on[k], om[k], ow[k] ? ow[k] : "-"
    }' "$tmp/syms" "$tmp/holds" | sort -k4 -n -r
