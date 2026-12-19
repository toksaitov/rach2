"""Read a bkl/trace dump limited to one thread: its wake-to-run latency and
its holds and waits for the big lock, as percentiles and maxima."""
import struct, sys

def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(len(v) * p / 100))] if v else 0

def main(path, tid):
    data = open(path, 'rb').read()
    version, count, lost, _ = struct.unpack_from('<4I', data, 0)
    b0, a0, n0, b1, a1, n1 = struct.unpack_from('<6Q', data, 16)
    rate = (n1 - n0) / (((b1 + a1) / 2) - ((b0 + a0) / 2)) / 1000  # us per cycle
    rows = [struct.unpack_from('<3QIiIHBB', data, 64 + 40 * i) for i in range(count)]
    rows.sort(key=lambda r: r[0])
    wake = None
    lat, holds, waits, gaps = [], [], [], []
    last = None
    for at, since, waited, t, nr, arg, vec, cpu, kind in rows:
        if kind == 1 and t == tid:
            wake = at
        elif kind == 3 and t == tid and wake is not None:
            lat.append((at - wake) * rate)
            wake = None
        elif kind == 2 and t == tid and wake is not None:
            lat.append((at - wake) * rate)
            wake = None
        elif kind == 4 and t == tid:
            holds.append((at - since) * rate)
            waits.append(waited * rate)
            if last is not None:
                gaps.append(((since - waited) - last) * rate)
            last = at
    print('records %d lost %d interval %.0f ms' % (count, lost, (n1 - n0) / 1e6))
    for name, v in (('wake to run', lat), ('hold', holds), ('wait for the lock', waits),
                    ('from a hold to the next take', gaps)):
        print('%s: %d, median %.0f us, 99%% %.0f us, max %.0f us, sum %.0f us'
              % (name, len(v), pct(v, 50), pct(v, 99), max(v) if v else 0, sum(v)))

if __name__ == '__main__':
    main(sys.argv[1], int(sys.argv[2]))
