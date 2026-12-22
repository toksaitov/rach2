# cpu.py: every 30 s, how much of the processor each program used.
#
# Run as root on the machine under test: python3 -I cpu.py [SECONDS] > cpu.log.
# Each round is a line `@ REALTIME UPTIME READ_MS BUSY FORKS`, READ_MS the
# round's own time on the processor, BUSY the processor's use by everything,
# in hundredths of one processor, and FORKS the processes made; then a line
# `USE NAME COUNT` for each name that used one hundredth or more, COUNT the
# processes that have it. `ended` is what BUSY holds and no process alive at
# the round's end accounts for: programs that came and went, and interrupts.
# Last comes a line `reaped USE NAME` for each name whose processes waited for
# children that had used one hundredth or more, those children's own among it.

import os
import sys
import time

HZ = os.sysconf("SC_CLK_TCK")


def usage():
    """The ticks each live process has used, by its pid and start time."""
    out = {}
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open("/proc/%s/stat" % pid) as f:
                stat = f.read()
        except OSError:
            continue
        end = stat.rfind(")")
        field = stat[end + 2:].split()
        name = stat[stat.find("(") + 1:end].replace(" ", "_")
        out[pid, field[19]] = name, int(field[11]) + int(field[12]), int(field[13]) + int(field[14])
    return out


def machine():
    """The ticks every processor was busy, and the processes made."""
    busy = forks = 0
    with open("/proc/stat") as f:
        for line in f:
            field = line.split()
            if field[0] == "cpu":
                n = [int(x) for x in field[1:9]]
                busy = sum(n) - n[3] - n[4]
            elif field[0] == "processes":
                forks = int(field[1])
    return busy, forks


def main():
    step = float(sys.argv[1]) if len(sys.argv) > 1 else 30.0
    last, (busy, forks) = usage(), machine()
    then = due = time.monotonic()
    while True:
        due += step
        time.sleep(max(0, due - time.monotonic()))
        spent = time.process_time()
        now, (busy1, forks1) = usage(), machine()
        at = time.monotonic()
        scale = 100.0 / HZ / (at - then)
        used, count, reaped = {}, {}, {}
        for key, (name, ticks, children) in now.items():
            was = last.get(key, (0, 0, 0))
            used[name] = used.get(name, 0) + ticks - was[1]
            reaped[name] = reaped.get(name, 0) + children - was[2]
            count[name] = count.get(name, 0) + 1
        with open("/proc/uptime") as f:
            up = f.read().split()[0]
        used["ended"] = max(0, busy1 - busy - sum(used.values()))
        lines = ["%.0f %s %d" % (used[n] * scale, n, count.get(n, 0))
                 for n in sorted(used, key=used.get, reverse=True)
                 if used[n] * scale >= 1]
        lines += ["reaped %.0f %s" % (reaped[n] * scale, n)
                  for n in sorted(reaped, key=reaped.get, reverse=True) if reaped[n] * scale >= 1]
        spent = (time.process_time() - spent) * 1000
        print("@ %.3f %s %.0f %.0f %d" % (time.time(), up, spent,
              (busy1 - busy) * scale, forks1 - forks))
        print("\n".join(lines), flush=True)
        last, busy, forks, then = now, busy1, forks1, at


main()
