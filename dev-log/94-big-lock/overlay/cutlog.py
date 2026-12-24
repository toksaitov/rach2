# cutlog.py LOG: the writes and flushes of a blklogwrites log, a line each,
# with a digest of the bytes; `marks` cuts them into the steps of ovwrites.c
import hashlib
import struct
import sys
raw = open(sys.argv[1], 'rb').read()
magic, version, count, size = struct.unpack_from('<QQQI', raw, 0)
at = size
out = []
for _ in range(count):
    sector, n, flags, data = struct.unpack_from('<QQQQ', raw, at)
    at += size
    body = b''
    if not flags & 4:
        body = raw[at:at + n * size]
        at += n * size
    out.append((flags, sector, n, hashlib.md5(body).hexdigest()[:8] if body else '-'))
for e in out:
    print('%s %d %d %s' % (e[0], e[1], e[2], e[3] if len(sys.argv) > 2 else ''))
