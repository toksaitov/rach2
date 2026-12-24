#!/usr/bin/env python3
"""own.py: say why the programs' own code takes the time it takes, from the
starts that start.py -c counted.

Usage: own.py DIRECTORY...

For each program, a column for each DIRECTORY of records, the middle of its
starts of `run.sh own`. `own` is the reference cycles in user mode in seconds of
a processor of 1.9 GHz, so that it does not depend on the kernel's ticks. A tick
is charged whole to what it interrupts, so the ticks give a program also the
time of the interrupts that come between them. The walks are the cycles in which
a walk of the page tables went on, in hundredths of the cycles of their mode.
`alone` is the part of the own time in which the core's other thread was halted.
The last rows are the kernel's counts of switches between threads and of the
interrupts that had a processor drop translations.
"""

import glob
import json
import sys

from table import PROGRAMS

HZ = 1.9e9
ROWS = (
    ("drawn, s", lambda r, c: r["drawn"]),
    ("own, s", lambda r, c: c["reference.own"] / HZ),
    ("own by the ticks, s", lambda r, c: r["counts"]["cpu"][0] + r["counts"]["cpu"][1]),
    ("instructions, 1e9", lambda r, c: c["instructions.own"] / 1e9),
    ("cycles an instruction", lambda r, c: c["cycles.own"] / c["instructions.own"]),
    ("alone, %", lambda r, c: 100 * c["alone.own"] * 19 / c["reference.own"]),
    ("walks for loads, %", lambda r, c: 100 * c["load-walk.own"] / c["cycles.own"]),
    ("walks for stores, %", lambda r, c: 100 * c["store-walk.own"] / c["cycles.own"]),
    ("walks for code, %", lambda r, c: 100 * c["code-walk.own"] / c["cycles.own"]),
    ("L2 misses, 1e6", lambda r, c: c["l2-miss.own"] / 1e6),
    ("memory reads, 1e6", lambda r, c: c["llc-miss.own"] / 1e6),
    ("code misses, 1e6", lambda r, c: c["code-miss.own"] / 1e6),
    ("kernel, s", lambda r, c: c["cycles.kernel"] / HZ),
    ("kernel by the ticks, s", lambda r, c: r["counts"]["cpu"][2] + sum(r["counts"]["cpu"][5:7])),
    ("its walks for loads, %", lambda r, c: 100 * c["load-walk.kernel"] / c["cycles.kernel"]),
    ("its walks for stores, %", lambda r, c: 100 * c["store-walk.kernel"] / c["cycles.kernel"]),
    ("its walks for code, %", lambda r, c: 100 * c["code-walk.kernel"] / c["cycles.kernel"]),
    ("its cycles an instruction", lambda r, c: c["cycles.kernel"] / c["instructions.kernel"]),
    ("its L2 misses, 1e6", lambda r, c: c["l2-miss.kernel"] / 1e6),
    ("its memory reads, 1e6", lambda r, c: c["llc-miss.kernel"] / 1e6),
    ("flushes, 1000", lambda r, c: c["flushes.kernel"] / 1e3),
    ("switches, 1000", lambda r, c: r["counts"]["switches"]["ctxt"] / 1e3),
    ("flush interrupts, 1000",
     lambda r, c: r["counts"]["switches"].get("TLB", r["counts"]["switches"].get("tlb_shootdown_ipis", 0)) / 1e3),
)


def main():
    """Print a table for each program."""
    if len(sys.argv) < 2:
        sys.exit("usage: own.py DIRECTORY...")
    for program in PROGRAMS:
        sides = []
        for top in sys.argv[1:]:
            starts = []
            for path in sorted(glob.glob("%s/%s-own*.json" % (top, program))):
                with open(path, encoding="ascii") as f:
                    starts.append(json.load(f))
            sides.append([r for r in starts if r["drawn"] and r.get("cycles")])
        if not any(sides):
            continue
        print("%-26s" % program + "".join("%16s" % top.rstrip("/").split("/")[-1][:15] for top in sys.argv[1:]))
        for name, figure in ROWS:
            cells = []
            for side in sides:
                values = sorted(figure(r, r["cycles"]) for r in side)
                cells.append("%16.2f" % values[(len(values) - 1) // 2] if values else "%16s" % "-")
            print("%-26s" % name + "".join(cells))
        print()


if __name__ == "__main__":
    main()
