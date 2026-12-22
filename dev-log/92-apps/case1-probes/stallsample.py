"""stallsample.py: the counts that the kernel's stall rule reads, ten times a second.

Run as root on the machine under test, beside memaccept's case 2 or memload's
load: python3 -I stallsample.py > samples. Each line has the monotonic clock,
which is the kernel log's, the machine's full pressure over 10 s and in all, in
microseconds, and the counts of /proc/vmstat named in the first line."""

import time

COUNTS = ("pswpin", "zswpin", "pswpout", "zswpout", "zswpwb", "workingset_refault_file",
          "workingset_refault_anon", "oom_kill", "nr_free_pages")


def main():
    print("mono full10 fullus", *COUNTS, flush=True)
    due = time.monotonic()
    while True:
        at = time.monotonic()
        with open("/proc/vmstat") as f:
            count = dict(line.split() for line in f)
        with open("/proc/pressure/memory") as f:
            full = [line for line in f if line.startswith("full")][0].split()
        print("%.4f" % at, full[1].split("=")[1], full[4].split("=")[1],
              *(count.get(name, "0") for name in COUNTS), flush=True)
        due += 0.1
        time.sleep(max(0, due - time.monotonic()))


main()
