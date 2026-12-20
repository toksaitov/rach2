# keyhv.py HV.CSV DIR: from u23.sh's DIR, for each runaway from 5 s before its
# start to 30 s after its kill, the gaps of over 0.5 s between keys that
# reached the desktop's terminal, each with the longest share of the PC that
# Hyper-V itself ran in a second the gap spans, from hv.sh's CSV, and the
# longest gap that spans no second over 8%, where a share over 8% marks the
# testing host's stand (host-stand.md). Unlike u23gaps.py it matches no key
# to its send, so keys lost in a stand do not lengthen the figures after it.
import calendar
import sys
import time

hv = {}
for line in open(sys.argv[1]):
    f = line.strip().strip('"').split('","')
    try:
        t = calendar.timegm(time.strptime(f[0][:19], '%m/%d/%Y %H:%M:%S')) - 6 * 3600
        hv[t] = float(f[1])
    except (ValueError, IndexError):
        pass
d = sys.argv[2]
w = open(d + '/after.txt').readline().split()
off = float(w[3]) - (float(w[1]) + float(w[5])) / 2
got = [float(l.split()[0]) - off for l in open(d + '/keys.log') if len(l.split()) == 2]
runs = [l.split() for l in open(d + '/runaway.txt')]
starts = [float(r[3]) for r in runs if r[2] == 'started']
kills = [float(r[4]) for r in runs if r[2] == 'kill']


def share(a, b):
    return max([hv.get(s, 0.0) for s in range(int(a), int(b) + 1)] or [0.0])


for k, (a, b) in enumerate(zip(starts, kills)):
    arr = sorted(t for t in got if a - 5 <= t <= b + 30)
    gaps = [(arr[n + 1] - arr[n], arr[n]) for n in range(len(arr) - 1)]
    calm = [g for g in gaps if share(g[1], g[1] + g[0]) <= 8]
    print('runaway %d: %d keys; longest gap %.2f s; in no stand %.2f s'
          % (k + 1, len(arr), max(gaps)[0], max(calm)[0] if calm else 0))
    for g, t in gaps:
        if g > 0.5:
            print('  %.2f s from %.1f s, %s, Hyper-V up to %.1f%%'
                  % (g, t - a, time.strftime('%H:%M:%S', time.gmtime(t + 6 * 3600)), share(t, t + g)))
