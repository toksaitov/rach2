#!/usr/bin/env python3
"""hostprobe.py: note, twice a second, how late the host woke this probe and
what each thread of the boot loop's QEMU did since the last note.

Usage: hostprobe.py STATE OUT

STATE is the machine's directory, whose `pid` names the running QEMU; OUT
gets a line for each note:

    TIME late SECONDS PID THREAD:STATE:TICKS ...

TIME is the host's clock, SECONDS how much later than 0.5 s the probe woke,
and each THREAD of QEMU, `CPU 0/KVM` and the like with spaces as `_`, has its
state and the clock ticks, user and system, it ran since the note before.
A vCPU thread that runs has ticks; one that the host keeps waiting has the
state R and none; one whose guest has nothing to do has the state S.
"""

import os
import sys
import time


def threads(pid):
    """The ticks of each thread of process `pid`, by thread id."""
    seen = {}
    try:
        tids = os.listdir(f"/proc/{pid}/task")
    except OSError:
        return seen
    for tid in tids:
        try:
            with open(f"/proc/{pid}/task/{tid}/stat") as f:
                s = f.read()
        except OSError:
            continue
        comm = s[s.index("(") + 1:s.rindex(")")].replace(" ", "_")
        rest = s[s.rindex(")") + 2:].split()
        seen[tid] = (comm, rest[0], int(rest[11]) + int(rest[12]))
    return seen


def main():
    if len(sys.argv) != 3:
        sys.stderr.write("usage: hostprobe.py STATE OUT\n")
        return 2
    state, path = sys.argv[1], sys.argv[2]
    before = {}
    last = time.monotonic()
    with open(path, "a", buffering=1) as out:
        while True:
            time.sleep(0.5)
            now = time.monotonic()
            late = now - last - 0.5
            last = now
            try:
                with open(os.path.join(state, "pid")) as f:
                    pid = f.read().strip()
            except OSError:
                pid = ""
            seen = threads(pid) if pid else {}
            words = []
            for tid, (comm, st, ticks) in sorted(seen.items()):
                if tid in before:
                    words.append(f"{comm}:{st}:{ticks - before[tid][2]}")
            before = seen
            out.write(f"{time.time():.3f} late {late:.3f} {pid or '-'} "
                      + " ".join(words) + "\n")


if __name__ == "__main__":
    sys.exit(main())
