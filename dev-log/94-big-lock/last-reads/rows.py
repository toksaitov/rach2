# rows.py DIR KIND TAG...: the middle over the runs DIR/TAG-KIND-N of rows.c, us
import glob, re, statistics, sys
d, kind, tags = sys.argv[1], sys.argv[2], sys.argv[3:]
got = {}
order = []
for t in tags:
    for f in glob.glob('%s/%s-%s-*' % (d, t, kind)):
        for l in open(f):
            m = re.match(r'row (.*?): (1: .*)', l)
            if not m:
                continue
            if 'BAD' in l:
                sys.exit(f + ': ' + l)
            if m[1] not in order:
                order.append(m[1])
            for n, v in re.findall(r'(\d): (\d+) \(', m[2]):
                got.setdefault((m[1], t, n), []).append(int(v))
for name in order:
    print('| %s |' % name, ' | '.join(' | '.join('%.2f' % (statistics.median(got[name, t, n]) / 1000) for n in '124') for t in tags), '|')
