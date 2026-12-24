# cutsteps.py LOG CONSOLE: each write and flush under the step it belongs to
import re
import struct
import sys
raw = open(sys.argv[1], 'rb').read()
names = dict(re.findall(r'^step (\d+) (.*)$', open(sys.argv[2]).read(), re.M))
magic, version, count, size = struct.unpack_from('<QQQI', raw, 0)
at = size
step = 0
line = []
for _ in range(count):
    sector, n, flags, data = struct.unpack_from('<QQQQ', raw, at)
    at += size
    body = raw[at:at + n * size]
    at += n * size
    if flags & 1:
        line.append('F')
        continue
    line.append('%d+%d' % (sector // 8, n // 8))
    m = re.match(rb'(\d+)\n\0', body)
    if m and n == 8 and int(m.group(1)) == step + 1:
        step += 1
        print('%d %s: %s' % (step, names.get(str(step), '?'), ' '.join(line)))
        line = []
print('rest:', ' '.join(line))
