# share.py OUT...: for the runs of teardown.sh in OUT, the SSH probes grouped
# by the share of its processors the host gave the guest meanwhile: 1 less
# the steal's part of /proc/stat's time over the probe (task 6770). For each
# group, the probes, their median and longest time, the median times the
# share, which stays the same when the time is processor time alone, and how
# many ran in a round's teardown, from its end to 2 s after its programs left.
import re
import statistics
import sys

rows = []
for out in sys.argv[1:]:
    text = open(out + '/rounds.log').read()
    marks = re.findall(r'round (\d+) (\w+) ([0-9.]+) up ([0-9.]+)', text)
    off = float(marks[0][2]) - float(marks[0][3])
    ends = {r: float(t) for r, k, t, u in marks if k == 'end'}
    gone = {r: float(t) for r, k, t, u in marks if k == 'gone'}
    cpu = []
    for line in open(out + '/cpu.log'):
        f = line.split()
        if len(f) > 11 and f[1] == 'cpu':
            v = [int(x) for x in f[2:10]]
            cpu.append((float(f[0]) + off, sum(v), v[7]))
    for line in open(out + '/steps.log'):
        s, took = [float(x) for x in line.split()[:2]]
        a = [c for c in cpu if c[0] <= s] or cpu[:1]
        b = [c for c in cpu if c[0] >= s + took] or cpu[-1:]
        a, b = a[-1], b[0]
        if b[1] > a[1]:
            down = any(e - took < s < gone.get(r, e) + 2 for r, e in ends.items())
            rows.append((1 - (b[2] - a[2]) / (b[1] - a[1]), took, down))
for lo, hi in ((0, .05), (.05, .1), (.1, .15), (.15, .25), (.25, .4), (.4, .7), (.7, .95), (.95, 1.01)):
    for down in (False, True):
        g = [r for r in rows if lo <= r[0] < hi and r[2] == down]
        if g:
            t = [r[1] for r in g]
            print('share %.2f to %.2f, %s: %d probes, median %.2f s, longest %.2f s, median x share %.2f' % (
                lo, hi, 'teardown' if down else 'load', len(g), statistics.median(t), max(t),
                statistics.median([r[0] * r[1] for r in g])))
