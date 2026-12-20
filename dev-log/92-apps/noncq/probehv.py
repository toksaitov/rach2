# probehv.py HV.CSV FILE...: for each SSH probe of FILE, the longest share of
# the PC that Hyper-V itself ran in a second the probe spans, from hv.sh's
# CSV, and of the probes over 3 s or failed, how many span no second over 8%,
# where a share over 8% marks the testing host's stand (host-stand.md).
# FILE is qemu.sh probe's output, its lines `probe: HH:MM:SS: S s` written at
# each probe's end on the host's clock, UTC+5, or trial.sh's ssh.log, its
# lines the start, the end and the status of each probe in epoch seconds.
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
day = min(hv)


def share(a, b):
    return max([hv.get(s, 0.0) for s in range(int(a), int(b) + 1)] or [0.0])


for name in sys.argv[2:]:
    probes = []
    for line in open(name):
        w = line.split()
        if line.startswith('probe: ') and len(w) == 4 and w[3] == 's':
            h, m, s = map(int, w[1].rstrip(':').split(':'))
            end = day - (day + 5 * 3600) % 86400 + h * 3600 + m * 60 + s
            while end < day:
                end += 86400
            took = float(w[2])
            probes.append((end - took, end + 1, took, True))
        elif line.startswith('probe: ') and len(w) == 3 and w[2] == 'failed':
            h, m, s = map(int, w[1].rstrip(':').split(':'))
            end = day - (day + 5 * 3600) % 86400 + h * 3600 + m * 60 + s
            while end < day:
                end += 86400
            probes.append((end - 20, end + 1, 20.0, False))
        elif len(w) == 3 and not line.startswith('probe'):
            a, b = float(w[0]), float(w[1])
            probes.append((a, b, b - a, w[2] == '0'))
    slow = [(p, share(p[0], p[1])) for p in probes if p[2] > 3 or not p[3]]
    quiet = [(p, h) for p, h in slow if h <= 8]
    print('%s: %d probes, %d over 3 s or failed, %d of them in no stand' % (name, len(probes), len(slow), len(quiet)))
    for p, h in slow:
        print('  %s %.2f s%s, Hyper-V up to %.1f%%' % (time.strftime('%H:%M:%S', time.gmtime(p[0] + 6 * 3600)),
                                                    p[2], '' if p[3] else ' failed', h))
