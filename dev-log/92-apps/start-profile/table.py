#!/usr/bin/env python3
"""table.py: say where the time of the starts goes, from start.py's records.

Usage: table.py [-m MODE]... [-s SYMBOLS] [DIRECTORY]

DIRECTORY holds the records PROGRAM-MODE*.json, out without it. Each MODE,
`cold` and `warm` without one, gives a program one column: its only start or,
of several, the one whose drawn window is the middle one; with `install` Steam's
column ends at the end of its update's installation. The first table has
the seconds of the whole machine up to the drawn window: the processors' time
of the program, the kernel's part of it by cause, and the waits. Linux with
IRQ_TIME_ACCOUNTING counts the time of the interrupts apart; on Rach2 it is
in the time of whatever they interrupted, and bkl/tick has the timer's. The
causes
are the profile's samples, one for each 4 ms of kernel time, in the order of
their sum over all columns. The second has the waits for the big lock by the
entry that waited, and the third what each cause did. The fourth has the calls
that change a name or save a file: how many, their time from entry to return
over all threads, which the kernel counts only with `rach2.cycleaccount` on its
line, and how much of it they neither ran nor waited for the big lock, which
is the wait for the disk and for a lock whose holder waits for it. A call of a
32-bit program counts there under its own number. The lines after the tables
give the longest hold of the big lock among those of 16 ms or more, and with
SYMBOLS, what `nm -n` prints of the kernel, its path and for each column the
paths that took the most kernel time. For a start that start.py -u followed,
each run of more than 100 removed names is given, from its first name to its
last to a tenth of a second.
"""

import bisect
import glob
import json
import os
import sys

PROGRAMS = ("firefox", "chromium", "code", "steam", "idea", "blender")
TICK = 0.004
CALLS = {
    "read, write": (0, 1, 5, 8, 17, 18, 19, 20, 40, 275, 295, 296, 326, 327, 328),
    "ioctl": (16,),
    "names: open, stat, access, close": (2, 3, 4, 6, 21, 79, 89, 217, 257, 262, 267, 269, 332, 436, 437, 439),
    "rename, unlink, make a name": (82, 83, 84, 86, 87, 88, 133, 258, 263, 264, 265, 266, 316),
    "fork, exec, exit": (56, 57, 58, 59, 60, 61, 231, 247, 322, 435),
    "sockets": tuple(range(41, 56)) + (288, 299, 307),
    "poll, epoll, select": (7, 23, 213, 232, 233, 270, 271, 281, 291, 441),
    "futex": (202, 230, 449),
    "fsync": (26, 74, 75, 162, 277, 306),
    "mmap, mprotect, munmap, madvise": (9, 10, 11, 12, 25, 28),
    "mounts": (155, 161, 165, 166, 272, 308, 428, 429, 430, 431, 432, 442),
}
SAVES = {
    "rename": (82, 264, 316),
    "unlink, rmdir": (84, 87, 263),
    "mkdir, link, symlink": (83, 86, 88, 258, 265, 266),
    "truncate": (76, 77),
    "fsync and its kin": (26, 74, 75, 162, 277, 306),
}
CAUSE = {"syscall %d" % n: name for name, calls in CALLS.items() for n in calls}


def unit(r):
    """The seconds that one sample of a record's profile stands for: a tick, or
    for start.py -i its cycles at the LENOVO's rate, 1.9 GHz."""
    return r["cycles"] / 1.9e9 if r.get("cycles") else TICK


def cause(entry):
    """The cause that an entry of the kernel counts to."""
    if entry in CAUSE:
        return CAUSE[entry]
    kind, _, number = entry.partition(" ")
    if entry == "vector 14":
        return "page faults"
    return {"ioctl": "ioctl", "syscall": "other calls", "vector": "interrupts", "take": "other calls",
            "irq": "interrupts", "idle": "the idle loop",
            "slept": cause("syscall " + number) if kind == "slept" else ""}.get(kind, "kernel threads")


def add(row, name, value):
    """Add to one cell."""
    row[name] = row.get(name, 0) + value


def load(top, program, mode):
    """The record that stands for a program's starts of a mode."""
    rows = []
    for path in glob.glob("%s/%s-%s*.json" % (top, program, mode)):
        with open(path, encoding="ascii") as f:
            rows.append(json.load(f))
    rows = sorted((r for r in rows if r["drawn"]), key=lambda r: r["drawn"])
    return rows[(len(rows) - 1) // 2] if rows else None


def split(r):
    """A record's seconds by row."""
    n = r["counts"]
    cpu = n["cpu"]
    desk, own = n.get("desk") or [0, 0], n.get("self") or [0, 0]
    kernel, lock, work = {}, {}, {}
    for key, count in r["profile"].items():
        add(kernel, cause(" ".join(key.split()[:2])), count * unit(r))
    for entry, count in n.get("calls", {}).items():
        if entry.split()[0] == "ioctl":  # counted by its number, syscall 16
            continue
        if entry != "take 1":  # the `slept` lines divide it
            add(lock, cause(entry), count[4] / 1e6)
        if entry.split()[0] in ("syscall", "vector"):
            add(work, cause(entry), count[0])
    for kind, count in n.get("locks", {}).items():
        add(work, "waits for a lock: " + kind, count)
    save = {}
    for name, calls in SAVES.items():
        counts = [c for c in (n.get("calls", {}).get("syscall %d" % x) for x in calls) if c]
        slept = [c for c in (n.get("calls", {}).get("slept %d" % x) for x in calls) if c]
        ran = sum(v for k, v in r["profile"].items() if k.split()[0] == "syscall" and int(k.split()[1]) in calls) * unit(r)
        wall = sum(c[1] for c in counts) / 1e6
        save[name + ": calls"] = sum(c[0] for c in counts)
        save[name + ": s"] = wall
        save[name + ": s asleep"] = max(0, wall - ran - sum(c[4] for c in counts + slept) / 1e6)
        save[name + ": s asleep, sampled"] = sum(v for k, v in r.get("waits", {}).get("all", {}).items()
                                                 if k.startswith("D") and k.rpartition("/")[2] in map(str, calls))
    psi, waits = n.get("psi", {}), r.get("waits", {})
    asleep = sum(v for k, v in waits.get("all", {}).items() if k.startswith("D"))
    top = {
        "window": r["window"], "drawn": r["drawn"],
        "user": cpu[0] + cpu[1] - desk[0] - own[0], "kernel": cpu[2] - desk[1] - own[1],
        "interrupts, where they are counted apart": cpu[5] + cpu[6], "idle": cpu[3] + cpu[4],
        "the timer's interrupts, by bkl/tick": (n.get("tick", {}).get("interrupt") or [0, 0])[1] / 1e6,
        "watching": sum(desk) + sum(own),
        "disk, nothing of it ran": psi.get("io full", 0), "disk, some of it waited": psi.get("io some", 0),
        "a processor, some of it waited": psi.get("cpu some", 0),
        "big lock, all threads": sum(lock.values()),
        "locks and others' reads, all threads": max(0, asleep - waits.get("disk", 0)),
        "MiB read": n["disk"][1] / 2048 if n.get("disk") else 0,
        "requests": n["disk"][0] if n.get("disk") else 0,
        "minor faults": sum(p["minor"] for p in r["processes"]),
        "sampled": sum(kernel.values()),
    }
    return top, kernel, lock, work, save


def removed(r):
    """The runs of names removed in a start, none of which pauses for half a
    second: the seconds of the start at which each begins and ends, and how
    many names it has."""
    names, runs = r.get("waits", {}).get("names", []), []
    for (t0, n0, *_), (t1, n1, *_) in zip(names, names[1:]):
        if n1 - n0 < 3 or t1 < r["uptime"]:
            continue
        if runs and t0 - runs[-1][1] < 0.5:
            runs[-1][1:] = [t1, runs[-1][2] + n1 - n0]
        else:
            runs.append([t0, t1, n1 - n0])
    return [(a - r["uptime"], b - r["uptime"], n) for a, b, n in runs if n > 100]


def paths(name, r, symbols):
    """Print the longest hold of a column's start and its dearest paths."""
    where = [a for a, _ in symbols]

    def named(at):
        """The functions of addresses, the innermost first."""
        found = [bisect.bisect_right(where, int(a, 16)) - 1 for a in at if int(a, 16)]
        return " < ".join(symbols[i][1] for i in found if i >= 0) if symbols else " ".join(at)

    held = r.get("long")
    if held:
        print("* %s: %d holds of 16 ms or more, the longest %.0f ms, %s in %s: %s"
              % (name, held["holds"], held["ms"], held["name"], cause(held["entry"].replace("128 ", "syscall ")
                 if held["entry"].startswith("128") else "vector " + held["entry"].split()[0]), named(held["at"])))
    else:
        print("* %s: no hold of 16 ms" % name)
    dear = {}
    for key, count in r["profile"].items():
        w = key.split()
        add(dear, (cause(" ".join(w[:2])), named(w[2:])), count)
    for (what, at), count in sorted(dear.items(), key=lambda x: -x[1])[:10 if symbols else 0]:
        print("  * %.3f s %s: %s" % (count * unit(r), what, at))
    spins = {}
    for at, (_, cycles, _) in r.get("spins", {}).items():
        add(spins, named(at.split()), cycles)
        add(spins, "all", cycles)
    for at, cycles in sorted(spins.items(), key=lambda x: -x[1])[:12 if symbols else 0]:
        print("  * %.3f s waiting for a spinlock: %s" % (cycles / 1.9e9, at))


def show(title, head, rows, form):
    """Print one Markdown table."""
    print("\n%s\n\n| | %s |\n|---|%s" % (title, " | ".join(head), "---:|" * len(head)))
    for name, cells in rows:
        print("| %s | %s |" % (name, " | ".join(form(c) if c is not None else "" for c in cells)))


def main(args):
    """Print the tables of the directory that `args` name."""
    modes = [args[i + 1] for i, a in enumerate(args[:-1]) if a == "-m"] or ["cold", "warm"]
    symbols = []
    for i, a in enumerate(args[:-1]):
        if a == "-s":
            with open(args[i + 1], encoding="ascii") as f:
                symbols = [(int(w[0], 16), w[2]) for w in map(str.split, f) if len(w) == 3 and w[1] in "tTwW"]
    names = [a for i, a in enumerate(args) if a not in ("-m", "-s") and (i == 0 or args[i - 1] not in ("-m", "-s"))]
    top = names[0] if names else os.path.join(os.path.dirname(os.path.abspath(__file__)), "out")
    columns = [(p, m, load(top, p, m)) for p in PROGRAMS for m in modes]
    records = [(p + ", " + m, r) for p, m, r in columns if r]
    columns = [(name, split(r)) for name, r in records]
    if not columns:
        print("table: no records in " + top, file=sys.stderr)
        return 1
    head = [name for name, _ in columns]
    parts = [c for _, c in columns]

    def ordered(at):
        """The causes of one part, those of the greatest sum first."""
        total = {}
        for c in parts:
            for name, value in c[at].items():
                add(total, name, value)
        return sorted((n for n in total if total[n]), key=lambda n: -total[n])

    def rows(at, names, prefix=""):
        """The rows `names` of one part."""
        return [(prefix + name, [c[at].get(name) for c in parts]) for name in names]

    def seconds(value):
        """Seconds with two decimals."""
        return "%.2f" % value

    print("Seconds up to the drawn window.")
    show("**Time**", head,
         rows(0, ("window", "drawn")) + rows(0, ("user", "kernel", "interrupts, where they are counted apart", "the timer's interrupts, by bkl/tick", "idle"),
                "processors: ")
         + rows(1, ordered(1), "kernel: ")
         + rows(0, ("disk, nothing of it ran", "disk, some of it waited", "a processor, some of it waited",
                    "big lock, all threads", "locks and others' reads, all threads"), "wait: ")
         + rows(0, ("sampled", "watching")), seconds)
    show("**Waits for the big lock, by who waited**", head, rows(2, ordered(2)), seconds)
    show("**Counts**", head, rows(0, ("requests", "MiB read", "minor faults")) + rows(3, ordered(3)),
         lambda v: "%d" % v)
    pmu = [r["counts"].get("pmu", {}) for _, r in records]
    if any(pmu):
        show("**The processors' own counters, millions**", head,
             [(name, [c.get(name) for c in pmu]) for name in dict.fromkeys(n for c in pmu for n in c)],
             lambda v: "%.3f" % (v / 1e6))
    if ordered(4):
        show("**Calls that change a name or save a file**", head, rows(4, list(parts[0][4])),
             lambda v: "%d" % v if isinstance(v, int) else "%.2f" % v)
    for name, r in records:
        for begin, end, n in removed(r):
            print("\n%s: %d names removed from %.1f s to %.1f s, %.1f s or %.0f%% of the time to the window"
                  % (name, n, begin, end, end - begin, 100 * (end - begin) / r["window"]))
    print("\n**The longest holds of the big lock**\n")
    for name, r in records:
        paths(name, r, symbols)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
