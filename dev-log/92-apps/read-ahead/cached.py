# cached.py: which pages of the lists' files the page cache holds, and a cache
# without them, on Rach2, whose cachestat(2) counts the buffer cache's blocks
# alone. It reads the files 32 KiB at a time and looks what the disks read for
# each, so that `list` and `share` leave the whole files in the cache.
#
#   python3 cached.py drop LIST...     have the cache drop the lists' files
#   python3 cached.py list LIST...     write the lists' lines, in one list,
#                                      with the runs of the pages it holds
#   python3 cached.py less A B         write the list A without B's pages
#   python3 cached.py share LIST...    for each list, the MiB it names and
#                                      the MiB of them that the cache holds
#
# A list is one of record.py's, or one with whole paths. Runs with a gap of
# fewer than 16 pages are one.

import os
import re
import sys

GAP = 16
STEP = 8
WHOLE = re.compile(rb"disk\d+")


def store():
    """Give the store's paths by their names without the digests."""
    out = {}
    for name in os.listdir("/nix/store"):
        out.setdefault(name[33:], []).append("/nix/store/" + name)
    return out


def lines(path):
    """Give the size, the set of pages and the name of each line."""
    with open(path) as f:
        for line in f:
            if line.startswith("#"):
                continue
            size, text, name = line.rstrip("\n").split(" ", 2)
            pages = set()
            for run in filter(None, text.split(",")):
                first, count = map(int, run.split("+"))
                pages.update(range(first, first + count))
            yield int(size), pages, name


def real(name, size, paths):
    """Give the file of `size` that a line names, or None."""
    if name.startswith("/"):
        tries = [name]
    else:
        top, slash, rest = name.partition("/")
        tries = [path + slash + rest for path in paths.get(top, [])]
    for path in tries:
        if os.path.isfile(path) and os.stat(path).st_size == size:
            return path
    return None


def sectors(stat):
    """Give the sectors that the disks have read, of /proc/diskstats."""
    total = 0
    for line in os.pread(stat, 8192, 0).split(b"\n"):
        field = line.split()
        if len(field) > 5 and WHOLE.fullmatch(field[2]):
            total += int(field[5])
    return total


def held(fd, size, stat):
    """Give the pages of `fd`, a file of `size` bytes, that the cache held, to
    the nearest STEP: the steps for whose read, with no readahead, the disks
    read less than the whole."""
    out, was, pages = set(), sectors(stat), (size + 4095) // 4096
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_RANDOM)
    for first in range(0, pages, STEP):
        count = min(STEP, pages - first)
        os.pread(fd, count * 4096, first * 4096)
        now = sectors(stat)
        if now - was < count * 8:
            out.update(range(first, first + count))
        was = now
    return out


def runs(pages):
    """Give the runs of `pages` as a list's text."""
    out = []
    for page in sorted(pages):
        if out and page - out[-1][1] < GAP:
            out[-1][1] = page
        else:
            out.append([page, page])
    return ",".join("%d+%d" % (a, b - a + 1) for a, b in out)


def main():
    """Do one of the four."""
    what, args = sys.argv[1], sys.argv[2:]
    if what == "less":
        # A 32-bit file has the name of the 64-bit one, and another size.
        gone = {(name, size): pages for size, pages, name in lines(args[1])}
        for size, pages, name in lines(args[0]):
            pages -= gone.get((name, size), set())
            if pages:
                print(size, runs(pages), name)
        return
    paths, seen = store(), set()
    stat = os.open("/proc/diskstats", os.O_RDONLY)
    for arg in args:
        named = have = 0
        for size, pages, name in lines(arg):
            path = real(name, size, paths)
            if path is None or (what != "share" and path in seen):
                continue
            seen.add(path)
            fd = os.open(path, os.O_RDONLY)
            if what == "drop":
                os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
            else:
                cached = held(fd, size, stat)
                named, have = named + len(pages), have + len(pages & cached)
                if what == "list" and cached:
                    print(size, runs(cached), name)
            os.close(fd)
        if what == "share":
            print("%s: %.1f MiB named, %.1f in memory" % (os.path.basename(arg), named / 256, have / 256))


if __name__ == "__main__":
    main()
