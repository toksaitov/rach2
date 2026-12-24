#!/usr/bin/env python3
"""line.py: lay one start out second by second, from a record of start.py -u.

Usage: line.py [-a TENTHS] RECORD

For each second up to the window, or each TENTHS tenths of one, it prints the
processors' time of the program's processes, user and kernel, those of the
most first, with what the main thread of each waited for; the time of
processes that began and ended unseen, under the parent that waited for them;
the names made and removed; and, by the second alone, the kernel's time by
cause, the waits for the big lock and for the disk. Then come each process's
life, its parent and its command, and the runs of names made and removed.
"""

import json
import sys

import table

HZ = 100


def life(line, t0):
    """Each process's first and last time in the start, parent and command."""
    out = {}
    for tick in line:
        for pid, row in tick["cpu"].items():
            p = out.setdefault(pid, {"from": tick["at"] - t0, "parent": str(row[0]), "commands": []})
            p["to"] = tick["at"] - t0
            p["last"] = row
            if row[5] and row[5] not in p["commands"]:
                p["commands"].append(row[5])
    return out


def used(a, b):
    """The ticks that each process ran between two samples, user and system,
    with what its ended children ran beyond what was seen of them."""
    out = {}
    for pid, row in b["cpu"].items():
        was = a["cpu"].get(pid, [0] * 5)
        ran = [row[1] - was[1], row[2] - was[2]]
        gone = [r for p, r in a["cpu"].items() if str(r[0]) == pid and p not in b["cpu"]]
        kids = [max(0, row[n + 2] - was[n + 2] - sum(r[n] + r[n + 2] for r in gone)) for n in (1, 2)]
        if any(ran) and min(ran) >= 0:
            out[pid] = ran
        if any(kids):
            out["children of " + pid] = kids
    return out


def main(args):
    """Print the layout of the record that `args` name."""
    step = 10
    if args[:1] == ["-a"]:
        step, args = int(args[1]), args[2:]
    with open(args[0], encoding="ascii") as f:
        r = json.load(f)
    t0, line = r["uptime"], r["waits"]["line"]
    lives = life(line, t0)
    names = {at: (gone, made) for at, gone, made in r["waits"]["names"]}
    line = [x for x in line if x["at"] >= t0 - 0.2]
    begin = 0
    print("window %.1f s, drawn %.1f s, %s" % (r["window"], r["drawn"], r["tops"]))
    while begin < len(line) - 1 and line[begin]["at"] - t0 < r["window"]:
        ticks = line[begin:begin + step + 1]
        begin += step
        total, states = {}, {}
        for a, b in zip(ticks, ticks[1:]):
            for pid, ran in used(a, b).items():
                total[pid] = [x + y for x, y in zip(total.get(pid, [0, 0]), ran)]
            for pid, row in b["main"].items():
                for state, n in row.items():
                    states.setdefault(pid, {})[state] = states.get(pid, {}).get(state, 0) + n
        wall = ticks[-1]["at"] - ticks[0]["at"]
        gone, made = (names[ticks[-1]["at"]][n] - names[ticks[0]["at"]][n] for n in (0, 1))
        cpu = ticks[-1].get("usage", 0) - ticks[0].get("usage", 0)
        print("\n%.1f to %.1f s: %.2f s of processors in %.2f s; names removed %d, made %d"
              % (ticks[0]["at"] - t0, ticks[-1]["at"] - t0, cpu, wall, gone, made))
        for pid, (user, system) in sorted(total.items(), key=lambda x: -sum(x[1])):
            if user + system < max(2, step // 2):
                continue
            p = lives[pid.split()[-1]]
            most = sorted(states.get(pid, {}).items(), key=lambda x: -x[1])[:4]
            print("  %5.2f user %5.2f kernel  %s %s  [%s]" % (user / HZ, system / HZ, pid, p["commands"][-1][:90] if p["commands"] else "",
                                                             ", ".join("%s %.2f" % (s, n / 100) for s, n in most)))
    if step == 10:
        for s in r.get("seconds", []):
            by, lock = {}, 0
            for entry, n in s.get("profile", {}).items():
                table.add(by, table.cause(entry), n * table.TICK)
            for entry, c in s.get("calls", {}).items():
                lock += c[4] / 1e6 if entry != "take 1" and not entry.startswith("ioctl") else 0
            psi = s.get("psi", {})
            print("\nto %.1f s: big lock %.2f, disk %.2f, %s" % (s["t"] - t0, lock, psi.get("io some", 0), ", ".join(
                "%s %.2f" % x for x in sorted(by.items(), key=lambda x: -x[1])[:7])))
    print()
    for pid, p in sorted(lives.items(), key=lambda x: x[1]["from"]):
        row = p["last"]
        if p["to"] - p["from"] > 0.3 or row[1] + row[2] > 5:
            print("%5.1f to %5.1f s  %s of %s: %.2f user %.2f kernel  %s" % (p["from"], p["to"], pid, p["parent"], row[1] / HZ, row[2] / HZ, " | ".join(c[:110] for c in p["commands"][-3:])))
    for n, what in ((1, "removed"), (2, "made")):
        rows = dict(r["waits"], names=[(x[0], x[n]) for x in r["waits"]["names"]])
        for a, b, count in table.removed(dict(r, waits=rows)):
            print("%d names %s from %.1f to %.1f s" % (count, what, a, b))
    return 0


if __name__ == "__main__":
    sys.dont_write_bytecode = True
    sys.exit(main(sys.argv[1:]))
