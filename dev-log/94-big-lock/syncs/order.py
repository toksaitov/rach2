# order.py NAME LOG TEXT ...: for each phase that TEXT's lines of writes.c name,
# the writes and flushes QEMU's blklogwrites has in LOG and a digest of their
# kinds, places and lengths in order; then whether the runs are the same. The
# requests of a run are left in LOG.list.
import hashlib, re, struct, sys
def requests(p):
    raw = open(p, 'rb').read()
    _, _, count, size = struct.unpack_from('<QQQI', raw, 0)
    at, out = size, []
    for _ in range(count):
        sector, length, flags, _ = struct.unpack_from('<QQQQ', raw, at)
        at += size + (0 if flags & 4 else length * size)
        out.append((flags, sector, length))
    return out
runs = {}
args = sys.argv[1:]
for name, log, text in zip(args[::3], args[1::3], args[2::3]):
    reqs, n, row, phase = requests(log), 0, [], []
    ends = [(m[0], int(m[1])) for m in re.findall(r'writes: phase (\S+) (\d+)', open(text, errors='replace').read())]
    lines = open(log + '.list', 'w')
    for what, end in ends:
        part = []
        while reqs and (n < end or reqs[0][0] & 1):
            part.append(reqs.pop(0))
            n += not part[-1][0] & 1
        f = sum(q[0] & 1 for q in part)
        body = '\n'.join('%d %d %d' % q for q in part)
        lines.write('%s\n%s\n' % (what, body))
        row.append((what, len(part) - f, f, hashlib.sha256(body.encode()).hexdigest()[:12]))
    row.append(('after', len(reqs), 0, ''))
    runs[name] = row
first = None
for name, row in runs.items():
    first = first or row
    other = [i for i in range(max(len(row), len(first))) if row[i:i + 1] != first[i:i + 1]]
    print(name + ':', ' '.join('%s %d+%d %s;' % q for q in row) if row is first else
          'as the first' if not other else 'other than the first in ' + ', '.join('%s %d+%d' % row[i][:3] for i in other if i < len(row)))
