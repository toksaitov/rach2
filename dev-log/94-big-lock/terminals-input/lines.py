"""lines.py FILE...: whether each line of con.c's writers and each of its
records is whole in the serial port's output, once and in order. A line of a
writer may be in two parts with records between them, where a TCOOFF of the
load stopped it."""
import re
import sys

FILL = b'abcdefghijklmnopqrstuvwxyz0123456789' * 2
FULL = re.compile(rb'(?:<\d+>\[ *[\d.]+\] (?:race: )?)?([WK]\d\d) (\d{6}) ' + FILL + rb' \1END')
bad = 0
for name in sys.argv[1:]:
    data = open(name, 'rb').read()
    out = re.sub(rb'\x1b\[6n|\x1b\[c', b'', data)
    seen = {}
    cut = []
    part = b''
    parts = 0
    for line in out.split(b'\n'):
        line = line.rstrip(b'\r')
        if part and not line.startswith((b'<', b'W', b'K')) and FULL.fullmatch(part + line):
            line, part = part + line, b''
            parts += 1
        elif re.match(rb'W\d?\d?( |$)', line) and b'total' not in line and not line.endswith(b'END'):
            part = line
            continue
        if FILL[:4] not in line and b'END' not in line:
            continue
        m = FULL.fullmatch(line)
        if not m or (m.group(1)[:1] == b'K') != line.startswith(b'<'):
            cut.append(line[:150])
            continue
        seen.setdefault(m.group(1), []).append(int(m.group(2)))
    total = dict((m.group(1), int(m.group(2))) for m in re.finditer(rb'([WK]\d\d) total (\d+)', out))
    order = [k for k, v in seen.items() if v != list(range(total.get(k, len(v))))]
    lost = [k for k in total if k not in seen and total[k]]
    dropped = re.findall(rb'dropped: \d+ record', out)
    if part:
        cut.append(part)
    ok = not cut and not order and not lost and not dropped
    bad += not ok
    print('%s: %s: %d lines and records whole, %d of them in two parts, %d not, out of order or lost: %s%s' % (
        name, 'right' if ok else 'WRONG', sum(map(len, seen.values())), parts, len(cut),
        b' '.join(sorted(order + lost)).decode() or 'none', ' ' + repr(dropped) if dropped else ''))
    for line in cut[:4]:
        print('    ' + repr(line))
sys.exit(bad != 0)
