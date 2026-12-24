#!/usr/bin/env python3
"""requests.py RECORD KERNEL [START END]: what the kernel of trace.patch wrote
to its disks and why, read from debugfs's `wtrace`. KERNEL is that kernel with
its symbols; START and END are seconds of uptime, as start.sh's JSON has them.

It prints the write requests and flushes by the call that caused them, and
then each fsync and fdatasync with what it wrote itself."""
import bisect
import collections
import struct
import subprocess
import sys

ROW = struct.Struct("<QQ9I16s18I132s")
WRITE, FLUSH, SYNC = 0, 1, 2
CALLS = ("ext2_unlink", "ext2_rmdir", "ext2_rename", "ext2_symlink", "ext2_mkdir", "ext2_create", "ext2_link",
         "ext2_fsync", "ext2_fdatasync", "flusher_main", "ext2_put", "node_free")


def symbols(kernel):
    """The addresses of KERNEL's functions, cut to 32 bits, and their names."""
    out = subprocess.run(["nm", kernel], capture_output=True, text=True, check=True).stdout
    rows = [line.split() for line in out.splitlines()]
    found = sorted((int(r[0], 16) & 0xffffffff, r[2].split(".")[0]) for r in rows if len(r) == 3 and r[1] in "tT")
    return [f[0] for f in found], [f[1] for f in found]


def read(path, kernel, start, end):
    """The rows of the record between START and END."""
    at, names = symbols(kernel)
    data = open(path, "rb").read()
    count, size = struct.unpack_from("<II", data)
    rows = []
    for i in range(count):
        f = ROW.unpack_from(data, 8 + i * size)
        row = dict(zip(("start", "lba", "us", "count", "kind", "flags", "dev", "pid", "tid", "nr", "dirty"), f[:11]))
        row["t"] = row["start"] / 1e9
        if not start <= row["t"] <= end:
            continue
        row["comm"] = f[11].split(b"\0")[0].decode("utf-8", "replace")
        row["stack"] = [names[max(bisect.bisect_right(at, pc - 1) - 1, 0)] for pc in f[12:30] if pc]
        row["path"] = f[30].split(b"\0")[0].decode("utf-8", "replace")
        rows.append(row)
    return rows


def cause(row):
    """What made the request, by the functions on its stack."""
    stack = row["stack"]
    call = next((c for c in CALLS if c in stack), None)
    if call == "flusher_main":
        return "the flusher"
    if call in ("ext2_fsync", "ext2_fdatasync"):
        return "a sync that writes " + ("the whole device" if "bcache_sync" in stack else "its file")
    if "ext2_inode_alloc" in stack or "ext2_alloc_block" in stack or "bit_lock" in stack:
        return "the bitmap's turn, in " + (call or "a write")
    return call or " < ".join(stack[2:9])


def main():
    record, kernel = sys.argv[1:3]
    start, end = (float(x) for x in sys.argv[3:5]) if len(sys.argv) > 4 else (0.0, 1e18)
    rows = read(record, kernel, start, end)
    by = collections.defaultdict(lambda: [0, 0, 0.0, 0, 0.0])
    for r in rows:
        if r["kind"] == WRITE:
            b = by[cause(r)]
            b[0] += 1
            b[1] += r["count"]
            b[2] += r["us"] / 1e3
        elif r["kind"] == FLUSH:
            b = by[cause(r)]
            b[3] += 1
            b[4] += r["us"] / 1e3
    print("%-44s %7s %8s %8s %7s %8s" % ("cause", "writes", "sectors", "ms", "flushes", "ms"))
    for k, b in sorted(by.items(), key=lambda x: -x[1][1]):
        print("%-44s %7d %8d %8.0f %7d %8.0f" % (k[:150], *b))
    print("\n%8s %-16s %8s %6s %7s %5s  %s" % ("s", "program", "ms", "writes", "sectors", "flush", "file"))
    for s in rows:
        if s["kind"] != SYNC:
            continue
        own = [r for r in rows if r["kind"] != SYNC and r["tid"] == s["tid"] and
               s["t"] <= r["t"] <= s["t"] + s["us"] / 1e6]
        writes = [r for r in own if r["kind"] == WRITE]
        print("%8.3f %-16s %8.2f %6d %7d %5d%s %s" % (
            s["t"] - (start or rows[0]["t"]), s["comm"], s["us"] / 1e3, len(writes), sum(r["count"] for r in writes),
            len(own) - len(writes), "*" if any("bcache_sync" in r["stack"] for r in own) else " ", s["path"][-70:]))


if __name__ == "__main__":
    main()
