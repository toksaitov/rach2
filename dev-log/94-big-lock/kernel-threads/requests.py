# requests.py LOG: the requests of a log of QEMU's blklogwrites: a line with the
# writes, the flushes and a digest of all in order, then each request.
import hashlib
import struct
import sys

raw = open(sys.argv[1], "rb").read()
_, _, count, size = struct.unpack_from("<QQQI", raw, 0)
at, out = size, []
for _ in range(count):
    sector, length, flags, _ = struct.unpack_from("<QQQQ", raw, at)
    at += size + (0 if flags & 4 else length * size)
    out.append((flags, sector, length))
text = ["%d %d %d" % e for e in out]
flushes = sum(1 for e in out if e[0] & 1)
print(len(out) - flushes, "writes,", flushes, "flushes,", hashlib.sha256("\n".join(text).encode()).hexdigest()[:12])
print("\n".join(text))
