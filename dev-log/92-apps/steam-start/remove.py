#!/usr/bin/env python3
"""Time removing one hard-linked copy of a temporary Steam runtime.

Usage: remove.py SOURCE PARENT synced|unsynced

SOURCE must be a complete, stopped pressure-vessel temporary tree. PARENT
must be on the same file system and writable by the throwaway account. The
script makes a unique directory there and copies the tree with hard links,
then removes that copy, leaving SOURCE in place. With `synced`, the copied
names are synced before timing starts, while `unsynced` leaves them for the
write-back. The wall and processor times of the scan and the removals, and of
the slowest removals, are in seconds. Nothing in SOURCE is removed.
"""
import json
import os
import resource
import shutil
import subprocess
import sys
import tempfile
import time


def main():
    """Remove a hard-linked copy and report where the removal spent its time."""
    source, parent, mode = sys.argv[1:]
    if mode not in ("synced", "unsynced"):
        raise ValueError(mode)
    os.sync()
    with tempfile.TemporaryDirectory(prefix="steam-remove.", dir=parent) as work:
        tree = os.path.join(work, "tree")
        subprocess.run(["cp", "-al", source, tree], check=True)
        if mode == "synced":
            os.sync()
        begin = time.monotonic()
        a = resource.getrusage(resource.RUSAGE_SELF)
        names, dirs, calls = 0, 0, []
        for path, subdirs, files, fd in os.fwalk(tree, topdown=False):
            for name in files:
                t = time.monotonic_ns()
                os.unlink(name, dir_fd=fd)
                calls.append((time.monotonic_ns() - t, os.path.relpath(os.path.join(path, name), tree)))
                names += 1
            for name in subdirs:
                if os.path.islink(os.path.join(path, name)):
                    os.unlink(name, dir_fd=fd)
                    names += 1
                else:
                    os.rmdir(name, dir_fd=fd)
                    dirs += 1
        os.rmdir(tree)
        end = time.monotonic()
        b = resource.getrusage(resource.RUSAGE_SELF)
        most = sorted(calls, reverse=True)[:10]
        ld = [(t, path) for t, path in calls if os.path.basename(path) == "ld-2.31.so"]
        print(json.dumps({"mode": mode, "names": names, "dirs": dirs + 1,
                          "wall": end - begin, "user": b.ru_utime - a.ru_utime,
                          "system": b.ru_stime - a.ru_stime,
                          "slowest": [(t / 1e9, path) for t, path in most],
                          "ld": [(t / 1e9, path) for t, path in ld]}))


if __name__ == "__main__":
    main()
