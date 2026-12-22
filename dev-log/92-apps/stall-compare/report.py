# report.py [-s] DIR...: judge case.sh's runs, whose records are in each DIR,
# over the touches of the stall load, from its first touch to its 120 s or to
# the first kill. Without -s, one line of the table for each run: the case's
# word, the touches of the four workers together in a second, the pages read
# back, read back from swap and the pool, and sent out in a second, kswapd's
# entries looked at for each frame it gave back, medians but for that ratio;
# the greatest full pressure, the seconds of it at 50 per cent or more, the
# longest hold of the rule, the seconds of progress and the free count's
# median, all as ruleread.py reads them; and, of the readings at 50 per cent
# or more that did not hold, what was missing. With -s, each second instead:
# the second of the load, its touches and that reading of the rule.
import re, statistics, sys


def fields(line):
    w = line.split()
    v = {'t': float(w[0])}
    i = 1
    while i < len(w):
        if w[i] == 'free':
            v['free'], i = (int(w[i + 1]), int(w[i + 2])), i + 3
        elif w[i] == 'marks':
            v['marks'], i = tuple(int(x) for x in w[i + 1:i + 4]), i + 4
        elif w[i] == 'why':
            v['why'], i = w[i + 1].split('+'), i + 2
        else:
            v[w[i]], i = float(w[i + 1]), i + 2
    return v


def run(d, seconds):
    target = d + '/run/target'
    log = open(target + '/kmsg-2.log', errors='replace').read()
    touching = [int(m) / 1e6 for m in re.findall(r'^\d+,\d+,(\d+),.*load: touching$', log, re.M)]
    kills = [(int(m[0]) / 1e6, m[1]) for m in
             re.findall(r'^\d+,\d+,(\d+),[^;]*;memory: oom: killed .*?reason ([a-z .]+),', log, re.M)]
    t0 = touching[0]
    kill = next(((t - t0, r) for t, r in kills if 0 <= t - t0 <= 125), None)
    end = kill[0] if kill else 120
    touches = {}
    for m in re.finditer(r'load: at (\d+) s: ([\d ]+);', open(target + '/stall.out').read()):
        touches[int(m[1])] = sum(int(x) for x in m[2].split())
    rows = [v for v in map(fields, open(d + '/rule.log')) if 0 < v['up'] - t0 <= end + 1]
    if seconds:
        for v in rows:
            s = round(v['up'] - t0)
            print('%3d s touches %6d full %3d read %6d (anon %6d file %6d) sent %6d back %6d '
                  'free %6d-%6d kscan %7d ksteal %6d progress %d held %2d %s' % (
                      s, touches.get(s, 0), v['full'], v['read'], v['ra'], v['rf'], v['sent'],
                      v['back'], v['free'][0], v['free'][1], v['kscan'], v['ksteal'],
                      v['progress'], v['held'], '+'.join(v['why'])))
        return
    med = lambda k: statistics.median(v[k] for v in rows)
    live = [n for s, n in touches.items() if 0 < s <= end]
    missing = {}
    for v in rows:
        if v['full'] >= 50 and not v['held']:
            for w in v['why']:
                missing[w] = missing.get(w, 0) + 1
    steal = sum(v['ksteal'] for v in rows)
    print('| %s | %s | %d | %d | %d | %d | %d | %.1f | %d | %d | %d | %d | %d | %s |' % (
        d.rstrip('/').split('/')[-1],
        'killed by %s at %.0f s' % (kill[1], kill[0]) if kill else 'none ended',
        statistics.median(live), med('ra'), med('rf'), med('back'), med('sent'),
        sum(v['kscan'] for v in rows) / steal if steal else 0,
        max(v['full'] for v in rows), sum(v['full'] >= 50 for v in rows),
        max(v['held'] for v in rows), sum(v['progress'] for v in rows),
        statistics.median((v['free'][0] + v['free'][1]) / 2 for v in rows),
        ', '.join('%s %d' % x for x in sorted(missing.items())) or '-'))


args = sys.argv[1:]
each = args[:1] == ['-s']
if not each:
    print('| Run | Outcome | Touches/s | Anon read back/s | File read back/s | From swap/s '
          '| Sent/s | Scanned per page taken | Full, max | s at 50 | Held, s | Progress, s '
          '| Free, median | Missing at 50 |')
    print('|---' * 14 + '|')
for d in args[each:]:
    run(d, each)
