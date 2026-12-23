#!/usr/bin/env python3
"""Follow the changes of names through one warm Steam start on Rach2.

Run with the start-profile scripts in /data/bench, as root. Every tenth of a
second read the cumulative native-number call counts of the machine. The
large bursts are from pressure-vessel, a 64-bit process. Keep the raw wait
samples and each kind of name change through the start and its shutdown.
Use TAG.changes with TAG.json's uptime and drawn fields.
"""
import shutil
import sys
import threading
import time

import start

CALLS = ((84, 87, 263), (86, 265), (83, 258), (88, 266))


def sample(path, stop):
    """Write real seconds on the guest clock and cumulative call counts."""
    with open(path, "w", encoding="ascii") as out:
        print("monotonic removals links mkdirs symlinks", file=out)
        while not stop.is_set():
            counts = {}
            for line in start.text(start.BKL + "calls").splitlines():
                words = line.split()
                if len(words) >= 3 and words[0] == "syscall":
                    counts[int(words[1])] = int(words[2])
            print("%.6f" % time.monotonic(), *(sum(counts.get(n, 0) for n in group) for group in CALLS), file=out)
            out.flush()
            stop.wait(0.1)


def main():
    """Measure a start with both the wait and the name-change samplers."""
    tag = sys.argv[1]
    waits = start.waits

    def keep(path, end):
        """Retain the raw wait samples for comparison with the counts."""
        shutil.copyfile(path, path + ".raw")
        return waits(path, end)

    start.waits = keep
    stop = threading.Event()
    worker = threading.Thread(target=sample, args=(start.OUT + tag + ".changes", stop))
    worker.start()
    sys.argv = ["start.py", "-x", "-w", "60", "-s", "8", "-t", "Sign in", tag, "steam"]
    try:
        return start.main()
    finally:
        stop.set()
        worker.join()


if __name__ == "__main__":
    sys.exit(main())
