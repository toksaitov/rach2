#!/bin/sh
# memlocksum.sh LOG: from standins.sh's samples of mem_lock, a line
# `U UPTIME EPOCH` and then the file, each change of a row's longest hold or
# of its count of holds that ran 16 ms or more, with the uptime at which it
# was first seen (case5-qemu.md).
awk '$1 == "U" { u = $2; next }
    $1 == "work" { for (i = 1; i <= NF; i++) c[$i] = i; next }
    $1 == "reclaim" || $1 == "swap" || $1 == "high" {
        k = $1
        v = $c["max_us"] " " $c["over"]
        if (v != last[k]) {
            printf "%9s %-7s holds %s max_us %s at %s (longest %s, span %s) irq_us %s run_us %s held %s at %s from %s spin %s over %s\n",
                u, k, $c["holds"], $c["max_us"], $c["last_site"], $c["longest_site"], $c["span_us"],
                $c["irq_us"], $c["run_us"], $c["run_held_us"], $c["run_site"], $c["run_from"], $c["run_spin_us"], $c["over"]
            last[k] = v
        }
    }' "$1"
