"""table.py DIR: draw-wait.md's table from the logs states.sh left in DIR:
for each state and kernel the boots, what was refused and killed, and for each
kind of draw those over 20 ms, their count, and the longest of the median and
of the worst boot in ms."""
import collections
import glob
import os
import re
import sys

KINDS = ("draw, no shadow", "draw")
sets = collections.defaultdict(list)
for path in glob.glob(os.path.join(sys.argv[1], "*-*-*.log")):
    with open(path, errors="replace") as f:
        sets[os.path.basename(path).rsplit("-", 1)[0]].append(f.read().replace("\r", ""))
for name, logs in sorted(sets.items()):
    refused = sum(int(n) for t in logs for n in re.findall(r"^drawer: .*?: \d+ calls, (\d+) ref", t, re.M))
    refused += sum(int(n) for t in logs for n in re.findall(r"^gemforce: .*?(\d+) ENOMEM", t, re.M))
    killed = sum(int(n) for t in logs for n in re.findall(r"^oom_kill (\d+)", t, re.M))
    cells = []
    for kind in KINDS:
        row = re.compile(r"^drawer: " + kind + r": (\d+) calls.*?ms: (\d+)/.*longest ([\d.]+) ms", re.M)
        found = [m for m in (row.search(t) for t in logs) if m]
        longest = sorted(float(m[3]) for m in found) or [0.0]
        cells.append("%d of %d, %.0f, %.0f" % (sum(int(m[2]) for m in found), sum(int(m[1]) for m in found),
                                               longest[(len(longest) - 1) // 2], longest[-1]))
    print("%s: %d boots, %d refused, %d killed | %s" % (name, len(logs), refused, killed, " | ".join(cells)))
