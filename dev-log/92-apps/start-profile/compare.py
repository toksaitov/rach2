#!/usr/bin/env python3
"""compare.py: compare the starts of two kernels, from start.py's records.

Usage: compare.py [-m MODE]... BEFORE[,BEFORE...] AFTER[,AFTER...]

Each side is one directory of records or several, whose starts count together.
For each program and each MODE, `cold` and `warm` without one, a cell gives the
middle value of all starts of the first side and of the second, each row by
itself. A MODE written ONE=OTHER takes ONE's starts for the first side and
OTHER's for the second, such as `without-free=ahead-free` with one directory
given twice. `drawn, least to most` shows how far they scatter. The rows are those
of table.py, the kernel's causes in the order of their sum, and the longest
hold of the big lock is the longest of all starts of a side.
"""

import glob
import json
import sys

import table


def middle(values):
    """The middle one of some numbers, or the mean of the middle two."""
    v = sorted(values)
    return (v[(len(v) - 1) // 2] + v[len(v) // 2]) / 2


def starts(tops, program, mode):
    """The drawn starts of a program and a mode in some directories."""
    rows = []
    for top in tops.split(","):
        for path in sorted(glob.glob("%s/%s-%s*.json" % (top, program, mode))):
            with open(path, encoding="ascii") as f:
                rows.append(json.load(f))
    return [r for r in rows if r["drawn"]]


def rows_of(r):
    """One start's figures by row."""
    top, kernel, lock, work, save = table.split(r)
    out = {"window": top["window"], "drawn": top["drawn"], "processors: user": top["user"],
           "processors: kernel": top["kernel"]}
    out.update(("kernel: " + k, v) for k, v in kernel.items())
    out.update(("wait: " + k, top[k]) for k in ("big lock, all threads", "disk, some of it waited", "disk, nothing of it ran",
                                                "locks and others' reads, all threads"))
    out.update(("big lock: " + k, v) for k, v in lock.items())
    out.update((k, save[k]) for k in save if k.endswith(": s"))
    out["count: page faults"] = work.get("page faults", 0)
    out["count: names"] = work.get("names: open, stat, access, close", 0)
    out["count: MiB read"] = top["MiB read"]
    out["holds of 16 ms or more"] = (r["long"] or {}).get("holds", 0)
    out["longest hold, ms"] = (r["long"] or {}).get("ms", 0)
    return out


def main(args):
    """Print the comparison that `args` name."""
    modes = [args[i + 1] for i, a in enumerate(args[:-1]) if a == "-m"] or ["cold", "warm"]
    sides = [a for i, a in enumerate(args) if a != "-m" and (i == 0 or args[i - 1] != "-m")]
    head, cells, total = [], [], {}
    for program in table.PROGRAMS:
        for mode in modes:
            both = [[rows_of(r) for r in starts(side, program, m)] for side, m in zip(sides, (mode.split("=") * 2)[:2])]
            if not all(both):
                continue
            head.append("%s, %s, %s" % (program, mode, " and ".join(str(len(b)) for b in both)))
            column = {}
            for name in {k for b in both for r in b for k in r}:
                pick = max if name == "longest hold, ms" else middle
                column[name] = [pick([r.get(name, 0) for r in b]) for b in both]
                table.add(total, name, sum(column[name]))
            column["drawn, least to most"] = ["%.2f-%.2f" % (min(r["drawn"] for r in b), max(r["drawn"] for r in b)) for b in both]
            cells.append(column)
    first = ["window", "drawn", "drawn, least to most", "processors: user", "processors: kernel"]
    groups = ["kernel: ", "wait: ", "big lock: "]
    names = first + [n for g in groups for n in sorted((x for x in total if x.startswith(g)), key=lambda x: -total[x])]
    names += sorted(n for n in total if n not in names)
    print("| Before / after | %s |\n|---|%s" % (" | ".join(head), "---:|" * len(head)))
    for name in names:
        whole = name.startswith("count") or name.startswith("hold") or name.startswith("longest")
        form = (lambda v: v) if name == first[2] else (lambda v, w=whole: ("%.0f" if w else "%.2f") % v)
        print("| %s | %s |" % (name, " | ".join(" / ".join(form(v) for v in c.get(name, [0, 0])) for c in cells)))
    return 0


if __name__ == "__main__":
    sys.dont_write_bytecode = True
    sys.exit(main(sys.argv[1:]))
