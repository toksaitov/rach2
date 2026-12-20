# phases.py DIR: from u23.sh's DIR, for each runaway from its start to its
# kill, and for the second from 45 s after its start, the SSH probes' count,
# median, longest and number over 3 s, on the host's clock of runaway.txt
# and probe.txt. A probe that failed counts as 99 s.
import statistics
import sys
import time

d = sys.argv[1]


def secs(hms):
    h, m, s = hms.split(":")
    return int(h) * 3600 + int(m) * 60 + int(s)


def local(epoch):
    t = time.localtime(float(epoch))
    return t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec


ev = {}
for line in open(d + "/runaway.txt"):
    f = line.split()
    ev[(f[1], f[2])] = local(f[-1])
probes = []
for line in open(d + "/probe.txt"):
    f = line.split()
    if len(f) >= 3 and f[0] == "probe:":
        try:
            x = float(f[2])
        except ValueError:
            x = 99.0
        probes.append((secs(f[1].rstrip(":")), x))
a1, k1 = ev[("1:", "started")], ev[("1:", "kill")]
a2, k2 = ev[("2:", "started")], ev[("2:", "kill")]
for name, a, b in [("runaway 1", a1, k1), ("runaway 2", a2, k2), ("2 from 45 s", a2 + 45, k2)]:
    v = [x for t, x in probes if a <= t < b]
    print("%-11s %3d probes, median %.2f s, longest %.2f s, %d over 3 s"
          % (name, len(v), statistics.median(v), max(v), len([x for x in v if x > 3])))
