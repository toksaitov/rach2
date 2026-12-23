#!/usr/bin/env python3
"""calls.py: read the record of a kernel built with count.patch.

Usage: calls.py FILE [-u FIRST] [-f SECONDS] [-t SECONDS] [-l]

FILE is a copy of /sys/kernel/debug/callwait. The table has, for each kind of
call, the calls that did something to a name, a size or the disk, their wall
time, and the time in them that the thread waited for the disk: for reads,
writes, flushes, and buffers that another thread was writing or reading, all
in milliseconds, and the counts of writes and flushes. -u leaves out the
processes numbered before FIRST, -f and -t keep the calls that began between
two times of the monotonic clock, and -l prints each call with its paths.
"""
import argparse
import struct

ROW = struct.Struct("<QQ5I5I4Ii16s8s56s56s")
CREATED, REPLACED, DIR, ACROSS, CUT, NOW = 1, 2, 4, 8, 16, 32
MEMORY = ("/dev/shm/", "/run/", "/proc/", "/sys/")


def rows(path):
    """The calls of a record, and how many it lost; those that name a file kept in memory are left out."""
    data = open(path, "rb").read()
    n, lost = struct.unpack_from("<II", data)
    size = (len(data) - 8) // n if n else 192
    out = []
    for i in range(n):
        f = ROW.unpack_from(data, 8 + i * size)
        r = dict(zip(("start", "wall"), f[:2]))
        r["us"], r["n"] = f[2:7], f[7:12]
        r["pid"], r["tid"], r["nr"], r["how"], r["ret"] = f[12:17]
        r["comm"], r["what"], r["a"], r["b"] = (x.split(b"\0")[0].decode("utf-8", "replace") for x in f[17:21])
        if not r["a"].startswith(MEMORY):
            out.append(r)
    return out, lost


def kind(r):
    """What a call is counted as."""
    what, how = r["what"], r["how"]
    if what == "rename" and r["ret"] == 0:
        name = "rename, directory" if how & DIR else "rename over a file" if how & REPLACED else "rename to a free name"
        return name
    if what == "open":
        return "create" if how & CREATED else "open that truncates" if how & CUT else "open, other"
    if what == "trunc":
        return "truncate, smaller" if how & CUT else "truncate, other"
    if what == "unlink":
        return "unlink, written at once" if how & NOW else "unlink, kept" if r["ret"] == 0 else "unlink, failed"
    if what == "":
        return "call %d" % (r["nr"] & 0xffff)
    return what if r["ret"] >= 0 else what + ", failed"


def table(found):
    """The rows' sums by kind, the longest wait first."""
    sums = {}
    for r in found:
        s = sums.setdefault(kind(r), [0] * 9)
        reads, writes, durable, flush, buf = r["us"]
        add = (1, r["wall"] / 1e6, reads / 1e3, (writes + durable) / 1e3, flush / 1e3, buf / 1e3,
               r["n"][1] + r["n"][2], r["n"][3], sum(r["us"]) > 0)
        for i, v in enumerate(add):
            s[i] += v
    return sorted(sums.items(), key=lambda x: -(sum(x[1][3:6])))


def main():
    """Print a record."""
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("-u", type=int, default=0)
    ap.add_argument("-f", type=float, default=0)
    ap.add_argument("-t", type=float, default=1e18)
    ap.add_argument("-l", action="store_true")
    a = ap.parse_args()
    found, lost = rows(a.file)
    found = [r for r in found if a.f <= r["start"] / 1e9 <= a.t and r["pid"] >= a.u]
    if a.l:
        for r in found:
            print("%.3f %s %d/%d %s ret %d wall %.2f r %.2f w %.2f f %.2f b %.2f nw %d nf %d how %d %s %s" % (
                r["start"] / 1e9, r["comm"], r["pid"], r["tid"], kind(r), r["ret"], r["wall"] / 1e6, r["us"][0] / 1e3,
                (r["us"][1] + r["us"][2]) / 1e3, r["us"][3] / 1e3, r["us"][4] / 1e3, r["n"][1] + r["n"][2], r["n"][3],
                r["how"], r["a"], r["b"]))
    print("%-26s %6s %9s %8s %8s %8s %8s %7s %7s" % ("ms", "calls", "wall", "read", "write", "flush", "buffer", "writes", "flushes"))
    for name, s in table(found):
        print("%-26s %6d %9.1f %8.1f %8.1f %8.1f %8.1f %7d %7d" % ((name,) + tuple(s[:8])))
    print("lost %d" % lost)


if __name__ == "__main__":
    main()
