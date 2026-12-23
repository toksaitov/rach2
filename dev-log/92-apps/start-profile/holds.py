#!/usr/bin/env python3
"""holds.py: every hold of the big lock during a warm start of Steam.

Usage: holds.py run
       holds.py read DIRECTORY

`run` starts Steam on desk.sh's desktop once without a record and then twice
with bkl/trace on, from the start in the first and from 6 s on in the second,
since the trace has room for 524288 rows. It keeps out/holds-N.trace and
bkl/calls as it stood every half second, out/holds-N.calls, beside start.py's
record of the start. `run` runs as root on Rach2.

`read` prints, for the stretch of each start that its trace covers up to the
drawn window, the holds by what took them, longest sum first, with the longest
one, the waits before them and the shares of the holds' lengths; and what
bkl/calls counted over the whole start.
"""

import json
import os
import re
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BKL = "/sys/kernel/debug/bkl/"
STEAM = ["-u", "-w", "600", "-s", "8", "-t", "Sign in"]
HOLD = 4


def put(name, word):
    """Write a word to one of the lock's files."""
    with open(BKL + name, "w", encoding="ascii") as f:
        f.write(word)


def run():
    """The three starts."""
    subprocess.run(["sh", HERE + "/desk.sh", "up"], check=True)
    try:
        subprocess.run([sys.executable, "-B", HERE + "/start.py", *STEAM, "holds-again", "steam"], check=True)
        for part, wait in ((1, 0), (2, 6)):
            put("trace", "clear")
            put("calls", "0")
            begun, tracing, rows = time.monotonic(), False, []
            p = subprocess.Popen([sys.executable, "-B", HERE + "/start.py", *STEAM, "holds-%d" % part, "steam"])
            try:
                while p.poll() is None:
                    if not tracing and time.monotonic() - begun >= wait:
                        put("trace", "start")
                        tracing = True
                    with open(BKL + "calls", encoding="ascii") as f:
                        rows.append("at %.3f\n" % time.monotonic() + f.read())
                    time.sleep(0.5)
            finally:
                put("trace", "stop")
            with open(BKL + "trace", "rb") as f, open(HERE + "/out/holds-%d.trace" % part, "wb") as g:
                g.write(f.read())
            put("trace", "clear")
            with open(HERE + "/out/holds-%d.calls" % part, "w", encoding="ascii") as f:
                f.writelines(rows)
    finally:
        subprocess.run(["sh", HERE + "/desk.sh", "down"], check=False)


def counted(path, begin, end):
    """What bkl/calls counted between two times: name to calls, holds, held and
    waited, in microseconds."""
    first, last, at = {}, {}, 0
    with open(path, encoding="ascii") as f:
        for line in f:
            w = line.split()
            if w[0] == "at":
                at = float(w[1])
                if at > end + 0.5:
                    break
                now = {}
                if at <= begin or not first:
                    first = now
                last = now
            elif len(w) == 7 and w[2].isdigit():
                now[w[0] + " " + w[1]] = [int(w[2]), int(w[4]), int(w[5]), int(w[6])]
    return {k: [x - y for x, y in zip(v, first.get(k, [0] * 4))] for k, v in last.items()}


def read(top):
    """Print the tables."""
    for part in (1, 2):
        with open("%s/holds-%d.json" % (top, part), encoding="ascii") as f:
            r = json.load(f)
        with open("%s/holds-%d.trace" % (top, part), "rb") as f:
            data = f.read()
        _, count, lost, _, b0, a0, n0, b1, a1, n1 = struct.unpack_from("<4I6Q", data)
        begin, end = r["uptime"], r["uptime"] + r["drawn"]
        rate = (n1 - n0) / ((b1 + a1) / 2 - (b0 + a0) / 2)
        kinds, held, until = {}, [], 0
        for i in range(count):
            at, since, waited, _, nr, arg, vector, _, kind = struct.unpack_from("<3QIiIHBB", data, 64 + 40 * i)
            t = (n0 + (at - (b0 + a0) / 2) * rate) / 1e9
            until = max(until, min(t, end))
            if kind != HOLD or not begin <= t <= end:
                continue
            us = (at - since) * rate / 1000
            name = "ioctl %#x" % arg if arg else "syscall %d" % nr if nr >= 0 else "vector %d, %d" % (vector, nr)
            k = kinds.setdefault(name, [0, 0, 0, 0])
            k[0] += 1
            k[1] += us
            k[2] = max(k[2], us)
            k[3] += waited * rate / 1000
            held.append(us)
        since = max(begin, n0 / 1e9)
        span = until - since
        held.sort()
        print("start %d: drawn %.2f s; the trace covers %.2f to %.2f s, %d rows, %d lost" %
              (part, r["drawn"], since - begin, until - begin, count, lost))
        print("holds %d, the lock held %.2f s of %.2f, median %.1f us, 99 of 100 below %.1f us, longest %.1f us" %
              (len(held), sum(held) / 1e6, span, held[len(held) // 2], held[len(held) * 99 // 100], held[-1]))
        for low, high in ((0, 1), (1, 10), (10, 100), (100, 1000), (1000, 1e9)):
            some = [x for x in held if low <= x < high]
            print("  %5d us and more: %7d holds, %.3f s" % (low, len(some), sum(some) / 1e6))
        print("| Taken by | Holds | Held, s | Longest, us | Waited, s |\n|---|---:|---:|---:|---:|")
        for name, k in sorted(kinds.items(), key=lambda x: -x[1][1])[:16]:
            print("| %s | %d | %.3f | %.0f | %.3f |" % (name, k[0], k[1] / 1e6, k[2], k[3] / 1e6))
        rows = counted("%s/holds-%d.calls" % (top, part), begin, end)
        print("bkl/calls over the whole start: held %.2f s, waited %.2f s" %
              (sum(v[2] for k, v in rows.items() if not re.match("ioctl", k)) / 1e6,
               sum(v[3] for k, v in rows.items() if not re.match("ioctl", k)) / 1e6))


if __name__ == "__main__":
    if sys.argv[1:] == ["run"]:
        run()
    elif len(sys.argv) == 3 and sys.argv[1] == "read":
        read(sys.argv[2])
    else:
        sys.exit("usage: holds.py run | read DIRECTORY")
