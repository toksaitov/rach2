#!/usr/bin/env python3
"""Give the median of each stage and call over the rounds of several runs.

Usage: medians.py OUT... : one line per case and stage, or kind of call, with
the rounds, the median wall and system time in ms, the least and the most wall
time, and the writes and flushes; for a kind of call, the median time of one in
microseconds.
"""
import re
import statistics
import sys

stages, calls = {}, {}
for name in sys.argv[1:]:
    for line in open(name, errors="replace"):
        m = re.match(r"stage (\w) \d+ (\w+) wall (\d+) system (\d+) writes (\d+) flushes (\d+)", line)
        if m:
            stages.setdefault((m[1], m[2]), []).append([int(x) for x in m.groups()[2:]])
        m = re.match(r"calls (\w) \d+ (\w+) (\w+) n (\d+) us (\d+)", line)
        if m:
            calls.setdefault((m[1], m[2], m[3]), []).append(int(m[5]) / int(m[4]))
for key, rows in stages.items():
    wall, system, writes, flushes = zip(*rows)
    print(f"{' '.join(key):10} {len(rows):3} rounds  wall {statistics.median(wall) / 1e3:7.0f} ms "
          f"({min(wall) / 1e3:.0f} to {max(wall) / 1e3:.0f})  system {statistics.median(system) / 1e3:6.0f} ms  "
          f"writes {statistics.median(writes):.0f}  flushes {statistics.median(flushes):.0f}")
    for call, each in calls.items():
        if call[:2] == key and call[2] != "list":
            print(f"    {call[2]:8} {statistics.median(each):10.1f} us each")
