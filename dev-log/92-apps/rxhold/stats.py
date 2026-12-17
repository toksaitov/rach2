#!/usr/bin/env python3
"""stats.py LOG...: per log, the passes over 5, 30 and 60 ms, the longest,
the steal against the pass time for those over 30 ms, and where the worst
frame's largest step was."""
import re
import sys
for path in sys.argv[1:]:
    lines = open(path, errors="replace").read().splitlines()
    passes, cur, steps = [], None, {}
    frames = []
    for line in lines:
        m = re.search(r"rxprof: pass: (?:at=\d+ )?cpu=\d+ .*?pass=(\d+)(?: steal=(\d+))? fr=(\d+)", line)
        if m:
            cur = [int(m.group(1)), int(m.group(2)) if m.group(2) else -1, int(m.group(3)), None]
            passes.append(cur)
            continue
        m = re.search(r"rxprof: worst: (?:from=\d+ )?(\S+) (\d+) us", line)
        if m and cur is not None and cur[3] is None:
            cur[3] = (m.group(1), int(m.group(2)))
        m = re.search(r"max_frames=(\d+) max_pass_us=(\d+)", line)
        if m:
            frames.append(int(m.group(1)))
    total_sum = sum(1 for l in lines if "rxprof: sum" in l)
    over = lambda t: sum(1 for p in passes if p[0] >= t)
    big = [p for p in passes if p[0] >= 30000]
    for p in big:
        if p[3]:
            steps[p[3][0]] = steps.get(p[3][0], 0) + 1
    print("%s: windows=%d max_frames=%s passes>=5ms=%d >=30ms=%d >=60ms=%d longest=%d"
          % (path, total_sum, max(frames) if frames else "-", over(5000), over(30000), over(60000),
             max([p[0] for p in passes] or [0])))
    if big and big[0][1] >= 0:
        d = [p[0] - p[1] for p in big]
        print("  over 30 ms: pass minus steal, median %d us, largest %d us" % (sorted(d)[len(d) // 2], max(d)))
    print("  largest step of the worst frame, passes over 30 ms:", steps)
