#!/usr/bin/env python3
"""causes.py: the kernel's seconds of a program's starts by cause, the mean of
every start of a mode, for the records of several kernels side by side.

Usage: causes.py [-s SYMBOLS] PROGRAM MODE=DIRECTORY...

A DIRECTORY holds the records of start-profile/run.sh, whose table.py names the
causes; that table shows the middle start, this one the mean. A record of
run.sh own has no profile and gives the processors' time alone. With -s, the
symbols of the first DIRECTORY's kernel as nm prints them, the samples of that
kernel under no call are listed by the function that they stood in.
"""

import bisect
import glob
import json
import os
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../92-apps/start-profile"))
import table  # noqa: E402  pylint: disable=wrong-import-position


def unit(record):
    """The seconds that one sample stands for."""
    return record["cycles"] / 1.9e9 if isinstance(record.get("cycles"), int) and record["cycles"] else table.TICK


def records(top, program, mode):
    """The records of a mode whose window was drawn."""
    found = []
    for path in sorted(glob.glob("%s/%s-%s[0-9]*.json" % (top, program, mode))):
        with open(path, encoding="ascii") as f:
            found.append(json.load(f))
    return [r for r in found if r["drawn"]]


def row(record):
    """One start's seconds by cause, after its times."""
    cpu, out = record["counts"]["cpu"], {}
    out["= until drawn"] = record["drawn"]
    out["= the processors, busy"] = cpu[0] + cpu[1] + cpu[2] + cpu[5] + cpu[6]
    out["= the programs' own code"] = cpu[0] + cpu[1]
    out["= the kernel"] = cpu[2]
    out["= interrupts, where counted apart"] = cpu[5] + cpu[6]
    for key, count in record["profile"].items():
        name = table.cause(" ".join(key.split()[:2]))
        out[name] = out.get(name, 0) + count * unit(record)
    return out


def under_no_call(found, path):
    """Print where the samples of `found` stood that no call or interrupt has."""
    with open(path, encoding="ascii", errors="replace") as f:
        symbols = sorted((int(w[0], 16), w[2]) for w in map(str.split, f) if len(w) >= 3 and w[1] in "tT")
    where, sums = [at for at, _ in symbols], {}
    for record in found:
        for key, count in record["profile"].items():
            w = key.split()
            if w[0] == "kernel":
                name = symbols[bisect.bisect_right(where, int(w[2], 16)) - 1][1]
                sums[name] = sums.get(name, 0) + count * unit(record) / len(found)
    for name, seconds in sorted(sums.items(), key=lambda x: -x[1])[:8]:
        print("  %6.3f  %s" % (seconds, name))


def main():
    """Print the table."""
    words = sys.argv[1:]
    symbols = words[1] if words[:1] == ["-s"] else ""
    words = words[2:] if symbols else words
    if len(words) < 2:
        sys.exit(__doc__)
    sides = [(records(top, words[0], mode), mode, top) for mode, top in (w.split("=", 1) for w in words[1:])]
    for number, (found, mode, top) in enumerate(sides, 1):
        print("%d: %s, %d starts of %s" % (number, top, len(found), mode))
    sides = [[row(r) for r in found] for found, _, _ in sides if found]
    for name in sorted({n for side in sides for r in side for n in r}, key=lambda n: (n[0] != "=", n)):
        print("%-34s" % name, *("%8.2f" % (sum(r.get(name, 0) for r in side) / len(side)) for side in sides))
    if symbols:
        print("under no call, by function:")
        under_no_call(records(words[1].split("=", 1)[1], words[0], words[1].split("=", 1)[0]), symbols)


if __name__ == "__main__":
    main()
