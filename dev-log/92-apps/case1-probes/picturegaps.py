"""picturegaps.py LOG [SINCE UNTIL]: the gaps between new pictures.

LOG is what pictures.py wrote; SINCE and UNTIL bound it in seconds of the
epoch. A gap runs from the start of the client's wait of 0.9 s to the next
picture, so that a clock that draws once a second gives gaps of about 1 s.
Prints their count, median and longest, how many were over 1, 1.5, 2 and 5 s,
and each over 2 s with its time in UTC+6."""

import sys
import time


def main():
    since, until = (float(x) for x in sys.argv[2:4]) if len(sys.argv) > 3 else (0, 1e12)
    lines = [line.split(None, 1) for line in open(sys.argv[1])]
    gaps = []
    for before, this, after in zip(lines, lines[1:], lines[2:]):
        at = float(this[0])
        if this[1].startswith("frame") and before[1].startswith("wait") and since <= at <= until:
            gaps.append((at, float(after[0]) - float(before[0])))
    if not gaps:
        sys.exit("picturegaps: no gap in %s" % sys.argv[1])
    size = sorted(gap for _, gap in gaps)
    print("%d gaps, median %.2f s, longest %.2f s; over 1, 1.5, 2, 5 s: %s" %
          (len(size), size[len(size) // 2], size[-1],
           ", ".join(str(sum(gap > k for gap in size)) for k in (1, 1.5, 2, 5))))
    for at, gap in gaps:
        if gap > 2:
            print(time.strftime("%H:%M:%S", time.gmtime(at + 6 * 3600)), "%.2f s" % gap)


main()
