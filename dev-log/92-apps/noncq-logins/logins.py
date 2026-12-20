# logins.py SERIAL.LOG: from the console of a U23 run on a kernel with
# trace.patch, the medians of each kind of a login's process that ended from
# 75 s after the first kill, 45 s into the second runaway, to the second
# kill: life, the disk reads it waited for alone and their total and queued
# ms, major faults, the ms throttled and reclaiming, and the faults that read
# around with the runs they started, which a trace without the counters of
# filemap.c leaves out. The sshd-session whose pid is one below
# an sshd-auth's is that login's monitor; the others are the users'.
import re
import statistics
import sys

EXIT = re.compile(
    r"dbg: exit: (\d+) (\S+) life (\d+) cpu \d+ rq \d+ io (\d+)/(\d+) q (\d+) "
    r"take \d+ lock \d+/\d+ recl \d+/(\d+) thr \d+/(\d+) swr \d+/\d+ bkl \d+ "
    r"maj (\d+) min \d+(?: around (\d+)/(\d+))?")
NAMES = ("life", "io", "io_ms", "q", "recl", "thr", "maj", "around", "runs")
kills, rows = [], []
for line in open(sys.argv[1], errors="replace"):
    m = re.match(r"<\d>\[\s*([\d.]+)\] (.*)", line.strip())
    if not m:
        continue
    t, msg = float(m.group(1)), m.group(2)
    if "oom: killed pid" in msg:
        kills.append(t)
    e = EXIT.match(msg)
    if e:
        g = e.groups()
        row = dict(zip(NAMES, [int(x or -1) for x in g[2:]]))
        row.update(t=t, pid=int(g[0]), comm=g[1])
        rows.append(row)
a, b = kills[0] + 75, kills[1]
w = [r for r in rows if a <= r["t"] <= b]
auth = set(r["pid"] for r in w if r["comm"] == "sshd-auth")


def kind(r):
    if r["comm"] == "sshd-session":
        return "monitor" if r["pid"] + 1 in auth else "session"
    return r["comm"]


print("from %.0f s to %.0f s of uptime" % (a, b))
for k in ("monitor", "sshd-auth", "session", "unix_chkpwd", "bash"):
    v = [r for r in w if kind(r) == k]
    if v:
        med = dict((n, statistics.median([r[n] for r in v])) for n in NAMES)
        around = "-" if med["around"] < 0 else "%.0f/%.0f" % (med["around"], med["runs"])
        print("%-11s %2d: life %4.0f ms, waits %3.0f, %3.0f ms, queued %3.0f ms, "
              "maj %3.0f, thr %3.0f ms, recl %3.0f ms, around %s"
              % ((k, len(v)) + tuple(med[n] for n in ("life", "io", "io_ms", "q", "maj", "thr", "recl")) + (around,)))
