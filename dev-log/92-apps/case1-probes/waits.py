# waits.py TRACE [TID...]: what threads of a bkl/trace dump waited for (task
# 6770). For each TID, or without any for the ten threads that waited
# longest on a run queue: the time from each wake to its selection, the time
# from the selection to its resumption, which takes the big lock, its waits
# for that lock and its holds, and the longest of each with the threads that
# ran on its processor meanwhile, or the holds that ended meanwhile. For the
# whole trace: the lock's held share, its longest holds and each entry's sum.
import bisect
import collections
import struct
import sys

data = open(sys.argv[1], 'rb').read()
want = [int(x) for x in sys.argv[2:]]
version, count, lost, _ = struct.unpack_from('<4I', data, 0)
b0, a0, n0, b1, a1, n1 = struct.unpack_from('<6Q', data, 16)
base = (b0 + a0) / 2
rate = (n1 - n0) / ((b1 + a1) / 2 - base) / 1e6  # ms per cycle
wakes, selects, runs = (collections.defaultdict(list) for _ in range(3))
switches = collections.defaultdict(list)
holds, last = [], 0.0
for i in range(count):
    at, since, waited, tid, nr, arg, vec, cpu, kind = struct.unpack_from('<3QIiIHBB', data, 64 + 40 * i)
    t = (at - base) * rate
    last = max(last, t)
    if kind == 1:
        wakes[tid].append(t)
    elif kind == 2:
        selects[tid].append((t, cpu))
        switches[cpu].append((t, tid))
    elif kind == 3:
        runs[tid].append(t)
    elif kind == 4:
        s = (since - base) * rate
        holds.append((t, s, waited * rate, tid, nr, vec, cpu))
holds.sort()
for v in list(switches.values()) + list(selects.values()) + list(wakes.values()) + list(runs.values()):
    v.sort()
ends = [h[0] for h in holds]
print('records %d, lost %d, from %.3f s of the monotonic clock, records to %.0f ms, held %.1f%%' %
      (count, lost, n0 / 1e9, last, 100 * sum(h[0] - h[1] for h in holds) / max(last, 1)))
for h in sorted(holds, key=lambda h: h[1] - h[0])[:12]:
    print('  hold %.2f ms at %.0f, tid %d nr %d vector %d cpu %d' % (h[0] - h[1], h[1], h[3], h[4], h[5], h[6]))
kinds = collections.Counter()
for h in holds:
    kinds[(h[4], h[5])] += h[0] - h[1]
print('  held by entry (nr, vector): ' + ', '.join('%s %.0f ms' % (k, v) for k, v in kinds.most_common(8)))


def ran(cpu, s, e):
    """The threads selected on `cpu` over [s, e], with their times."""
    v, c = switches[cpu], collections.Counter()
    i = max(0, bisect.bisect_right(v, (s, 1 << 40)) - 1)
    while i < len(v) and v[i][0] < e:
        end = v[i + 1][0] if i + 1 < len(v) else e
        c[v[i][1]] += max(0.0, min(end, e) - max(v[i][0], s))
        i += 1
    return ', '.join('%d %.1f' % x for x in c.most_common(6)) + ' of %d threads' % len(c)


def held(s, e):
    """The holds that overlap [s, e], the longest first."""
    i, r = bisect.bisect_left(ends, s), []
    while i < len(holds) and holds[i][1] < e:
        r.append(holds[i])
        i += 1
    r.sort(key=lambda h: h[1] - h[0])
    return '; '.join('tid %d nr %d %.2f' % (h[3], h[4], h[0] - h[1]) for h in r[:4]) + ' of %d holds' % len(r)


def queue(tid):
    """Each wait of `tid` from a wake to its next selection."""
    out, sel = [], selects[tid]
    for k, w in enumerate(wakes[tid]):
        i = bisect.bisect_left(sel, (w, -1))
        if i < len(sel) and (k + 1 == len(wakes[tid]) or wakes[tid][k + 1] >= sel[i][0]):
            out.append((sel[i][0] - w, w, sel[i][1]))
    return out


if not want:
    want = sorted(wakes, key=lambda t: -max([q[0] for q in queue(t)] or [0]))[:10]
for tid in want:
    q = queue(tid)
    mine = [h for h in holds if h[3] == tid]
    first = min([w for w in wakes[tid][:1]] + [s[0] for s in selects[tid][:1]] or [0])
    print('tid %d: from %.0f ms, %d wakes, queue %.1f ms, lock waits %.1f ms, holds %.1f ms' %
          (tid, first, len(wakes[tid]), sum(x[0] for x in q), sum(h[2] for h in mine),
           sum(h[0] - h[1] for h in mine)))
    for d, w, cpu in sorted(q, reverse=True)[:3]:
        print('    queued %.1f ms at %.0f on cpu %d: ran %s' % (d, w, cpu, ran(cpu, w, w + d)))
    for h in sorted(mine, key=lambda h: -h[2])[:3]:
        print('    lock wait %.1f ms at %.0f, nr %d: %s' % (h[2], h[1] - h[2], h[4], held(h[1] - h[2], h[1])))
