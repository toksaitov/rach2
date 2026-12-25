#!/usr/bin/env python3
"""table.py: the middle and the range of each start that starts.sh timed.

Usage: table.py FILE...

A row for each start: its seconds, for each name, as middle (least to most),
then the disk's reads and the milliseconds they took, its writes and what was
written, by their middles.
The boot has a row before it for its seconds from the kernel's start.
"""

import statistics
import sys


def main(paths):
    """Print the table of the files' lines."""
    rows, names, whats = {}, [], []
    for path in paths:
        with open(path, encoding="utf-8") as f:
            for w in (line.split() for line in f):
                if len(w) < 9 or not w[1].endswith(":"):
                    continue
                rows.setdefault((w[1][:-1], w[0]), []).append([float(x) for x in w[2:]])
                names += [w[0]] if w[0] not in names else []
                whats += [w[1][:-1]] if w[1][:-1] not in whats else []
    print("| | " + " | ".join(names) + " |\n|---|" + "---:|" * len(names))
    for what in whats:
        cells, wholes = [], []
        for name in names:
            got = rows.get((what, name), [])
            if not got:
                cells.append("")
                wholes.append("")
                continue
            took, whole = [x[1] for x in got], [x[0] for x in got]
            reads, _, late, writes, sectors = (statistics.median(x[n] for x in got) for n in range(2, 7))
            wholes.append("%.2f (%.2f to %.2f)" % (statistics.median(whole), min(whole), max(whole)))
            cells.append("%.2f (%.2f to %.2f); %d reads in %d ms, %d writes, %.1f MiB" % (
                statistics.median(took), min(took), max(took), reads, late, writes, sectors / 2048))
        if what == "boot":
            print("| boot, from the kernel's start | %s |" % " | ".join(wholes))
        print("| %s | %s |" % (what, " | ".join(cells)))


if __name__ == "__main__":
    main(sys.argv[1:])
