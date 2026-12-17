#!/usr/bin/env python3
# table.py OUT...: per round and per phase counts from count.py's logs.
import re, sys

def load(path):
    rows, syncs = [], None
    for line in open(path, errors="replace"):
        if line.startswith("STATS "):
            tag = line[6:line.index(" t=")]
            kv = dict(re.findall(r"(\w+)=(\d+)", line[line.index(" t="):]))
            rows.append((tag, {k: int(v) for k, v in kv.items()}))
        m = re.match(r"PUNCH TOTAL .* syncs (\d+)", line)
        if m:
            syncs = int(m.group(1))
    return rows, syncs

for path in sys.argv[1:]:
    rows, syncs = load(path)
    print("== %s  syncs %s (phase 1's sync loop: %s)" % (path, syncs, syncs - 598 if syncs else "?"))
    prev = rows[0][1]
    for tag, s in rows[1:]:
        d = {k: s[k] - prev[k] for k in ("wr_ops", "wr_bytes", "flush_ops", "t")}
        print("%-40s writes %7d  MiB %7.1f  flushes %7d" % (tag[:40], d["wr_ops"], d["wr_bytes"] / 1048576.0, d["flush_ops"]))
        prev = s
    def at(name):
        for tag, s in rows:
            if name in tag:
                return s
    p0, p1 = at("writeback phase done"), at("dirsync phase done")
    if p0 and p1:
        w, b, f = p1["wr_ops"] - p0["wr_ops"], p1["wr_bytes"] - p0["wr_bytes"], p1["flush_ops"] - p0["flush_ops"]
        print("phase 0: writes %d MiB %.1f flushes %d" % (p0["wr_ops"], p0["wr_bytes"] / 1048576.0, p0["flush_ops"]))
        print("phase 1: writes %d MiB %.1f flushes %d" % (w, b / 1048576.0, f))
        if syncs:
            n = syncs - 598
            print("phase 1 per sync call: writes %.1f KiB %.1f flushes %.2f" % (w / n, b / 1024.0 / n, f / n))
