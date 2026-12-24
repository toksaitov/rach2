#!/usr/bin/env python3
"""window.py: how much of a start's waiting for the disk its drawn window waits for.

Usage: window.py OUT PROGRAM...

OUT is what starts.sh wrote, one or more sets of it separated by commas. For
each PROGRAM on each kernel and at each cost of a flush, the medians of the
starts: the seconds to the drawn window, and, for the calls that the start's
processes began before it, the calls that name or save files, their time in
all threads, their flushes, and the same time and flushes of the main threads
alone. A window that waits for N flushes one after another comes N times the
flush's cost later at that cost than at 0. A Linux record has no flushes by
call; there the flushes are the disk's.
"""
import glob
import json
import re
import statistics
import subprocess
import sys

import calls

LINUX = calls.__file__.replace("calls.py", "linux.py")


def rach2(path, r):
    """Calls, time and flushes of a Rach2 record, of all threads and of the main ones."""
    end = r["uptime"] + r["drawn"]
    found = [c for c in calls.rows(path)[0] if c["pid"] >= r["first"] and r["uptime"] <= c["start"] / 1e9 <= end]
    main = [c for c in found if c["pid"] == c["tid"]]
    return (len(found), sum(c["wall"] for c in found) / 1e6, sum(c["n"][3] for c in found),
            sum(c["wall"] for c in main) / 1e6, sum(c["n"][3] for c in main))


def linux(path, r):
    """The same of a Linux trace, with the disk's flushes and nothing by thread."""
    out = subprocess.run([sys.executable, LINUX, path, "-u", str(r["first"]), "-f", str(r["uptime"]), "-t",
                          str(r["uptime"] + r["drawn"])], capture_output=True, text=True, check=True).stdout
    kinds = re.findall(r"^(\S+)\s+(\d+)\s+\d+\s+([\d.]+)\s+[\d.]+$", out, re.M)
    disk = re.search(r"the disk: (\d+) flushes", out)
    return sum(int(k[1]) for k in kinds), sum(float(k[2]) for k in kinds), int(disk[1]), 0.0, 0


def main():
    """Print a line for each program, kernel and cost."""
    print("%-10s %-6s %6s %6s %8s %6s %8s %8s %8s %8s" % (
        "", "", "flush", "starts", "drawn s", "calls", "ms", "flushes", "main ms", "main fl"))
    for program in sys.argv[2:]:
        for system, name, read in (("m", "Rach2", rach2), ("l", "Linux", linux)):
            costs = {}
            for out in sys.argv[1].split(","):
                for path in glob.glob("%s/%s/out/%s-warm-*.json" % (out, system, program)):
                    with open(path, encoding="ascii") as f:
                        r = json.load(f)
                    if r.get("drawn"):
                        cost = int(path.split("-")[-2])
                        costs.setdefault(cost, []).append((r["drawn"],) + read(path[:-5] + ".calls", r))
            for cost, rows in sorted(costs.items()):
                mid = [statistics.median(x) for x in zip(*rows)]
                print("%-10s %-6s %4.0fms %6d %8.2f %6.0f %8.0f %8.0f %8.0f %8.0f" % ((program, name, cost / 1e3, len(rows)) + tuple(mid)))


if __name__ == "__main__":
    main()
