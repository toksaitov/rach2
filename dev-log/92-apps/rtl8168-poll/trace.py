"""Read a bkl/trace dump: the interval, its loss, and the longest holds."""
import struct, sys

def main(path, vector, tid):
    data = open(path, 'rb').read()
    version, count, lost, _ = struct.unpack_from('<4I', data, 0)
    b0, a0, n0, b1, a1, n1 = struct.unpack_from('<6Q', data, 16)
    rate = (n1 - n0) / (((b1 + a1) / 2) - ((b0 + a0) / 2))  # ns per cycle
    rows = []
    for i in range(count):
        at, since, waited, t, nr, arg, vec, cpu, kind = struct.unpack_from('<3QIiIHBB', data, 64 + 40 * i)
        if kind == 4:
            rows.append(((at - since) * rate / 1000, waited * rate / 1000, t, nr, vec, cpu))
    def top(sel, name):
        r = [x for x in rows if sel(x)]
        if not r:
            print('%s: no holds' % name)
            return
        m = max(r)
        print('%s: holds %d, longest %.1f us (tid %d nr %d vector %d cpu %d, waited %.1f us), held %.1f us in all'
              % (name, len(r), m[0], m[2], m[3], m[4], m[5], m[1], sum(x[0] for x in r)))
    print('version %d records %d lost %d interval %.3f ms, %.3f ns/cycle' % (version, count, lost, (n1 - n0) / 1e6, rate))
    top(lambda x: True, 'all')
    if vector >= 0:
        top(lambda x: x[4] == vector, 'vector %d' % vector)
    if tid > 0:
        top(lambda x: x[2] == tid, 'tid %d' % tid)
        top(lambda x: x[2] == tid and x[4] == vector, 'tid %d vector %d' % (tid, vector))

if __name__ == '__main__':
    main(sys.argv[1], int(sys.argv[2]), int(sys.argv[3]))
