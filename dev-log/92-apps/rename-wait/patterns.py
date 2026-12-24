#!/usr/bin/env python3
"""patterns.py: what each way of saving a file costs the disk, on either kernel.

Usage: patterns.py DIR

Makes each pattern ROUNDS times in a new directory below DIR, with a sync
before it, and prints for each step of it the middle wall time, and the
writes and flushes the whole disk had in all rounds, by /proc/diskstats on
Linux and by the calls' own record on a Rach2 kernel built with count.patch.
"""
import os
import shutil
import struct
import sys
import time

ROUNDS = 20
RECORD = "/sys/kernel/debug/callwait"
ROW = 216


def disk():
    """The writes and flushes so far: of the disk on Linux, of the recorded calls on Rach2."""
    if os.path.exists(RECORD):
        with open(RECORD, "rb") as f:
            data = f.read()
        n = struct.unpack_from("<I", data)[0]
        w = f = 0
        for i in range(n):
            c = struct.unpack_from("<5I", data, 8 + i * ROW + 36)
            w, f = w + c[1] + c[2], f + c[3]
        return w, f
    with open("/proc/diskstats", encoding="ascii") as f:
        for line in f:
            w = line.split()
            if w[2] == "vda":
                return int(w[7]), int(w[18])
    return 0, 0


def put(path, size, sync=None, flags=os.O_CREAT | os.O_TRUNC, at=0):
    """Write `size` bytes to a file, then `sync` it."""
    fd = os.open(path, os.O_WRONLY | flags, 0o600)
    os.pwrite(fd, os.urandom(size), at)
    if sync:
        sync(fd)
    os.close(fd)


def patterns(d):
    """Each pattern: its name, what to do once before, and what a round does."""
    return [
        ("fsync, overwrite in place", lambda: put(d + "/a", 65536), lambda i: put(d + "/a", 4096, os.fsync, 0, 4096 * (i % 16))),
        ("fdatasync, overwrite in place", lambda: put(d + "/b", 65536), lambda i: put(d + "/b", 4096, os.fdatasync, 0, 4096 * (i % 16))),
        ("fsync, append a block", lambda: put(d + "/c", 4096), lambda i: put(d + "/c", 4096, os.fsync, 0, 4096 * (i + 1))),
        ("fsync, new file", None, lambda i: put(d + "/n%d" % i, 4096, os.fsync)),
        ("save: write, rename over", lambda: put(d + "/s", 4096), lambda i: (put(d + "/s.new", 4096), os.rename(d + "/s.new", d + "/s"))),
        ("save: write, fsync, rename over", lambda: put(d + "/t", 4096), lambda i: (put(d + "/t.new", 4096, os.fsync), os.rename(d + "/t.new", d + "/t"))),
        ("rename to a free name, synced file", lambda: [put(d + "/m%d" % i, 4096) for i in range(ROUNDS)], lambda i: os.rename(d + "/m%d" % i, d + "/k%d" % i)),
        ("rename a synced directory", lambda: [os.mkdir(d + "/d%d" % i) for i in range(ROUNDS)], lambda i: os.rename(d + "/d%d" % i, d + "/e%d" % i)),
        ("unlink a synced file", lambda: [put(d + "/u%d" % i, 4096) for i in range(ROUNDS)], lambda i: os.unlink(d + "/u%d" % i)),
        ("rmdir a synced directory", lambda: [os.mkdir(d + "/r%d" % i) for i in range(ROUNDS)], lambda i: os.rmdir(d + "/r%d" % i)),
    ]


def main():
    """Run every pattern."""
    d = sys.argv[1] + "/patterns"
    shutil.rmtree(d, ignore_errors=True)
    os.mkdir(d)
    print("%-36s %8s %8s %8s" % ("%d rounds in %s" % (ROUNDS, sys.argv[1]), "ms each", "writes", "flushes"))
    for name, before, step in patterns(d):
        if before:
            before()
        os.sync()
        if os.path.exists(RECORD):
            with open(RECORD, "w", encoding="ascii") as f:
                f.write("1")
        w0, f0 = disk()
        took = []
        for i in range(ROUNDS):
            t = time.monotonic()
            step(i)
            took.append(time.monotonic() - t)
        w1, f1 = disk()
        print("%-36s %8.2f %8.2f %8.2f" % (name, sorted(took)[ROUNDS // 2] * 1e3, (w1 - w0) / ROUNDS, (f1 - f0) / ROUNDS))
    shutil.rmtree(d)


if __name__ == "__main__":
    main()
