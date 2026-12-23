#!/usr/bin/env python3
"""waits.py OUT [NAME...]: the figures of a run of turns.py, a column a guest.

The logins are split by when they began: before the first write to swap, and
from it on. The logins of one round share the testing host's load, so each pair
of guests is judged by whole rounds: the chance that the rounds' medians with
memory short, dealt to the two by chance, would have means as far apart. A pair of figures a second is
before the first write and from it on. On a kernel with trace.patch
the reads' whole waits at the port and the waits of each of a login's processes
follow, medians in ms before the first write to swap and from it on: its life, its processor
time, its wait for a processor, for the disk, for sleeping locks, in reclaim and
its throttle, and for the big lock."""

import collections, glob, re, statistics, sys
from itertools import combinations

out = sys.argv[1]
with open(f"{out}/logins") as f:
    logins = [l.split() for l in f]
names = sys.argv[2:] or list(dict.fromkeys(l[0] for l in logins))
LOGIN = "sshd-auth", "sshd-session", "bash", "unix_chkpwd"
EXIT = re.compile(r"\[\s*([\d.]+)\] dbg: exit: \d+ (\S+) life (\d+) cpu (\d+) rq (\d+) io (\d+)/(\d+) q \d+ take \d+ "
                  r"lock \d+/(\d+) recl \d+/(\d+) thr \d+/(\d+) swr (\d+)/(\d+) bkl (\d+) maj (\d+)")
PORT = re.compile(r"\[\s*([\d.]+)\] dbg: port (\w+): (\d+) in (\d+) ms, (\d+) KiB; queued mean (\d+) max (\d+) us; "
                  r"service mean (\d+) max (\d+) us.*over 2, 5, 10 ms: (\d+) (\d+) (\d+)")


def at(t, q):
    return sorted(t)[max(0, -(-len(t) * q // 100) - 1)] if t else 0


def dealt(a, b):
    """The chance that dealing the rounds' figures anew parts the means as far."""
    every, far = a + b, abs(statistics.mean(a) - statistics.mean(b)) - 1e-9
    deals = [sum(c) for c in combinations(every, len(a))]
    return sum(abs(x / len(a) - (sum(every) - x) / len(b)) >= far for x in deals) / len(deals)


early, late, middles, table = {}, {}, {}, collections.OrderedDict()


def put(row, value):
    table.setdefault(row, []).append(value)


procs = {}
for name in names:
    early[name], late[name], sums, quiet, seconds, calm, used, ports = [], [], collections.Counter(), collections.Counter(), 0, 0, 0, {}
    procs[name] = collections.defaultdict(list)
    for path in sorted(glob.glob(f"{out}/{name}.*.stat")):
        number, ticks, begun, first = path.split(".")[-2], [], None, None
        with open(path) as f:
            for l in f:
                w = l.split()
                if l.startswith("kswapd "):
                    ticks.append(int(w[1]) + int(w[2]))
                if not l.startswith("up "):
                    continue
                row = dict(zip(w[::2], map(float, w[1::2])))
                begun = begun or row["up"]
                if row.get("pswpout") and first is None:
                    first = row["up"]
                if first is not None:
                    seconds += 1
                    sums.update({k: v for k, v in row.items() if k != "up"})
                else:
                    calm += 1
                    quiet.update({k: v for k, v in row.items() if k != "up"})
        used += ticks[-1] - ticks[0] if len(ticks) > 1 else 0
        mine = [(float(l[2]), float(l[3])) for l in logins if l[0] == name and l[1] == number]
        for t, took in mine:
            (late if first is not None and begun + t - mine[0][0] + took > first else early)[name].append(took)
        now = [took for t, took in mine if first is not None and begun + t - mine[0][0] + took > first]
        if now:
            middles.setdefault(name, []).append(statistics.median(now))
        with open(f"{out}/{name}.{number}.log", errors="replace") as f:
            for l in f:
                p, e = PORT.search(l), EXIT.search(l)
                if p and first is not None and float(p[1]) > first + 2:
                    k = ports.setdefault(p[2], collections.Counter())
                    n = int(p[3])
                    k.update(n=n, ms=int(p[4]), kib=int(p[5]), wait=n * (int(p[6]) + int(p[8])), queued=n * int(p[6]),
                             o2=int(p[10]), o5=int(p[11]), o10=int(p[12]))
                    k["most"] = max(k["most"], int(p[7]) + int(p[9]))
                if e and first is not None:
                    v = list(map(int, (e[3], e[4], e[5], e[7], e[8], int(e[9]) + int(e[10]), e[13], e[6], e[14])))
                    procs[name][e[2], float(e[1]) > first].append(v)
    for part, t in ("before", early[name]), ("short", late[name]):
        put(f"{part}: logins", len(t))
        for q in 50, 90, 99, 100:
            put(f"{part}: {'longest' if q == 100 else f'{q}%'}, s", f"{at(t, q):.2f}")
        put(f"{part}: over 1, 2, 3 s", " ".join(str(sum(x > b for x in t)) for b in (1, 2, 3)))
    s = max(seconds, 1)
    put("kswapd, 1/100 s a second", f"{used / s:.1f}")
    for k in "pswpout", "pswpin", "zswpout", "pgmajfault", "ctxt":
        put(f"{k} a second", f"{sums[k] / s:.0f}")
    c = max(calm, 1)
    put("big lock waits, ms a second", f"{quiet['bkl_wait_us'] / c / 1e3:.0f}, {sums['bkl_wait_us'] / s / 1e3:.0f}")
    put("system, 1/100 s a second", f"{quiet['cpu.system'] / c:.0f}, {sums['cpu.system'] / s:.0f}")
    put("tasks ready", f"{quiet['ready'] / c:.0f}, {sums['ready'] / s:.0f}")
    held = [l.split() for path in glob.glob(f"{out}/{name}.*.disk") for l in open(path) if " writes 0 " not in l]
    n = sum(int(w[2]) for w in held)
    put("drive: a read behind writes, mean, ms", f"{sum(int(w[9]) for w in held) / max(n, 1) / 1e3:.2f}")
    for k, what in ("fr", "file reads"), ("sr", "swap reads"), ("sw", "swap writes"):
        p = ports.get(k, collections.Counter())
        n, ms = max(p["n"], 1), max(p["ms"], 1)
        put(f"{what} a second, KiB each", f"{p['n'] * 1000 / ms:.0f}, {p['kib'] / n:.0f}")
        put(f"{what}: wait mean, most, ms", f"{p['wait'] / n / 1e3:.2f}, {p['most'] / 1e3:.1f}")
        put(f"{what}: of it in the driver's queue", f"{p['queued'] / n / 1e3:.2f}")
        put(f"{what}: over 2, 5, 10 ms, %", " ".join(f"{100 * p[o] / n:.1f}" for o in ("o2", "o5", "o10")))
print(f"{'':36}" + "".join(f"{n:>18}" for n in names))
for row, values in table.items():
    print(f"{row:36}" + "".join(f"{v:>18}" for v in values))
for name in names:
    print(f"{name}: the rounds' medians with memory short: " + " ".join(f"{m:.2f}" for m in middles.get(name, [])))
for i, a in enumerate(names):
    for b in names[i + 1:]:
        if a in middles and b in middles:
            print(f"{a} and {b}: chance by the rounds {dealt(middles[a], middles[b]):.2f}")
for name in names:
    v = [x for (kind, part), rows in procs[name].items() if part and kind in LOGIN for x in rows]
    read = [x for x in v if x[7]]
    print(f"{name}: with memory short, of {len(v)} processes of logins {len(read)} had waited for the disk, "
          f"the longest {max((x[3] for x in read), default=0)} ms in all")
print("process: n; life cpu ready disk locks reclaim big-lock; waits for the disk, major faults")
for kind in LOGIN:
    for name in names:
        for part in False, True:
            v = procs[name][kind, part]
            if v:
                m = [statistics.median(c) for c in zip(*v)]
                print(f"{kind:13}{name:>8} {'short ' if part else 'before'} {len(v):4}; " +
                      " ".join(f"{x:5.0f}" for x in m[:7]) + f"; {m[7]:.0f}, {m[8]:.0f}")
print("the kernel's threads, 1/100 s of processor a round")
for name in names:
    used = collections.Counter()
    for path in glob.glob(f"{out}/{name}.*.stat"):
        with open(path) as f:
            rows, seen = [l.split() for l in f if l.startswith("thread ")], {}
        for _, comm, ticks in rows:
            seen.setdefault(comm, []).append(int(ticks))
        used.update({c: v[-1] - v[0] for c, v in seen.items() if len(v) == 2})
    rounds = max(1, len(glob.glob(f"{out}/{name}.*.stat")))
    if used:
        print(f"{name:>8} " + ", ".join(f"{c} {t / rounds:.0f}" for c, t in used.most_common(6)))
