#!/usr/bin/env python3
"""drop.py: put the programs' files out of memory.

Usage: drop.py LIST...

Each LIST is one of nix/read-ahead, whose lines end in a path. Dropped are the
files they name, the programs' whole directories and the home of the account
startbench, since Rach2 has no drop_caches. Names and inodes stay in memory,
so a start after it reads less than after a boot. Runs as root.
"""

import os
import sys


def drop(path):
    """Put one file out of memory, when it can be opened."""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        os.close(fd)
    except OSError:
        pass


def main(lists):
    """Drop what the lists name and what lies beside it."""
    seen = set()
    for name in lists:
        with open(name, encoding="utf-8") as f:
            seen.update(line.rstrip("\n").split(" ", 2)[2] for line in f if line[0] != "#")
    tops = {os.path.dirname(p) for p in seen if not p.startswith("/nix/store/")}
    tops |= {"/".join(p.split("/")[:4]) for p in seen if p.startswith("/nix/store/")}
    for top in list(tops) + ["/home/startbench"]:
        for at, _, names in os.walk(top):
            seen.update(os.path.join(at, n) for n in names if not os.path.islink(os.path.join(at, n)))
    os.sync()
    for path in seen:
        drop(path)
    print("ahead: dropped %d files" % len(seen))


if __name__ == "__main__":
    main(sys.argv[1:])
