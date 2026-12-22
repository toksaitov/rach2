"""births.py [SECONDS [LOOK_MS]]: which processes came and went, by parent and name.

Run as root on the machine under test: python3 -I births.py > births.log.
Every LOOK_MS, 25 unless given, it reads the last pid made from /proc/loadavg
and looks once at each pid that the look before found new, so at an age of
one to two looks, by when a new process has mostly execed and has its own
name. Every SECONDS, 30 unless given, it prints `@ REALTIME READ_MS NEW
THREADS MISSED`, READ_MS its own time on the processor, NEW the processes it
saw, THREADS the threads and MISSED the pids gone before it looked, and then
a line `COUNT PARENT > NAME` for each pair, the commonest 40."""

import collections
import os
import sys
import time


def look(pid):
    """The name, the thread group and the parent's pid of a pid, or None."""
    try:
        fd = os.open("/proc/%d/status" % pid, os.O_RDONLY)
    except OSError:
        return None
    try:
        text = os.read(fd, 400).decode("ascii", "replace")
    except OSError:
        return None
    finally:
        os.close(fd)
    field = dict(line.split(":\t", 1) for line in text.split("\n") if ":\t" in line)
    try:
        return field["Name"].replace(" ", "_"), int(field["Tgid"]), int(field["PPid"])
    except KeyError:
        return None


def last_pid():
    """The last pid made."""
    fd = os.open("/proc/loadavg", os.O_RDONLY)
    text = os.read(fd, 100)
    os.close(fd)
    return int(text.rsplit(None, 1)[1])


def main():
    step = float(sys.argv[1]) if len(sys.argv) > 1 else 30.0
    nap = float(sys.argv[2]) / 1000 if len(sys.argv) > 2 else 0.025
    most = int(open("/proc/sys/kernel/pid_max").read())
    seen = ready = last_pid()
    pairs, parents, new, threads, missed = collections.Counter(), {}, 0, 0, 0
    due, spent = time.monotonic() + step, time.process_time()
    while True:
        time.sleep(nap)
        while seen != ready:
            seen = seen + 1 if seen < most else 1
            it = look(seen)
            if it is None:
                missed += 1
            elif it[1] != seen:
                threads += 1
            else:
                new += 1
                if it[2] not in parents:
                    parent = look(it[2])
                    parents[it[2]] = parent[0] if parent else "gone"
                pairs[parents[it[2]], it[0]] += 1
        ready = last_pid()
        if time.monotonic() >= due:
            now = time.process_time()
            print("@ %.3f %.0f %d %d %d" % (time.time(), (now - spent) * 1000, new, threads, missed))
            print("\n".join("%d %s > %s" % (n, a, b) for (a, b), n in pairs.most_common(40)), flush=True)
            pairs.clear()
            parents.clear()
            new = threads = missed = 0
            due, spent = due + step, now


main()
