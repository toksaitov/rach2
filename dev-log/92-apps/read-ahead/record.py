# record.py: record which pages of the system's files a cold start of a
# program reads, and in which order, for a list of nix/read-ahead/lists.
#
#   python3 record.py NAME ENTRY [SETTLE] > NAME
#
# Runs as root in a guest that Linux's kernel runs, with start.py beside it,
# since the page cache's tracepoint of Linux names each page as it comes in.
# It drops the clean caches, starts the program by start.py, whose line goes
# to stderr, and writes a line for each file of the Nix store or of the GNU
# root, in the order of their first reads: the file's size in bytes, the runs
# of its pages as FIRST+COUNT joined by commas, in pages of 4 KiB, and its
# name, which begins with the store path's name without its digest, or with
# /run/rach2-gnu. Runs with a gap of fewer than 16 pages are one, since a
# request of the disk costs more than 60 KiB of it. Pages that the running
# desktop has mapped stay in memory and are in no list.

import os
import re
import subprocess
import sys

TRACE = "/sys/kernel/tracing"
EVENT = TRACE + "/events/filemap/mm_filemap_add_to_page_cache"
STORE, GNU = "/nix/store", "/run/rach2-gnu"
GAP = 16
LINE = re.compile(r"dev (\d+):(\d+) ino ([0-9a-f]+) .*ofs=(\d+)(?: order=(\d+))?")


def put(path, text):
    """Write `text` to the kernel's file `path`."""
    with open(path, "w") as f:
        f.write(text)


def names(top, wanted):
    """Give the paths under `top` of the inodes `wanted`, by their numbers."""
    found, dirs = {}, [top]
    while dirs:
        try:
            entries = list(os.scandir(dirs.pop()))
        except OSError:
            continue
        for entry in entries:
            if entry.is_symlink():
                continue
            if entry.is_dir():
                dirs.append(entry.path)
            elif entry.inode() in wanted:
                found.setdefault(entry.inode(), entry.path)
    return found


def runs(pages):
    """Give the runs of the page numbers `pages`, gaps under GAP closed."""
    out = []
    for page in sorted(pages):
        if out and page - out[-1][1] < GAP:
            out[-1][1] = page
        else:
            out.append([page, page])
    return ",".join("%d+%d" % (a, b - a + 1) for a, b in out)


def main():
    """Record one start."""
    here = os.path.dirname(os.path.abspath(__file__))
    os.sync()
    put("/proc/sys/vm/drop_caches", "3")
    put(TRACE + "/tracing_on", "0")
    put(TRACE + "/buffer_size_kb", "65536")
    put(TRACE + "/trace", "")
    put(EVENT + "/enable", "1")
    put(TRACE + "/tracing_on", "1")
    subprocess.run([sys.executable, here + "/start.py"] + sys.argv[1:], stdout=sys.stderr, check=True)
    put(TRACE + "/tracing_on", "0")
    put(EVENT + "/enable", "0")
    files = {}
    with open(TRACE + "/trace", errors="replace") as f:
        for line in f:
            got = LINE.search(line)
            if got:
                dev = os.makedev(int(got[1]), int(got[2]))
                first = int(got[4]) // 4096
                files.setdefault((dev, int(got[3], 16)), set()).update(
                    range(first, first + (1 << int(got[5] or 0))))
    put(TRACE + "/trace", "")
    paths = {}
    for top in (STORE, GNU):
        dev = os.stat(top).st_dev
        found = names(top, {ino for d, ino in files if d == dev})
        paths.update({(dev, ino): path for ino, path in found.items()})
    total = 0
    for key, pages in files.items():
        if key not in paths:
            continue
        path = paths[key]
        size = os.stat(path).st_size
        last = (size + 4095) // 4096
        text = runs(p for p in pages if p < last)
        if not text:
            continue
        total += sum(int(r.split("+")[1]) for r in text.split(","))
        if path.startswith(STORE + "/"):
            path = path[len(STORE) + 34:]
        print("%d %s %s" % (size, text, path))
    print("record: %s: %d files, %.1f MiB" % (sys.argv[1], len(paths), total / 256), file=sys.stderr)


if __name__ == "__main__":
    main()
