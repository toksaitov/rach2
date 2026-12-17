# summ.py RACH2_LOG LINUX_DIR: tabulate, for each variant of tcplatemusl, the
# retransmission timeouts and segments sent again of each system, and how
# many of them were counted within 0.3 s of a clock's wake later than 50 ms,
# that is, beside a guest that stood still. RACH2_LOG is the output of
# `tests/run tcploop`, LINUX_DIR the logs linux.sh wrote. Each count with no
# such wake beside it is listed under its row as "alone".
import glob
import os
import re
import sys

EVENT = re.compile(r'conn (\d+): (server|client): timeouts (\d+), segments sent again (\d+), '
                   r'counted between ([\d.]+) and ([\d.]+) s')
CLOCK = re.compile(r'clock (\d+): woke (\d+) ms late from a sleep begun at ([\d.]+) s')
FINAL = re.compile(r'conn (\d+): (server|client): rto .* segments sent again (\d+), timeouts (\d+)')
KEYS = re.compile(r'keys \d+, answered')
FIELDS = ('conns', 'rto', 'rto_near', 'rx', 'rx_near', 'late', 'late150', 'worst')


def analyse(text):
    """Return the counts of one variant's output and its counts alone."""
    stalls = [(float(m.group(3)), float(m.group(3)) + 0.02 + int(m.group(2)) / 1000.0,
               int(m.group(2))) for m in CLOCK.finditer(text)]
    last = {}
    r = dict.fromkeys(FIELDS, 0)
    alone = []
    for m in EVENT.finditer(text):
        end = (m.group(1), m.group(2))
        rto0, rx0 = last.get(end, (0, 0))
        rto, rx = int(m.group(3)), int(m.group(4))
        a, b = float(m.group(5)), float(m.group(6))
        if any(s0 <= b and s1 >= a - 0.3 for s0, s1, _ in stalls):
            r['rto_near'] += rto - rto0
            r['rx_near'] += rx - rx0
        else:
            alone.append(m.group(0))
        last[end] = (rto, rx)
    r['conns'] = len(KEYS.findall(text))
    r['rto'] = sum(int(m.group(4)) for m in FINAL.finditer(text))
    r['rx'] = sum(int(m.group(3)) for m in FINAL.finditer(text))
    r['late'] = len(stalls)
    r['late150'] = sum(1 for s in stalls if s[2] >= 150)
    r['worst'] = max([s[2] for s in stalls] or [0])
    return r, alone


def table(name, sections):
    """Print the Markdown table of one system's variants."""
    print('### ' + name)
    print()
    print('| Variant | Connections | Timeouts | Beside a stall | Segments sent again | Beside a stall '
          '| Late wakes over 50 ms | Over 150 ms | Latest, ms |')
    print('| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |')
    total = dict.fromkeys(FIELDS, 0)
    notes = []
    for variant, text in sections:
        r, alone = analyse(text)
        print('| %s | %s |' % (variant, ' | '.join(str(r[k]) for k in FIELDS)))
        for k in FIELDS:
            total[k] = max(total[k], r[k]) if k == 'worst' else total[k] + r[k]
        notes += ['* alone: %s %s' % (variant, a) for a in alone]
    print('| all | %s |' % ' | '.join(str(total[k]) for k in FIELDS))
    print()
    for n in notes:
        print(n)
    if notes:
        print()


def main():
    text = open(sys.argv[1]).read()
    parts = re.split(r'@etude 1 begin guest\.tcploop\.(\w+)', text)
    table('Rach2', sorted((parts[i], parts[i + 1]) for i in range(1, len(parts), 2)))
    table('Linux', sorted((os.path.basename(f)[:-4], open(f, errors='replace').read())
                          for f in glob.glob(os.path.join(sys.argv[2], '*.log'))))


main()
