#!/usr/bin/env python3
"""linux.py: read a trace of calls on files that measure.py made on Linux.

Usage: linux.py FILE [-u FIRST] [-f SECONDS] [-t SECONDS]

The table has, for each kind of call, how many ended, how many of them with
an error, and their wall time in milliseconds, and then the disk's requests:
the flushes and the writes that anybody issued. An open counts when its flags
have O_CREAT, whether or not it made the file. The trace has no call of a
32-bit program, which Linux's events leave out. -u leaves out the threads
numbered before FIRST, and -f and -t keep the calls that began between two
times of the monotonic clock.
"""
import argparse
import re

LINE = re.compile(r"^\s*(.+)-(\d+)\s+\[\d+\]\s+\S+\s+([\d.]+): (\S+?)(\(| -> |: )(.*)$")
NAMES = {"renameat": "rename", "renameat2": "rename", "unlinkat": "unlink", "mkdirat": "mkdir",
         "linkat": "link", "symlinkat": "symlink", "ftruncate": "truncate", "openat": "open", "creat": "open"}


def main():
    """Print a trace."""
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("-u", type=int, default=0)
    ap.add_argument("-f", type=float, default=0)
    ap.add_argument("-t", type=float, default=1e18)
    a = ap.parse_args()
    began, sums, flushes, writes = {}, {}, 0, 0
    with open(a.file, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = LINE.match(line)
            if not m:
                continue
            tid, at, name, how, rest = int(m[2]), float(m[3]), m[4], m[5], m[6]
            if name == "block_rq_issue":
                if a.f <= at <= a.t:
                    kind = rest.split()[1]
                    flushes += kind.startswith("F")
                    writes += "W" in kind
                continue
            if not name.startswith("sys_") or tid < a.u:
                continue
            call = name[4:]
            if how == "(":
                began[tid] = (call, at, rest)
            elif tid in began and began[tid][0] == call:
                _, since, args = began.pop(tid)
                if not a.f <= since <= a.t:
                    continue
                if call in ("open", "openat"):
                    flags = re.search(r"flags: (?:0x)?([0-9a-f]+)", args)
                    if not flags or not int(flags[1], 16) & 0o100:
                        continue
                s = sums.setdefault(NAMES.get(call, call), [0, 0, 0.0, 0.0])
                s[0] += 1
                s[1] += int(rest.split()[0], 16) >> 63
                s[2] += (at - since) * 1e3
                s[3] = max(s[3], (at - since) * 1e3)
    print("%-16s %6s %7s %9s %9s" % ("ms", "calls", "failed", "wall", "longest"))
    for name, s in sorted(sums.items(), key=lambda x: -x[1][2]):
        print("%-16s %6d %7d %9.2f %9.2f" % ((name,) + tuple(s)))
    print("the disk: %d flushes, %d writes" % (flushes, writes))


if __name__ == "__main__":
    main()
