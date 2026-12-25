#!/usr/bin/env python3
"""start.py: time one start of a program on desk.sh's desktop, from the command
to its drawn window, and say what the machine did meanwhile.

Usage: start.py [-n] [-k | -i] [-x] [-u] [-c] [-w SECONDS] [-s SECONDS] [-m SECONDS] [-t REGEX]
                [-p SET] TAG COMMAND

-n  shut the network: the program has the loopback alone
-k  profile the kernel, on Rach2 by debugfs's profile and on Linux by kprof
-i  profile the kernel by the interrupt of a counter that runs out each
    million cycles of the kernel, which code with interrupts off does not
    hold back: on Linux by kprof, on Rach2 by a test kernel with bkl/nmi,
    which counts the waits for each spinlock too, as it does with -p
-x  sample what the program's threads wait on, by waits
-u  with -x on Rach2, follow the start: the names removed and made and each
    process's time every 0.1 s, and with -k the counts of each second, which
    line.py prints
-c  count what the processors do in the programs' own code and in the kernel,
    by cycles, which own.py prints
-w  how long to wait for the window, 90 s without it
-s  the picture is the last once it stood still this long, 5 s without it
-m  how long to watch the picture at most, 60 s without it
-t  the title or the application id that the window must match
-p  count SET, `run`, `walk` or `miss` of EVENTS, by the processors' own
    counters, which only the LENOVO's kind of processor has as named there

The window is the first toplevel that matches. It is drawn at the first
picture of which nine tenths are the last one's. Every count ends there. The
start's record goes to out/TAG.json, its last picture to out/TAG.png and what
the program printed to out/TAG.log. table.py reads the records.

Runs as root on Rach2 and on Linux, which has no counts of the big lock.
"""

import argparse
import json
import os
import re
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.dont_write_bytecode = True
import zoom  # noqa: E402  pylint: disable=wrong-import-position

UID, GID, USER, HOME = 1622, 100, "startbench", "/home/startbench"
RUN = "/run/start6858"
OUT = HERE + "/out/"
GROUP = "/sys/fs/cgroup/start6858/"
# Rach2's counts, in a directory of their own while the kernel had its big lock.
BKL = "/sys/kernel/debug/bkl/" if os.path.isdir("/sys/kernel/debug/bkl") else "/sys/kernel/debug/"
HZ = os.sysconf("SC_CLK_TCK")
CYCLES = 1000000  # of the kernel's from one sample of -i to the next

# The sets of -p: four events of a Haswell processor each, one for each
# general counter that a thread has beside its sibling. An event has its name
# here, its umask and code as tools/perf/pmu-events/arch/x86/haswell of Linux
# 6.18 gives them, and the mode it counts in: 1 the programs', 2 the kernel's.
EVENTS = {
    "run": (("cycles, program", 0x003c, 1), ("instructions, program", 0x00c0, 1),
            ("cycles, kernel", 0x003c, 2), ("instructions, kernel", 0x00c0, 2)),
    "walk": (("cycles of walks for loads, program", 0x1008, 1), ("cycles of walks for stores, program", 0x1049, 1),
             ("cycles of walks for code, program", 0x1085, 1),
             ("100 MHz ticks beside an idle sibling, program", 0x023c, 1)),
    "miss": (("misses of the second cache, program", 0x3f24, 1), ("misses of the last cache, program", 0x412e, 1),
             ("misses of the first cache for code, program", 0x0280, 1), ("mispredicted branches, program", 0x00c5, 1)),
}
# What every set counts besides: the cycles at the rate without turbo and at
# the rate of the moment, of which the quotient is the rate, and the
# interrupts of the firmware.
ALWAYS = (("cycles at the nominal rate", 0xe7), ("cycles at the real rate", 0xe8), ("firmware interrupts", 0x34))
SELECT, COUNT, CONTROL = 0x186, 0xc1, 0x38f


class Pmu:
    """The processors' general counters with a set of EVENTS, without their
    interrupt. Rach2's lockup detector holds a fixed counter, which stays on;
    Linux uses the general ones only for perf."""

    def __init__(self, name):
        if not re.search(r"^model\s*: 69$", text("/proc/cpuinfo"), re.M):
            sys.exit("start: -p: the events are those of processor model 69")
        self.events = EVENTS[name]
        self.cpus = [os.open("/dev/cpu/%d/msr" % n, os.O_RDWR) for n in range(os.cpu_count())]
        self.kept = [self.get(cpu, CONTROL) for cpu in self.cpus]
        for cpu, kept in zip(self.cpus, self.kept):
            for n, (_, event, mode) in enumerate(self.events):
                self.put(cpu, SELECT + n, 0)
                self.put(cpu, COUNT + n, 0)
                self.put(cpu, SELECT + n, event | mode << 16 | 1 << 22)
            self.put(cpu, CONTROL, kept | 0xf)

    @staticmethod
    def get(cpu, register):
        """A register of a processor."""
        return int.from_bytes(os.pread(cpu, 8, register), "little")

    @staticmethod
    def put(cpu, register, value):
        """Set a register of a processor."""
        os.pwrite(cpu, value.to_bytes(8, "little"), register)

    def read(self):
        """Each count over all processors."""
        rows = [(e[0], COUNT + n) for n, e in enumerate(self.events)] + list(ALWAYS)
        return {name: sum(self.get(cpu, register) for cpu in self.cpus) for name, register in rows}

    def stop(self):
        """Leave the counters as they were found, stopped."""
        for cpu, kept in zip(self.cpus, self.kept):
            for n in range(len(self.events)):
                self.put(cpu, SELECT + n, 0)
            self.put(cpu, CONTROL, kept)
            os.close(cpu)


PMU = []  # the one that -p made


class Grid:
    """A capture's every eighth pixel of every eighth row, taken from the
    compositor's buffer without unpacking the rest."""

    def __init__(self, stride, data):
        words = memoryview(data).cast("I")
        wide = stride // 4
        self.cells = [c & 0xffffff for y in range(4, len(words) // wide, 8)
                      for c in words[y * wide + 4:(y + 1) * wide:8]]


def text(path):
    """What a file holds, nothing when it cannot be read."""
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def stat(path):
    """The name and the fields from the state on of a stat file, or None."""
    s = text(path)
    if not s:
        return None
    return s[s.index("(") + 1:s.rindex(")")], s[s.rindex(")") + 2:].split()


def members(group):
    """The processes of a cgroup and those below it."""
    return [int(p) for d, _, _ in os.walk(GROUP + group) for p in text(d + "/cgroup.procs").split()]


def spent(group):
    """The user and system time of the processes of `group` that still run
    and of the children they have waited for, in seconds."""
    rows = [s[1] for s in (stat("/proc/%d/stat" % p) for p in members(group)) if s]
    return [sum(int(w[11]) + int(w[13]) for w in rows) / HZ, sum(int(w[12]) + int(w[14]) for w in rows) / HZ]


def counters(profile):
    """Every count that a start is judged by, as it stands now, with what the
    file `profile` of bkl/ holds when it is named."""
    c = {"t": time.monotonic()}
    c["cpu"] = [int(x) / HZ for x in text("/proc/stat").split("\n", maxsplit=1)[0].split()[1:9]]
    disk = [0] * 5  # reads, their sectors and milliseconds, sectors written, writes
    for line in text("/proc/diskstats").splitlines():
        w = line.split()
        if re.fullmatch(r"disk\d+|sd[a-z]", w[2]):
            disk = [x + int(w[n]) for x, n in zip(disk, (3, 5, 6, 9, 7))]
    c["disk"] = disk
    c["vm"] = {k: int(v) for k, v in (x.split() for x in text("/proc/vmstat").splitlines())}
    for what in ("cpu", "io", "memory"):
        for line in text(GROUP + "run/%s.pressure" % what).splitlines():
            w = line.split()
            c.setdefault("psi", {})[what + " " + w[0]] = int(w[-1].split("=")[1]) / 1e6
    c["usage"] = int((text(GROUP + "run/cpu.stat").split() or [0, 0])[1]) / 1e6
    c["switches"] = {w[0]: int(w[1]) for w in (x.split() for x in text("/proc/stat").splitlines())
                     if w[0] == "ctxt" or w[0].startswith("tlb_shootdown")}
    c["switches"].update({"TLB": sum(int(x) for x in line.split()[1:] if x.isdigit())
                          for line in text("/proc/interrupts").splitlines() if line.split()[:1] == ["TLB:"]})
    c["desk"], own = spent("desk"), os.times()
    c["self"] = [own.user, own.system]
    c["calls"] = {}
    for line in text(BKL + "calls").splitlines()[1:]:
        w = line.split()
        if len(w) >= 7:
            c["calls"][" ".join(w[:2])] = [int(x) for x in w[2:7]]
        elif len(w) == 4 and w[0] in ("syscall", "vector", "ia32", "ioctl"):  # no big lock: no holds and no waits
            c["calls"][" ".join(w[:2])] = [int(x) for x in w[2:4]] + [0] * 3
    c["locks"] = {}
    for line in text("/proc/fs/lockwait").splitlines():
        w = re.match(r"(.+?) \d+ \d+ \d+ (\d+) ", line)
        if w:
            c["locks"][w[1]] = int(w[2])
    c["tick"] = {}
    for line in text(BKL + "tick").splitlines()[1:]:
        w = line.split()
        if len(w) == 5:
            c["tick"][w[0]] = [int(w[1]), int(w[3])]
    for pmu in PMU:
        c["pmu"] = pmu.read()
    if PMU or profile == "nmi":
        c["spin"] = {" ".join(w[1:5]): [int(x) for x in w[5:]] for w in
                     (x.split() for x in text(BKL + "nmi").splitlines()) if len(w) == 8 and w[0] == "spin"}
    if profile:
        c["profile"] = text(BKL + profile)
        c["long"] = text(BKL + "long")
    return c


def less(a, b):
    """The counts `b` less `a`, whose shape is the same."""
    if isinstance(b, dict):
        return {k: d for k, d in ((k, less(a.get(k), v)) for k, v in b.items()) if d not in (0, {}, None)}
    if isinstance(b, list):
        d = [y - x for x, y in zip(a or [0] * len(b), b)]
        return d if any(d) else 0
    return b - (a or 0)


def causes(profile):
    """A profile's samples by entry and by entry with its innermost frames."""
    rows = {}
    for line in profile.splitlines():
        w = line.split()
        if len(w) >= 7 and w[0] != "spin":
            rows[" ".join(w[:-1])] = rows.get(" ".join(w[:-1]), 0) + int(w[-1])
    return rows


def sampled(path, begin, end):
    """What kprof counted between the times `begin` and `end`, in the form of
    bkl/profile."""
    rows, lost, at = [], "0", 0
    for line in text(path).splitlines():
        w = line.split()
        if w[0] != "at":
            rows += [line] if at > begin else []
            continue
        at, lost = float(w[1]), w[2]
        if at > end + 0.1:
            break
    return "\n".join(rows + ["lost " + lost])


def cycles(path, begin, end):
    """What cycles counted between the times `begin` and `end`: each event over
    all processors, scaled from the time it had a counter to the whole."""
    marks, row = [], {}
    for line in text(path).splitlines():
        w = line.split()
        if w[0] == "at":
            row = {}
            marks.append((float(w[1]), int(w[2]), row))
        else:
            row[w[0]] = (float(w[1]), float(w[2]))
    inside = [m for m in marks if begin - 0.1 <= m[0] <= end + 0.1]
    if len(inside) < 2:
        return {}
    (t0, _, a), (t1, processors, b) = inside[0], inside[-1]
    return {k: (v[0] - a[k][0]) / (v[1] - a[k][1]) * (t1 - t0) * processors
            for k, v in b.items() if k in a and v[1] > a[k][1]}


def longest(rows):
    """The oldest hold of the big lock among those that bkl/long sampled at 16
    ms or more, and how many it has, of which it keeps the last 32."""
    found = [line.split() for line in rows.splitlines()]
    found = [w for w in found if len(w) >= 17 and w[0].isdigit() and w[1].isdigit()]
    if not found:
        return None
    w = max(found, key=lambda w: int(w[1]))
    return {"holds": len(found), "ms": int(w[1]) / 1000, "stolen": int(w[2]) / 1000, "name": " ".join(w[6:-10]),
            "entry": " ".join(w[-10:-8]), "at": w[-8:]}


def waits(path, end):
    """The samples of waits up to the time `end`: the thread-seconds of each
    state and place over all threads, those that the threads' waits for the
    disk took, and the main thread of each process by state and place."""
    every, mains, disk, names, line_of, at = {}, {}, 0, [], [], 0
    for line in text(path).splitlines():
        w = line.split()
        if w[0] == "at":
            at = float(w[1])
            if at > end + 0.1:
                break
            disk = int(w[2]) / HZ
            line_of.append({"at": at, "cpu": {}, "main": {}})
            continue
        if w[0] == "names":
            names.append((at, int(w[1]), int(w[2])))
            continue
        if w[0] == "usage":
            line_of[-1]["usage"] = int(w[1]) / 1e6
            continue
        if w[0] == "cpu":
            line_of[-1]["cpu"][w[1]] = [int(x) for x in w[2:7]] + [" ".join(w[7:])]
            continue
        found = re.fullmatch(r"(\d+) (main|all) (\d+) (.*) ([A-Za-z]) (\S*)", line)
        n, what, pid, name, state, place = found.groups()
        if what == "all":
            every[state + " " + place] = every.get(state + " " + place, 0) + int(n) / 10
        else:
            row = mains.setdefault(pid, {"name": name})
            row["name"] = name
            row[state + " " + place] = row.get(state + " " + place, 0) + int(n) / 100
            if line_of:
                line_of[-1]["main"].setdefault(pid, {})[state + " " + place] = int(n)
    return {"all": every, "disk": disk, "mains": mains, "names": names, "line": line_of if names else []}


def program():
    """The program's processes with their times and faults."""
    out = []
    for pid in members("run"):
        s = stat("/proc/%d/stat" % pid)
        if s:
            run = [int(x) / 1e9 for x in text("/proc/%d/schedstat" % pid).split()[:2]]
            out.append({"pid": pid, "name": s[0], "minor": int(s[1][7]), "major": int(s[1][9]),
                        "user": int(s[1][11]) / HZ, "system": int(s[1][12]) / HZ, "threads": int(s[1][17]),
                        "main": run})
    return sorted(out, key=lambda p: -(p["user"] + p["system"]))


def launch(a, env):
    """Start the command as the account, in the cgroup `run`."""
    net = os.open("/proc/%s/ns/net" % text(RUN + "/net").strip(), os.O_RDONLY) if a.n else None

    def child():
        """Take the program's place, outside this process's own group."""
        with open(GROUP + "run/cgroup.procs", "w", encoding="ascii") as f:
            f.write("0")
        if net is not None:
            os.setns(net, os.CLONE_NEWNET)
        os.setsid()
        os.initgroups(USER, GID)
        os.setgid(GID)
        os.setuid(UID)
        os.chdir(HOME)

    with open(OUT + a.tag + ".log", "wb") as log:
        return subprocess.Popen(["/bin/sh", "-c", a.command], env=env, stdin=subprocess.DEVNULL,
                                stdout=log, stderr=log, preexec_fn=child)


def second():
    """The counts that a second of a start is told by: the profile's samples
    by entry alone, the calls, and the pressure."""
    c, rows = counters("profile"), {}
    for line in c["profile"].splitlines():
        w = line.split()
        if len(w) == 7:
            rows[" ".join(w[:2])] = rows.get(" ".join(w[:2]), 0) + int(w[6])
    return {"t": c["t"], "profile": rows, "calls": c["calls"], "psi": c.get("psi", {}), "disk": c["disk"]}


def window(a, desk, before, t0, seconds):
    """Wait for the window; returns its time and every toplevel's. With -k and
    -u each second's counts go to `seconds`."""
    seen, want = {}, re.compile(a.t)
    while time.monotonic() - t0 < a.w:
        desk.wl.dispatch(0.25)
        now = time.monotonic()
        if a.k and a.u and now - t0 >= len(seconds):
            seconds.append(second())
        for h, top in desk.tops.items():
            if before.get(h) is top:  # a closed window's handle is given again
                continue
            seen.setdefault(h, [round(now - t0, 3), "", ""])[1:] = [top["title"], top["app_id"]]
            if (top["title"] or top["app_id"]) and want.search(top["title"] + "\t" + top["app_id"]):
                return now, seen
    return None, seen


def watch(a, desk, t0, first):
    """Follow the picture until it stands still; returns the time of the drawn
    window, its counts and the pictures' times, likeness and colours."""
    frames, marks, last = [], [], None
    still = begin = time.monotonic()
    whole, zoom.Image.of_shm = zoom.Image.of_shm, lambda _f, _w, _h, stride, data, _i: Grid(stride, data)
    try:
        while time.monotonic() < begin + a.m and time.monotonic() - still < a.s:
            now = time.monotonic()
            cells = desk.capture().cells
            if cells != last:
                if last is None or sum(x != y for x, y in zip(cells, last)) > len(cells) // 500:
                    still = now
                    frames.append((round(now - t0, 3), cells))
                    marks.append(counters(a.k))
                last = cells
            time.sleep(0.06)
    finally:
        zoom.Image.of_shm = whole
    like = [(t, sum(x == y for x, y in zip(c, frames[-1][1])) / len(c), len(set(c))) for t, c in frames]
    for (t, same, _), mark in zip(like, marks):
        if same >= 0.9:
            return t, mark, like
    return None, first, like


def close(desk, before):
    """End the program as its close button does, then whatever is left;
    returns how many processes that were."""
    for _ in range(3):
        for h in [h for h, top in desk.tops.items() if before.get(h) is not top]:
            desk.wl.send(h, 5)
        desk.wl.roundtrip()
        end = time.monotonic() + 3
        while time.monotonic() < end and members("run"):
            desk.wl.dispatch(0.2)
    left = len(members("run"))
    with open(GROUP + "run/cgroup.kill", "w", encoding="ascii") as f:
        f.write("1")
    return left


def main():
    """Time the start that the arguments name."""
    ap = argparse.ArgumentParser()
    for flag in "nkixuc":
        ap.add_argument("-" + flag, action="store_true")
    for flag, default in (("w", 90), ("s", 5), ("m", 60)):
        ap.add_argument("-" + flag, type=float, default=default)
    ap.add_argument("-t", default=".")
    ap.add_argument("-p", choices=EVENTS)
    ap.add_argument("tag")
    ap.add_argument("command")
    a = ap.parse_args()
    linux = (a.k or a.i) and not os.path.exists(BKL + "profile")
    a.k = "" if linux else "nmi" if a.i else "profile" if a.k else ""
    if a.k and not os.path.exists(BKL + a.k):
        sys.exit("start: -i: this kernel has no nmi beside its profile")
    env = dict(x.split("=", 1) for x in text(RUN + "/env").split("\0") if "=" in x)
    desk = zoom.Desktop({k: env[k] for k in ("XDG_RUNTIME_DIR", "WAYLAND_DISPLAY")})
    before = dict(desk.tops)
    if a.k:
        with open(BKL + a.k, "w", encoding="ascii") as f:
            f.write("cycles %d" % CYCLES if a.i else "kernel")
        if os.path.exists(BKL + "long"):
            with open(BKL + "long", "w", encoding="ascii") as f:
                f.write("0")
    samplers = {}
    for name, wanted, command in (("waits", a.x, [HERE + "/waits", GROUP + "run"] + ["names"] * a.u), ("kprof", linux, [HERE + "/kprof"] + [str(CYCLES)] * a.i),
                                   ("cycles", a.c, [HERE + "/cycles"])):
        if wanted:
            with open(OUT + a.tag + "." + name, "w", encoding="ascii") as f:
                samplers[name] = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=f)
    if linux or a.c:
        time.sleep(0.5)  # kprof reads the kernel's symbols first
    if a.p:
        PMU.append(Pmu(a.p))
        if os.path.exists(BKL + "nmi"):
            with open(BKL + "nmi", "w", encoding="ascii") as f:
                f.write("spinlocks")
    c0 = counters("")
    t0 = time.monotonic()
    p = launch(a, env)
    seconds = [second()] if a.k and a.u else []
    found, seen = window(a, desk, before, t0, seconds)
    kept = {}
    if a.k == "nmi":  # a read of its table holds the big lock most of a second
        with open(BKL + a.k, "w", encoding="ascii") as f:
            f.write("off")
        first = counters(a.k)
        kept, a.k = {k: first[k] for k in ("profile", "long", "spin") if k in first}, ""
    else:
        first = counters(a.k)
    drawn, last, like = watch(a, desk, t0, first) if found else (None, first, [])
    last.update(kept)
    while PMU:
        PMU.pop().stop()
    for one in samplers.values():
        one.stdin.close()
        one.wait()
    profile, held = last.pop("profile", ""), last.pop("long", "")
    if linux:
        profile = sampled(OUT + a.tag + ".kprof", t0, t0 + (drawn or a.w))
        os.remove(OUT + a.tag + ".kprof")
    spins = last.pop("spin", {})
    for spare in ("profile", "long", "spin"):
        first.pop(spare, None)
    r = {"tag": a.tag, "command": a.command, "kernel": text("/proc/version").strip(), "uptime": t0,
         "shut": a.n, "window": found and round(found - t0, 3), "drawn": drawn, "pictures": like,
         "tops": list(seen.values()), "counts": less(c0, last), "profile": causes(profile), "spins": spins, "cycles": a.i and CYCLES,
         "long": longest(held), "lost": int((re.findall(r"^lost (\d+)", profile, re.M) or [0])[0]), "processes": program()}
    r["seconds"] = [dict(less(x, y), t=y["t"]) for x, y in zip(seconds, seconds[1:])]
    if a.c:
        r["cycles"] = cycles(OUT + a.tag + ".cycles", t0, t0 + (drawn or a.w))
        os.remove(OUT + a.tag + ".cycles")
    if a.x:
        r["waits"] = waits(OUT + a.tag + ".waits", t0 + (drawn or a.w))
        os.remove(OUT + a.tag + ".waits")
    with open(OUT + a.tag + ".png", "wb") as f:
        f.write(desk.capture().png())
    r["left"] = close(desk, before)
    p.wait()
    with open(OUT + a.tag + ".json", "w", encoding="ascii") as f:
        json.dump(r, f)
    print("start: %s: window %s s, drawn %s s, %s" % (a.tag, r["window"], drawn, [t[1:] for t in r["tops"]]))
    return 0 if drawn else 1


if __name__ == "__main__":
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    sys.exit(main())
