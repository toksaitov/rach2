#!/usr/bin/env python3
"""measure.py: one start of a program with a record of its calls on files.

Usage: measure.py TAG PROGRAM

Runs as root in a guest, beside loop m1's start.py, desk.sh, waits and
zoom.py of ../start-profile and with desk.sh's desktop up. PROGRAM is a key of
STARTS. The start's record is out/TAG.json,
with `first`, the process that the program's others descend from and are
numbered after. The calls are in out/TAG.calls: on a Rach2 kernel built with
count.patch the text of /sys/kernel/debug/callwait, which calls.py reads, and
on Linux the lines of the kernel's own trace of the same calls, on the
monotonic clock, which linux.py reads.
"""
import json
import os
import sys

HERE = "/data/bench/"
sys.path.insert(0, HERE)
os.environ["PATH"] = HERE + "bin:" + os.environ["PATH"]
import start  # noqa: E402  pylint: disable=wrong-import-position

STARTS = {
    "firefox": ["-n", "-t", "Firefox", "firefox"],
    "chromium": ["-n", "-t", "hromium", HERE + "bin/chromium"],
    "code": ["-n", "-s", "8", "code"],
    "idea": ["-n", "-w", "120", "idea"],
    "steam": ["-w", "300", "-s", "8", "-t", "Sign in", "steam"],
    "steam-install": ["-w", "1700", "-s", "8", "-t", "Sign in", "steam"],
}
RECORD = "/sys/kernel/debug/callwait"
TRACE = "/sys/kernel/tracing/"
CALLS = ("rename renameat renameat2 link linkat unlink unlinkat mkdir mkdirat rmdir symlink symlinkat truncate"
         " ftruncate fsync fdatasync sync_file_range sync syncfs openat open creat").split()


def put(path, text):
    """Write a file of the kernel's."""
    with open(path, "w", encoding="ascii") as f:
        f.write(text)


def begin():
    """Start the record of the calls."""
    if os.path.exists(RECORD):
        put(RECORD, "1")
        return
    put(TRACE + "tracing_on", "0")
    put(TRACE + "buffer_size_kb", "65536")
    put(TRACE + "trace_clock", "mono")
    put(TRACE + "events/enable", "0")
    for call in CALLS:
        for side in ("enter", "exit"):
            path = TRACE + "events/syscalls/sys_%s_%s/enable" % (side, call)
            if os.path.exists(path):
                put(path, "1")
    put(TRACE + "events/block/block_rq_issue/enable", "1")
    put(TRACE + "trace", "")
    put(TRACE + "tracing_on", "1")


def end(path):
    """Stop the record and copy it to `path`."""
    source = RECORD
    if os.path.exists(RECORD):
        put(RECORD, "0")
    else:
        put(TRACE + "tracing_on", "0")
        source = TRACE + "trace"
    with open(source, "rb") as f, open(path, "wb") as out:
        while True:
            piece = f.read(1 << 24)
            if not piece:
                break
            out.write(piece)


def main():
    """Make the start that the arguments name."""
    tag, program = sys.argv[1:]
    args = list(STARTS[program])
    os.sync()
    real, first = start.launch, []

    def launch(a, env):
        """start.py's own, with the process it makes noted."""
        p = real(a, env)
        first.append(p.pid)
        return p

    start.launch = launch
    sys.argv = ["start.py"] + args[:-1] + [tag, args[-1]]
    begin()
    try:
        status = start.main()
    finally:
        end(start.OUT + tag + ".calls")
    with open(start.OUT + tag + ".json", encoding="ascii") as f:
        r = json.load(f)
    r["first"] = first[0]
    with open(start.OUT + tag + ".json", "w", encoding="ascii") as f:
        json.dump(r, f)
    return status


if __name__ == "__main__":
    sys.exit(main())
