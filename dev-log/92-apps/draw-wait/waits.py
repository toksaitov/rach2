#!/usr/bin/env python3
"""waits.py: what the compositor waited for in the rounds gaps.py recorded, on a
kernel with trace.py's log lines (task 6804).

Usage: python3 -I dev-log/92-apps/draw-wait/waits.py [-g SECONDS] DIR...

For each round it prints the buffers of 256 pages or more for which labwc and
pattern waited, with the time; how many of labwc's were purged while marked
DONTNEED and how many it freed itself; and the time each program spent in
reclaim before its faults, by the kind of page. With -g it also prints each gap
of SECONDS or more between two pictures, in the kernel's time, with the waits
for buffers and the refusals at the reserve that fall in it.
"""

import re
import sys
from pathlib import Path

AT = r"\[ *([\d.]+)\] "
WAIT = re.compile(AT + r"i915: t6804: (\S+): (\d+) pages, (\d+) ms: (\d+) batches")
LOST = re.compile(r"t6804: (\S+): (purged|freed) (\d+) pages, (\d+) ms after")
FAULTS = re.compile(r"t6804: ([\w-]+)\S*: reclaim before faults: (.*)")
REFUSED = re.compile(AT + r"vm: user page: refused: free frames")


def pictures(path):
    """The client's times of the pictures, by this host's clock."""
    times, doing = [], b""
    for line in path.read_bytes().split(b"\n"):
        m = re.match(rb"([\d.]+) rdp-probe: (\S+)", line)
        if m:
            if doing == b"frame":
                times.append(float(m[1]))
            doing = m[2]
    return times


def show_gaps(state, name, text, least):
    """Each gap of `least` seconds or more with what falls in it."""
    clock = float((state / "clock.txt").read_text())
    waits = [(float(at) - int(ms) / 1000, float(at), who) for at, who, _, ms, _ in WAIT.findall(text)]
    refused = [float(at) for at in REFUSED.findall(text)]
    times = [t - clock for t in pictures(state / f"client-{name}.log")]
    for a, b in zip(times, times[1:]):
        if b - a < least:
            continue
        inside = {}
        for start, end, who in waits:
            if who != "gemforce" and min(b, end) > max(a, start):
                inside[who] = inside.get(who, 0) + min(b, end) - max(a, start)
        print("    gap of %.2f s at %.2f: %s; %d refusals" % (
            b - a, a, ", ".join("%s %.2f s" % w for w in inside.items()) or "no wait for a buffer",
            sum(a <= t <= b for t in refused)))


def show(state, least):
    """The rounds of one directory."""
    for path in sorted(state.glob("dmesg-*.txt")):
        name = "round-" + path.stem[6:]
        text = path.read_text(errors="replace")
        print(f"{state.name} {name}: {max(0, len(pictures(state / f'client-{name}.log')) - 1)} gaps between pictures")
        for who in ("labwc", "pattern"):
            ms = [int(m) for _, w, n, m, _ in WAIT.findall(text) if w == who and int(n) >= 256]
            print("  %s: %d new buffers, %.1f s, the longest %d ms" % (who, len(ms), sum(ms) / 1000, max(ms or [0])))
        lost = [(how, int(age)) for _, how, n, age in LOST.findall(text) if int(n) >= 1024]
        purged = [age for how, age in lost if how == "purged"]
        print("  buffers of 1024 pages or more: %d purged, %d of them within 1 s of the mark; %d freed" % (
            len(purged), sum(age < 1000 for age in purged), len(lost) - len(purged)))
        spent = {}
        for who, rest in FAULTS.findall(text):
            for kind, n, ms in re.findall(r"(\w+) (\d+), (\d+) ms", rest):
                old = spent.setdefault(who, {}).get(kind, (0, 0))
                spent[who][kind] = old[0] + int(n), old[1] + int(ms)
        for who, kinds in sorted(spent.items()):
            print("  %s before faults: %s" % (who, "; ".join(
                "%s %d times, %.1f s" % (k, n, ms / 1000) for k, (n, ms) in kinds.items() if n)))
        if least:
            show_gaps(state, name, text, least)


def main(args):
    least = 0.0
    if args[:1] == ["-g"] and len(args) > 1:
        least, args = float(args[1]), args[2:]
    if not args:
        print(__doc__, file=sys.stderr)
        return 2
    for name in args:
        show(Path(name), least)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
