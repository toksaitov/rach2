# u23gaps.py DIR [HV.csv]: from u23.sh's DIR, for each runaway from 5 s
# before its start to 30 s after its kill, the longest gap between keys that
# reached the desktop's terminal and the longest time a key took, each key
# matched to its send by its letter, on the host's clock by after.txt's
# reading of the guest's; with Hyper-V's own share of the PC, from hv.sh's
# CSV, in the seconds of each, where over 8% marks the testing host's stand.
import sys

d = sys.argv[1]
w = open(d + '/after.txt').readline().split()
off = float(w[3]) - (float(w[1]) + float(w[5])) / 2
sent = [l.split() for l in open(d + '/keysend.txt') if len(l.split()) == 2]
got = [l.split() for l in open(d + '/keys.log') if len(l.split()) == 2]
runs = [l.split() for l in open(d + '/runaway.txt')]
starts = [float(r[3]) for r in runs if r[2] == 'started']
kills = [float(r[4]) for r in runs if r[2] == 'kill']
hv = {}
if len(sys.argv) > 2:
    import calendar
    import time
    for line in open(sys.argv[2]):
        f = line.strip().strip('"').split('","')
        try:
            t = calendar.timegm(time.strptime(f[0][:19], '%m/%d/%Y %H:%M:%S')) - 6 * 3600
            hv[t] = float(f[1])
        except (ValueError, IndexError):
            pass
# match each arrival to the first send of its letter not yet matched,
# leaving out the keys that reached the terminal before the first was sent
pairs, i = [], 0
got = [g for g in got if float(g[0]) - off >= float(sent[0][0])]
for t, c in got:
    j = i
    while j < len(sent) and sent[j][1] != c:
        j += 1
    if j == len(sent):
        continue
    pairs.append((float(sent[j][0]), float(t) - off))
    i = j + 1
print('keys sent %d, arrived %d, matched %d; guest clock %+.3f s' % (len(sent), len(got), len(pairs), off))


def share(a, b):
    v = [hv[s] for s in range(int(a), int(b) + 1) if s in hv]
    return max(v) if v else None


for k, (a, b) in enumerate(zip(starts, kills)):
    sel = [p for p in pairs if a - 5 <= p[0] <= b + 30]
    arr = sorted(p[1] for p in sel)
    gap = max((arr[n + 1] - arr[n], arr[n]) for n in range(len(arr) - 1))
    lat = max((p[1] - p[0], p[0]) for p in sel)
    h1, h2 = share(gap[1], gap[1] + gap[0]), share(lat[1], lat[1] + lat[0])
    print('runaway %d: killed %.1f s after its start; %d keys; longest gap %.2f s, from %.1f s, '
          'Hyper-V up to %s%%; longest key %.2f s, sent at %.1f s, Hyper-V up to %s%%'
          % (k + 1, b - a, len(sel), gap[0], gap[1] - a, h1, lat[0], lat[1] - a, h2))
    calm = [p for p in sel if share(p[0], p[1]) is not None and share(p[0], p[1]) <= 8]
    if hv and calm:
        arr = sorted(p[1] for p in calm)
        lat = max((p[1] - p[0], p[0]) for p in calm)
        print('  keys in seconds with Hyper-V at 8%% or under: %d, the longest %.2f s, sent at %.1f s'
              % (len(calm), lat[0], lat[1] - a))
