#!/usr/bin/env python3
"""starts.py: task 6875's cold starts of programs, with the disk's command queue
and without it, in turn.

    starts.py OUT DISK KEY BIN ROUNDS NAME=KERNEL,MODE[,WORD]...

The arguments and the guests are turns.py's. Each boot gives a line of OUT's
`starts` for the boot itself, from init's start to the end of systemd's, and for
each program of PROGRAMS, started once, when nothing of it has been read since
the boot: name, round, program, seconds, the disk's reads, and the commands sent
while another was in flight, which are 0 without the queue. A program that
shows a window has none here: it ends once its libraries are loaded, but for
Firefox, which draws a page into a picture. At the end the medians are printed.
"""

import statistics

from turns import Guest, arms, out, rounds, say

PROGRAMS = {
    "thunar": "thunar --version",
    "mousepad": "mousepad --version",
    "firefox": "firefox --headless --screenshot /run/page.png 'data:text/html,<h1>page</h1>'",
}
# The disk's reads, and the queued commands sent while another was in flight.
COUNT = "echo $(awk '$3 == \"disk0\" { print $4 }' /proc/diskstats) $(awk '$1 == \"disk-queued-beside\" { print $2 }' /proc/disk)"
guests, rows = [Guest(*a) for a in arms], []
try:
    for r in range(1, int(rounds) + 1):
        for g in guests:
            g.start(ready=False)
            g.ssh("systemctl is-system-running --wait", 180)
            times = dict(l.split("=") for l in g.ssh(
                "systemctl show -p UserspaceTimestampMonotonic -p FinishTimestampMonotonic")[1].splitlines())
            took = (int(times["FinishTimestampMonotonic"]) - int(times["UserspaceTimestampMonotonic"])) / 1e6
            now = g.ssh(COUNT)[1].split()
            rows.append((g.name, r, "boot", took, int(now[0]), int(now[1])))
            text = "cd /root; export HOME=/root; "
            for name, command in PROGRAMS.items():
                text += (f"sleep 1; a=$({COUNT}); s=$(date +%s%N); {command} > /dev/null 2>&1; e=$(date +%s%N); "
                         f"echo {name} $s $e $a $({COUNT}); ")
            for l in g.ssh(text, 300)[1].splitlines():
                w = l.split()
                rows.append((g.name, r, w[0], (int(w[2]) - int(w[1])) / 1e9, int(w[5]) - int(w[3]), int(w[6]) - int(w[4])))
            g.stop()
            for row in rows:
                if row[0] == g.name and row[1] == r:
                    say("{} {} {} {:.3f} {} {}".format(*row), "starts")
        guests.reverse()
finally:
    for g in guests:
        g.stop()
for what in ["boot", *PROGRAMS]:
    line = f"{what:9}"
    for name, _ in arms:
        t = [x for x in rows if x[0] == name and x[2] == what]
        line += (f"  {name}: {statistics.median(x[3] for x in t):6.2f} s ({min(x[3] for x in t):.2f} to "
                 f"{max(x[3] for x in t):.2f}), {statistics.median(x[4] for x in t):.0f} reads, "
                 f"{statistics.median(x[5] for x in t):.0f} beside")
    say(line)
