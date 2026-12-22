"""stallseconds.py SAMPLES KILL TOUCH [MIB]: the stall rule's seconds, from stallsample.py's.

KILL is the kernel log's time of the line `oom: stall:` and TOUCH that of
memload's `load: touching`; MIB is the machine's memory, the LENOVO's 16245
unless given. The rule reads once a second, so its readings fall whole seconds
before the kill's. For each it prints the pages sent out and read back from swap
in the second before, PROGRESS when they make it one of progress as
STALL_SENT_PART and STALL_PROGRESS_PART of pressure.c say, the machine's full
pressure, the free frames and the file pages read back. The rule's own pressure,
the time in which some processor was full, is not to be read from outside."""

import bisect
import sys

SENT_PART, PROGRESS_PART = 2560, 16


def main():
    with open(sys.argv[1]) as f:
        names, *lines = [line.split() for line in f]
    rows = [[float(word) for word in line] for line in lines]
    clock = [row[0] for row in rows]
    kill, touch = float(sys.argv[2]), float(sys.argv[3])
    least = (int(sys.argv[4]) if len(sys.argv) > 4 else 16245) * 256 // SENT_PART

    def at(when, *wanted):
        """The sum of the counts at a time, between two samples in proportion."""
        i = min(max(bisect.bisect(clock, when), 1), len(clock) - 1)
        part = (when - clock[i - 1]) / (clock[i] - clock[i - 1])
        return sum(rows[i - 1][k] + part * (rows[i][k] - rows[i - 1][k])
                   for k in map(names.index, wanted))

    def sent(when):
        return at(when, "pswpout", "zswpout") - at(when, "zswpwb")

    good = []
    print("second out back free file_back full full10")
    for k in range(int(kill - touch), -1, -1):
        end = kill - k
        out = sent(end) - sent(end - 1)
        back = at(end, "pswpin", "zswpin") - at(end - 1, "pswpin", "zswpin")
        progress = out >= least and out >= PROGRESS_PART * back
        if progress:
            good.append(end - touch)
        print("%.1f %.0f %.0f %.0f %.0f %.0f%% %.1f%s" % (
            end - touch, out, back, at(end, "nr_free_pages"),
            at(end, "workingset_refault_file") - at(end - 1, "workingset_refault_file"),
            (at(end, "fullus") - at(end - 1, "fullus")) / 1e4, at(end, "full10"),
            " PROGRESS" if progress else ""))
    if good:
        print("progress in %d seconds, the first at %.1f, the last at %.1f, at most %.0f s apart" % (
            len(good), good[0], good[-1], max([b - a for a, b in zip(good, good[1:])] or [0])))


main()
