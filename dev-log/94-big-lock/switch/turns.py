"""turns.py ROUNDS WORDS PROGRAM KERNEL...: futexes.c, built as PROGRAM, on each
kernel in turn on the same processors of the host (CORES), so that a load of the
host falls on all of them alike. For each case the least and the middle of the
cycles, and the least of the lines of memory fetched from beyond the processor's
own cache. A bzImage is Linux, with its mitigations off, since Rach2 has none.
WORDS are fx.depth=N, which puts the threads N control groups deep, or ''."""
import os, re, subprocess, sys, tempfile
rounds, words, program, kernels = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4:]
here = os.path.dirname(os.path.abspath(__file__))
rows, order = {}, []
with tempfile.TemporaryDirectory(prefix='turns.') as d:
    for r in range(rounds):
        for k in kernels:
            off = 'mitigations=off ' if k.endswith('bzImage') else ''
            subprocess.run(['sh', here + '/guest.sh', k, program, d + '/out', off + 'fx.turns=1 ' + words],
                           env=dict(os.environ, LIMIT='20'))
            for l in open(d + '/out', errors='replace'):
                m = re.match(r'F (.{26}) +(\d+) ns +(\d+) cycles +(\d+) instr +([\d.]+) lines +tsc ', l)
                if m:
                    n = m.group(1).strip()
                    if n not in order:
                        order.append(n)
                    rows.setdefault((n, k), []).append((int(m.group(3)), float(m.group(5))))
print('%-26s' % words + ' | '.join('%-22s' % os.path.basename(k) for k in kernels))
for n in order:
    cells = []
    for k in kernels:
        v = sorted(rows.get((n, k), [(0, 0)]))
        cells.append('%7d %7d %6.1f' % (v[0][0], v[len(v) // 2][0], min(x[1] for x in v)))
    print('%-26s' % n + ' | '.join(cells))
