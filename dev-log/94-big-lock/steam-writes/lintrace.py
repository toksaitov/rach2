#!/usr/bin/env python3
"""lintrace.py TRACE JSON: what one start wrote and waited for on Linux, from
start.sh's record there: the requests, the syncs by program and the passes of
the write-back threads, from the start to the drawn window."""
import collections, json, re, sys

trace, record = sys.argv[1:]
start = json.load(open(record))
t0, t1 = start["uptime"], start["uptime"] + start["drawn"]
LINE = re.compile(r"\s*(.+)-(\d+)\s+\[\d+\] \S+\s+([\d.]+): (\w+): (.*)")
writes = collections.defaultdict(lambda: [0, 0])
reads, flushes, unlinks, passes, syncs, enter = [0, 0], 0, 0, 0, [], {}
written = collections.Counter()
for text in open(trace, errors="replace"):
    m = LINE.match(text)
    if not m:
        continue
    comm, tid, t, event, rest = m[1], m[2], float(m[3]), m[4], m[5]
    if not t0 <= t <= t1:
        continue
    if event == "block_rq_issue":
        kind = rest.split()[1]
        count = int(re.search(r"\+ (\d+)", rest)[1])
        if kind.startswith("F") and count == 0:
            flushes += 1
        elif "W" in kind:
            writes[comm, kind][0] += 1
            writes[comm, kind][1] += count
            flushes += kind.startswith("F")
        elif "R" in kind:
            reads[0] += 1
            reads[1] += count
    elif event == "ext4_sync_file_enter":
        enter[tid] = (t, rest, comm)
    elif event == "ext4_sync_file_exit" and tid in enter:
        s, what, who = enter.pop(tid)
        syncs.append((s - t0, (t - s) * 1e3, who, what))
    elif event == "ext4_unlink_enter":
        unlinks += 1
    elif event == "writeback_start":
        passes += 1
    elif event == "writeback_written":
        written[rest.split(":")[0]] += 1
print("drawn after %.3f s; reads %d, %d sectors; flushes %d; unlinks %d; passes of the write-back threads %d"
      % (start["drawn"], *reads, flushes, unlinks, passes))
print("writes %d, %d sectors" % (sum(w[0] for w in writes.values()), sum(w[1] for w in writes.values())))
for (comm, kind), (n, sectors) in sorted(writes.items(), key=lambda x: -x[1][1]):
    print("  %-18s %-6s %5d %6d" % (comm, kind, n, sectors))
by = collections.defaultdict(list)
for s, ms, who, what in syncs:
    w = what.split()
    by[who, w[1], "fdatasync" if w[-1] == "1" else "fsync"].append(ms)
print("syncs %d, %.1f ms in all" % (len(syncs), sum(s[1] for s in syncs)))
for k, v in sorted(by.items(), key=lambda x: -sum(x[1])):
    print("  %-18s dev %-6s %-9s %3d, %6.2f ms, the longest %.2f" % (*k, len(v), sum(v), max(v)))
