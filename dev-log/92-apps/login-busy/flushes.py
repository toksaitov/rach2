#!/usr/bin/env python3
"""flushes.py OUT OLD.debug NEW.debug: the flushes of the TLB on other
processors in a run of pair.py on kernels built with flushrows.patch, by the
call that asked for them, OLD beside NEW: how many a second, how many of them
dropped a whole space, and the time their senders waited, for each other
(`ipi_lock`) and for the answers. Then the big lock's holds by entry, and
kswapd's processor time. A row's cause is the first function of its callers
that CAUSES names."""

import collections, glob, re, subprocess, sys

CAUSES = [("cow_fault", "a copied page"), ("paging_fork_copy", "fork"), ("paging_move_range", "mremap"),
          ("paging_protect_range", "mprotect"), ("install_entry", "a fault's fill"), ("huge_install", "a fault's fill"),
          ("unmap_user_range_as", "munmap, madvise"), ("lru_shrink", "reclaim"), ("batch_end", "reclaim"),
          ("batch_flush", "a batch"), ("paging_collapse", "a collapse")]
out, debug = sys.argv[1], {"old": sys.argv[2], "new": sys.argv[3]}


def names(kernel, pcs):
    """The functions, inlined ones too, that hold each of PCS."""
    pcs = sorted(pcs)
    text = subprocess.run(["addr2line", "-a", "-f", "-i", "-e", kernel] + [hex(int(p, 16) - 1) for p in pcs],
                          capture_output=True, text=True, check=True).stdout
    found = []
    for part in re.split(r"^0x[0-9a-f]+\n", text, flags=re.M)[1:]:
        found.append(part.splitlines()[::2])
    return dict(zip(pcs, found))


def read(name):
    """The growth of each row over the rounds of the guest NAME."""
    flush, hold, kswapd, seconds = collections.Counter(), collections.Counter(), 0, 0
    most = collections.Counter()
    for path in glob.glob(f"{out}/{name}.*.stat"):
        parts = open(path).read().split("\nrows\n")
        if len(parts) != 3:
            continue
        seconds += parts[0].count("up ")
        for sign, part in (-1, parts[1]), (1, parts[2]):
            for l in part.splitlines():
                w = l.split()
                if w[0] == "tlb_row":
                    key = tuple(p for p in w[7:] if int(p, 16))
                    for i in range(5):
                        flush[key, i] += sign * int(w[1 + i])
                    if sign > 0:
                        most[key] = max(most[key], int(w[6]))
                elif w[0] == "bkl_hold_entry":
                    hold[w[1] + " " + w[2], 0] += sign * int(w[3])
                    hold[w[1] + " " + w[2], 1] += sign * int(w[4])
                elif w[0] == "(kswapd0)":
                    kswapd += sign * (int(w[1]) + int(w[2]))
    return flush, hold, kswapd, seconds, most


table = {}
for name in debug:
    flush, hold, kswapd, seconds, most = read(name)
    if not seconds:
        sys.exit(f"flushes: no rows for {name}")
    where = names(debug[name], {p for k, _ in flush for p in k})
    causes = collections.defaultdict(lambda: [0] * 6)
    for key in {k for k, _ in flush}:
        chain = [f for p in key for f in where[p]]
        cause = next((c for f in chain for n, c in CAUSES if f == n and c != "a batch"), " < ".join(chain[:5]))
        for i in range(5):
            causes[cause][i] += flush[key, i] / seconds
        causes[cause][5] = max(causes[cause][5], most[key])
    table[name] = causes, hold, kswapd, seconds
print("| Asked by | Flushes a second | Of a whole space | Waited for a sender, us a second | "
      "Waited for the answers, us a second | Longest since boot, us |\n|---|---|---|---|---|---|")
for cause in sorted({c for n in table for c in table[n][0]}, key=lambda c: -table["new"][0][c][0]):
    a, b = (table[n][0][cause] for n in ("old", "new"))
    print(f"| {cause} | " + " | ".join(f"{a[i]:.1f}, {b[i]:.1f}" for i in (0, 2, 3, 4)) + f" | {a[5]}, {b[5]} |")
total = [[sum(v[i] for v in table[n][0].values()) for i in range(5)] for n in ("old", "new")]
print("| all | " + " | ".join(f"{total[0][i]:.1f}, {total[1][i]:.1f}" for i in (0, 2, 3, 4)) + " | |")
print("\nThe big lock held, us a second, by entry (holds a second), and kswapd, hundredths of a second a second")
for key in sorted({k for n in table for k, _ in table[n][1]}, key=lambda k: -table["new"][1][k, 1])[:12]:
    print(f"{key:14}" + "".join(f"{table[n][1][key, 1] / table[n][3]:12.0f} ({table[n][1][key, 0] / table[n][3]:.0f})"
                                 for n in ("old", "new")))
print("kswapd0       " + "".join(f"{table[n][2] / table[n][3]:12.2f}" for n in ("old", "new")))
