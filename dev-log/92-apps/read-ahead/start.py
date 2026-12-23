# start.py: start a program from its menu entry in the desktop of the account
# test, and say when its window came, when its picture settled, and what the
# disk read for it.
#
#   python3 start.py NAME ENTRY [SETTLE]
#
# Runs as root in the guest, with zoom.py and spawn.py beside it. ENTRY is the
# file name of a menu entry; its Exec line runs with the panel's environment
# in the account's systemd manager, as the menu runs it. The window is the
# first new toplevel. The picture has settled at the first look from which on
# no look differs from the last one in more than one pixel of 200; the looks
# are ten a second and end when SETTLE seconds, 4 when not given, passed with
# no such change, or 60 s after the window. The top 40 rows, the panel with
# its clock, are left out. It prints one line of tab-separated fields: NAME,
# the seconds to the window and to the settled picture, the MiB that the disks
# read until each, and the processor seconds of the program's group until the
# picture settled. The program is closed and its unit stopped before it ends.

import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zoom  # noqa: E402 # beside this file, found by the path above

HERE = os.path.dirname(os.path.abspath(__file__))
PYTHON = sys.executable
STEP = 211  # a prime, so that the samples of the rows are of every column
PANEL = 40


class Desk(zoom.Desktop):
    """zoom.py's desktop, whose copy of the screen is a sample of its bytes."""

    def sample(self):
        """Give every STEPth pixel under the panel, as one byte each."""
        self.taken = None
        image, zoom.Image.of_shm = zoom.Image.of_shm, self._take
        try:
            self.capture()
        finally:
            zoom.Image.of_shm = image
        return self.taken

    def _take(self, _fmt, _width, _height, stride, data, _inverted):
        """Keep the green byte of the sampled pixels."""
        self.taken = data[PANEL * stride + 1::4 * STEP]


def differs(a, b):
    """Say whether more than one sample of 200 differs."""
    return len(a) != len(b) or sum(x != y for x, y in zip(a, b)) * 200 > len(a)


def disk_mib():
    """Give the MiB that the whole disks have read since the boot."""
    total, disk = 0, None
    with open("/proc/diskstats") as f:
        for line in f:
            field = line.split()
            if field[2].startswith("loop") or (disk and field[2].startswith(disk)):
                continue
            disk = field[2]
            total += int(field[5])
    return total / 2048


def cpu_seconds(group):
    """Give the processor seconds of the control group, 0 when it is gone."""
    try:
        with open(group + "/cpu.stat") as f:
            return int(re.search(r"usage_usec (\d+)", f.read()).group(1)) / 1e6
    except (OSError, AttributeError):
        return 0.0


def panel():
    """Give the environment of the account's panel, as bytes and by name."""
    pid = subprocess.run(["pgrep", "-o", "-u", "test", "xfce4-panel"],
                         capture_output=True, text=True, check=True).stdout.strip()
    with open("/proc/%s/environ" % pid, "rb") as f:
        raw = f.read()
    return raw, dict(os.fsdecode(e).split("=", 1) for e in raw.split(b"\0") if b"=" in e)


def command(entry, env):
    """Give the Exec line of the menu entry, without its field codes."""
    dirs = [env.get("XDG_DATA_HOME") or env["HOME"] + "/.local/share"]
    for top in dirs + env["XDG_DATA_DIRS"].split(":"):
        try:
            with open("%s/applications/%s" % (top, entry)) as f:
                text = f.read().split("[Desktop Entry]", 1)[1].split("\n[", 1)[0]
        except OSError:
            continue
        line = re.search(r"^Exec=(.*)$", text, re.M).group(1)
        return re.sub(r" *%[a-zA-Z]", "", line)
    sys.exit("start: no menu entry %s" % entry)


def manager(*words):
    """Run systemctl on the account's manager."""
    return subprocess.run(["systemctl", "--user", "-M", "test@"] + list(words),
                          capture_output=True, text=True).stdout.strip()


def main():
    """Start the program, watch it and end it."""
    if len(sys.argv) not in (3, 4):
        sys.exit("usage: start.py NAME ENTRY [SETTLE]")
    name, entry = sys.argv[1:3]
    settle = float(sys.argv[3]) if len(sys.argv) == 4 else 4.0
    raw, env = panel()
    line = command(entry, env)
    unit = "study-%s.service" % name
    with open("/tmp/study/env", "wb") as f:
        f.write(raw)
    with open("/tmp/study/%s.log" % name, "w") as f:
        os.fchmod(f.fileno(), 0o666)
    os.chmod("/tmp/study/env", 0o644)
    desk = Desk(env)
    desk.toplevels(0.2)
    before = set(desk.tops)
    manager("reset-failed", unit)
    read, begin = disk_mib(), time.monotonic()
    subprocess.run(["systemd-run", "-q", "--user", "-M", "test@", "--unit=" + unit, "--collect",
                    "-p", "ExitType=cgroup", "-p", "TimeoutStopSec=5", "--", PYTHON,
                    HERE + "/spawn.py", "/tmp/study/env", "/tmp/study/%s.log" % name, line], check=True)
    group = "/sys/fs/cgroup" + manager("show", unit, "-p", "ControlGroup", "--value")
    while not set(desk.tops) - before:
        desk.toplevels(0.02)
        if time.monotonic() - begin > 120:
            manager("stop", unit)
            sys.exit("start: %s: no window after 120 s" % name)
    window, window_read = time.monotonic() - begin, disk_mib() - read
    looks = []
    changed = window
    while True:
        now = time.monotonic() - begin
        looks.append((now, desk.sample(), disk_mib() - read, cpu_seconds(group)))
        if len(looks) > 1 and differs(looks[-2][1], looks[-1][1]):
            changed = now
        if now - max(changed, window) > settle or now - window > 60:
            break
        desk.toplevels(max(0.0, begin + now + 0.1 - time.monotonic()))
    last = looks[-1][1]
    drawn = looks[-1]
    for look in reversed(looks):
        if differs(look[1], last):
            break
        drawn = look
    print("%s\t%.2f\t%.2f\t%.1f\t%.1f\t%.2f" %
          (name, window, drawn[0], window_read, drawn[2], drawn[3]), flush=True)
    for handle in set(desk.tops) - before:
        desk.wl.send(handle, 5)  # close
    desk.wl.roundtrip()
    end = time.monotonic() + 3
    while time.monotonic() < end and set(desk.tops) - before:
        desk.toplevels(0.1)
    manager("stop", unit)
    desk.close()


if __name__ == "__main__":
    main()
