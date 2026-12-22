#!/usr/bin/env python3
"""sums.py: the figures of each pass that lenovo.sh made.

Usage: sums.py OUT

OUT is a directory that step.sh fetched. For each pass it prints the errors
that PipeWire counted for the card's sink and for the player, the player's
underruns, the sink's changes, and by how much the player's sound is short of
the first pass's, in which no key was pressed; then how late the real-time
threads woke while the keys were pressed, and what the calls of clone held of
the big lock in that time.
"""
import re
import sys

out = sys.argv[1]
name, ready, rows = None, 0.0, {}
for line in open(out + "/session.log", errors="replace"):
    if m := re.match(r"pass (\w+) at", line):
        name = m[1]
        rows[name] = {}
    elif m := re.match(r"tone: ([\d.]+) ready", line):
        ready = float(m[1])
    elif m := re.match(r"tone: ([\d.]+) end: (\d+) underruns, \d+ overruns, (\d+) frames", line):
        rows[name]["under"] = int(m[2])
        rows[name]["short"] = (float(m[1]) - ready) * 1e3 - int(m[3]) / 48
    elif m := re.match(r"errors (\S+) (\d+)", line):
        rows[name][m[1]] = int(m[2])
    elif m := re.match(r"changes (\d+)", line):
        rows[name]["changes"] = int(m[1])
    elif line.startswith("labwc "):
        print(line.strip())
for name, r in rows.items():
    if "short" not in r:
        continue
    print("%-8s sink %3d, player %3d, underruns %2d, changes %2d, short %.0f ms"
          % (name, r.get("rach2-output", -1), r.get("tone", -1), r["under"], r["changes"],
             r["short"] - rows["base"]["short"]))
for line in open(out + "/lat"):
    if line.startswith("cpu"):
        print(line.strip())
held = []
for part in "01":
    for line in open(out + "/calls." + part):
        f = line.split()
        if f[:2] == ["syscall", "56"]:
            held.append((int(f[2]), int(f[5])))
if len(held) == 2:
    print("clone: %d calls held the lock %.0f ms"
          % (held[1][0] - held[0][0], (held[1][1] - held[0][1]) / 1e3))
