#!/usr/bin/env python3
"""persec.py OUT: the means a second of each kernel's counts in a run of
pair.py, OLD beside NEW, over the seconds in which the logins were made, and
the figures of the logins by kernel, place and boot.

Of STATLOG's lines the first 12 seconds and the last 3 of a round are left
out. bkl_wait_us is the time all processors waited for the big lock.

A difference is judged by two tests that ask how often chance alone would give
one as large: the rank-sum test of all the times, and Fisher's exact test of
the logins longer than each bound. The bounds are 1, 2 and 3 s and the 95th
percentile of all the logins, which has enough of them to tell."""

import glob, re, sys
from math import comb, erfc, sqrt

NAMES = ("ready cpu.user cpu.system cpu.idle cpu.iowait cpu.steal ctxt processes tlb_shootdowns "
         "tlb_shootdown_ipis tlb_shootdown_deferred scheduler_picks bkl_wait_us bkl_contended pgfault pgmajfault "
         "pswpin pswpout zswpin zswpout pgscan_kswapd pgsteal_kswapd pgscan_direct pgsteal_direct").split()
out = sys.argv[1]


def seconds(name):
    for path in sorted(glob.glob(f"{out}/{name}.*.stat")):
        with open(path) as f:
            lines = [l.split() for l in f if l.startswith("up ")]
        for l in lines[12:-3]:
            row = dict(zip(l[::2], map(float, l[1::2])))
            yield row


rows = {k: list(seconds(k)) for k in ("old", "new")}
print(f"{'a second':24} {'old':>12} {'new':>12}   seconds: {len(rows['old'])}, {len(rows['new'])}")
for n in NAMES:
    a, b = (sum(r.get(n, 0) for r in rows[k]) / max(1, len(rows[k])) for k in ("old", "new"))
    if a or b:
        print(f"{n:24} {a:12.1f} {b:12.1f}")

with open(f"{out}/logins") as f:
    logins = [l.split() for l in f]


def figures(t):
    t = sorted(t)
    at = lambda q: t[max(0, -(-len(t) * q // 100) - 1)]
    middle = at(50)
    return (f"{len(t):5} logins, median {middle:.3f}, 90% {at(90):.3f}, 99% {at(99):.3f}, longest {t[-1]:.3f}; "
            f"over 1.6 and 2.5 medians: {sum(x > 1.6 * middle for x in t)}, {sum(x > 2.5 * middle for x in t)}")


for k in "old", "new":
    print(k, figures([float(l[4]) for l in logins if l[0] == k]))


def fisher(a, n, b, m):
    """The two-sided chance of A of N beside B of M."""
    p = [comb(n, x) * comb(m, a + b - x) / comb(n + m, a + b) for x in range(max(0, a + b - m), min(n, a + b) + 1)]
    return sum(q for q in p if q <= p[a - max(0, a + b - m)] * (1 + 1e-9))


def ranksum(a, b):
    """The two-sided chance that times drawn alike lie as far apart, and the
    share of pairs in which B's is the longer."""
    u = sum((y > x) + (y == x) / 2 for x in a for y in b)
    n, m = len(a), len(b)
    return erfc(abs(u - n * m / 2) / sqrt(n * m * (n + m + 1) / 12) / sqrt(2)), u / (n * m)


t = {k: [float(l[4]) for l in logins if l[0] == k] for k in ("old", "new")}
chance, share = ranksum(t["old"], t["new"])
print(f"rank-sum: chance {chance:.2f}; new is the longer in {100 * share:.0f}% of the pairs")
for bound in sorted((t["old"] + t["new"]))[int(len(t["old"] + t["new"]) * 0.95)], 1, 2, 3:
    a, b = (sum(x > bound for x in t[k]) for k in ("old", "new"))
    print(f"over {bound:.2f} s: old {a}, new {b}, chance {fisher(a, len(t['old']), b, len(t['new'])):.2f}")
for k in "old", "new":
    for p in "0", "1":
        t = [float(l[4]) for l in logins if l[0] == k and l[2] == p]
        if t:
            print(k, "place", p, figures(t))
with open(f"{out}/rounds") as f:
    done = [re.sub(r"idebusy: ", "", l.strip()) for l in f]
print("\n".join(sorted(done)))
