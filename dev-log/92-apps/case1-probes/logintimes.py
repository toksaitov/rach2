#!/usr/bin/python3 -I
"""logintimes.py OUT LOG: the times of a case 1's logins, by part of the case.

OUT is accept.sh's directory, whose ssh.log has a line `START END STATUS` for
each login, in seconds of the epoch, and LOG is what accept.sh printed. The
part before the filler and the part from it on are told apart by LOG's lines
of the case's begin and of the filler's second. Prints, for each part and for
both, the logins' count, those that failed, the median, the longest with its
time in UTC+6, and how many took over 1, 2 and 3 s."""

import re
import sys
import time


def row(name, logins):
    if not logins:
        print("%-18s no login" % name)
        return
    took = sorted(e - s for s, e, _ in logins)
    s, e, _ = max(logins, key=lambda x: x[1] - x[0])
    print("%-18s %d logins, %d failed, median %.2f s, longest %.2f s at %s, over 1, 2, 3 s: %d, %d, %d"
          % (name, len(logins), sum(rc != 0 for _, _, rc in logins), took[len(took) // 2], e - s,
             time.strftime("%H:%M:%S", time.gmtime(s + 6 * 3600)),
             *(sum(t > bound for t in took) for bound in (1, 2, 3))))


def main():
    out, text = sys.argv[1], open(sys.argv[2], errors="replace").read()
    begin = re.search(r"case 1 workload: begin at (\S+ \S+) ([+-])(\d\d)(\d\d)", text)
    if not begin:
        sys.exit("logintimes: no case 1 in " + sys.argv[2])
    offset = (int(begin[3]) * 3600 + int(begin[4]) * 60) * (1 if begin[2] == "+" else -1)
    start = time.mktime(time.strptime(begin[1], "%Y-%m-%d %H:%M:%S")) - time.timezone - offset
    filler = re.search(r"case 1: from (\d+) s: \d+ MiB in a tmpfs", text)
    end = re.search(r"case 1 workload: (?:PASS|FAIL).*?\b(\d+) s; alive", text)
    last = start + int(end[1]) if end else 1e12
    logins = []
    for line in open(out + "/ssh.log"):
        f = line.split()
        if len(f) == 3 and start <= float(f[0]) < last:
            logins.append((float(f[0]), float(f[1]), int(f[2])))
    turn = start + int(filler[1]) if filler else 1e12
    row("before the filler", [x for x in logins if x[0] < turn])
    row("from the filler on", [x for x in logins if x[0] >= turn])
    row("the whole case", logins)


main()
