#!/usr/bin/env python3
"""Time one warm Steam start with the start-profile scripts and keep its waits.

Copy from task/6858 the scripts start.py, waits.c, kprof.c, desk.sh and from
this tree tests/graphics/zoom.py beside this script. Build waits and kprof as
run.sh there does, start the throwaway desktop and run as root:

    python3 trace.py TAG [--names]

The output of start.py goes to out/TAG.json. This also retains the samples
of the waits and the process tree at one-second intervals, even for processes
that have ended before the window. The tree has pids, parents, states, user
and system ticks, wait channels, ELF class and command names. With --names
it uses the later start-profile scripts to follow the removal count on Rach2. The command's arguments
are never collected. No account is signed in to Steam.
"""
import shutil
import sys
import threading
import time

import start


def sample(path, stop):
    """Keep a sample of the throwaway program's process tree each second."""
    classes = {}
    with open(path, "w", encoding="ascii", errors="replace") as out:
        while not stop.is_set():
            print("at %.3f" % time.monotonic(), file=out)
            for pid in start.members("run"):
                proc = "/proc/%d/" % pid
                stat = start.stat(proc + "stat")
                if stat:
                    name, fields = stat
                    key = (pid, name)
                    if key not in classes:
                        try:
                            with open(proc + "exe", "rb") as exe:
                                header = exe.read(5)
                            if header[:4] == b"\x7fELF":
                                classes[key] = {1: "32", 2: "64"}.get(header[4], "?")
                        except (OSError, IndexError):
                            pass
                    print(pid, fields[1], fields[0], fields[11], fields[12],
                          start.text(proc + "wchan").strip() or "-", classes.get(key, "?"), name, file=out)
            out.flush()
            stop.wait(1)


def main():
    """Profile the start and retain the wait sampler's own output."""
    tag = sys.argv[1]
    extra = ["-u"] if "--names" in sys.argv[2:] else []
    waits = start.waits

    def keep(path, end):
        """Retain the sample records before start.py removes them."""
        shutil.copyfile(path, path + ".raw")
        return waits(path, end)

    start.waits = keep
    stop = threading.Event()
    thread = threading.Thread(target=sample, args=(start.OUT + tag + ".tree", stop))
    thread.start()
    sys.argv = ["start.py", "-k", "-x"] + extra + ["-w", "300", "-s", "8", "-t", "Sign in", tag, "steam"]
    try:
        return start.main()
    finally:
        stop.set()
        thread.join()


if __name__ == "__main__":
    sys.exit(main())
