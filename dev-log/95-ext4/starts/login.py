#!/usr/bin/env python3
"""login.py: wait for the desktop of the account `test` and say when it was drawn.

It runs as root in the guest from before the login on, and prints

    login: MOST WHOLE READS SECTORS MILLISECONDS WRITES SECTORS

MOST and WHOLE are the seconds from the start of the session, as logind notes
it, to the first picture that nine tenths and 199 of 200 of the last one's
points have; the rest is what the disk did up to the second. The picture is
the last once it has stood still for 4 s.
"""

import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
import start  # noqa: E402  pylint: disable=wrong-import-position
import zoom  # noqa: E402  pylint: disable=wrong-import-position

RUN = "/run/user/1000"
STILL = 4


def says(*words):
    """What a program prints."""
    return subprocess.run(words, stdout=subprocess.PIPE, text=True, check=False).stdout


def disk():
    """The disk's reads, their sectors and milliseconds, writes and sectors written."""
    reads, sectors, took, written, writes = start.counters("")["disk"]
    return reads, sectors, took, writes, written


def desktop():
    """The connection to the account's compositor, once it runs."""
    while True:
        names = os.listdir(RUN) if says("pgrep", "-u", "test", "labwc") and os.path.isdir(RUN) else []
        for name in names:
            if name.startswith("wayland-") and not name.endswith(".lock"):
                try:
                    return zoom.Desktop({"XDG_RUNTIME_DIR": RUN, "WAYLAND_DISPLAY": name})
                except OSError:
                    pass
        time.sleep(0.02)


def begun():
    """When the session started, on the monotonic clock."""
    lines = says(*("journalctl", "-b", "-o", "short-monotonic", "--no-hostname", "-u", "systemd-logind"),
                 *("-g", "of user 'test' with class 'user' and type 'wayland'"))
    return float(lines.strip().splitlines()[-1].split("]")[0].strip("[ "))


def main():
    """Follow the picture to its end and print the line."""
    before, desk = disk(), desktop()
    zoom.Image.of_shm = lambda _f, _w, _h, stride, data, _i: start.Grid(stride, data)
    frames, still = [], time.monotonic()
    while time.monotonic() - still < STILL:
        now, cells = time.monotonic(), desk.capture().cells
        if not frames or sum(x != y for x, y in zip(cells, frames[-1][1])) > len(cells) // 500:
            still = now
            frames.append((now, cells, disk()))
        time.sleep(0.05)
    last, found = frames[-1][1], {}
    for at, cells, did in frames:
        same = sum(x == y for x, y in zip(cells, last)) / len(cells)
        for want in (0.9, 0.995):
            if same >= want:
                found.setdefault(want, (at, did))
    (most, _), (whole, did), since = found[0.9], found[0.995], begun()
    print("login: %.3f %.3f" % (most - since, whole - since), *(y - x for x, y in zip(before, did)))


if __name__ == "__main__":
    main()
