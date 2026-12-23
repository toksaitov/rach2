#!/usr/bin/env python3
"""hunt.py: start Steam in a row beside busy threads until a window is missing.

Usage: hunt.py [-l THREADS] [-n STARTS] [-w SECONDS]

Each start is one of Steam as `run.sh warm steam` has it, without its counts,
on desk.sh's desktop with labwc's debug log on. Beside it run THREADS busy
loops, six without -l. The sign-in window is missing when Steam's own log has
said for 60 s that it is shown and the compositor has not listed it, or when
SECONDS have passed, 400 without -w. Then nothing is ended: out/missing-N gets what each thread of
Steam, Xwayland and the compositor waits for, their descriptors and the queues
of their sockets, the picture, and the logs of the three. The load is then
stopped, not ended, and the same is read again 30 s later into
out/missing-N-quiet, with the window's name if it has come by then. The
desktop and Steam stay as they are, and `sh desk.sh down` ends them. The same
is read once in a good start, the first, into out/good-1, to compare with.

One line for each start goes to out/hunt.txt. After STARTS, 30 without -n, or
a SIGTERM, or when somebody signs in, all of it is ended. Runs as root.
"""

import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import time

import start
import zoom

STEAM = start.HOME + "/.local/share/Steam/logs/"
SHOWN = re.compile(r"DesktopLoginWindow_uid0-'Sign in.*WasHidden 0")


def alone():
    """Whether no person's account is signed in."""
    out = subprocess.run(["loginctl", "list-sessions", "--no-legend"], capture_output=True, text=True, check=False).stdout
    rows = [line.split() for line in out.splitlines()]
    return not [w for w in rows if len(w) > 2 and int(w[1]) >= 1000 and w[2] != start.USER]


def say(line):
    """Print a line and keep it."""
    line = time.strftime("%H:%M:%S ") + line
    print(line, flush=True)
    with open(start.OUT + "hunt.txt", "a", encoding="utf-8") as f:
        f.write(line + "\n")


def threads(pid):
    """What each thread of a process waits for, and its descriptors."""
    top = "/proc/%d/" % pid
    out = ["== %d %s" % (pid, start.text(top + "cmdline").replace("\0", " ")[:300])]
    for tid in sorted(os.listdir(top + "task"), key=int):
        s = start.stat(top + "task/%s/stat" % tid)
        if s:
            out.append("%s %-16s %s %s, call %s" % (tid, s[0], s[1][0], start.text(top + "task/%s/wchan" % tid),
                                                    start.text(top + "task/%s/syscall" % tid).strip()))
    for fd in sorted(os.listdir(top + "fd"), key=int):
        try:
            to = os.readlink(top + "fd/" + fd)
        except OSError:
            continue
        info = " ".join(start.text(top + "fdinfo/" + fd).split()) if to.startswith("anon_inode") else ""
        out.append("fd %s %s %s" % (fd, to, info))
    return out


def collect(name, since, desk):
    """Keep in out/NAME all that tells what a start waits for, the state of
    the threads and the sockets first."""
    to = start.OUT + name + "/"
    os.makedirs(to, exist_ok=True)
    pids = start.members("run") + start.members("desk")
    for n in range(2):
        with open(to + "sockets.%d" % n, "w", encoding="utf-8") as f:
            for pid in {os.readlink("/proc/%d/ns/net" % p): p for p in pids if os.path.exists("/proc/%d/ns/net" % p)}.values():
                f.write("== the network of %d\n" % pid)
                f.write(subprocess.run(["nsenter", "-t", str(pid), "-n", "ss", "-xanp"], capture_output=True, text=True, check=False).stdout)
        with open(to + "threads.%d" % n, "w", encoding="utf-8") as f:
            for pid in pids:
                try:
                    f.write("\n".join(threads(pid)) + "\n")
                except OSError:
                    f.write("== %d has ended\n" % pid)
        time.sleep(2)
    with open(to + "machine", "w", encoding="utf-8") as f:
        for path in ("loadavg", "meminfo", "pressure/cpu", "pressure/io", "pressure/memory", "diskstats"):
            f.write("== %s\n%s" % (path, start.text("/proc/" + path)))
        f.write(subprocess.run(["dmesg"], capture_output=True, text=True, errors="replace", check=False).stdout)
    for path in [start.RUN + "/x/labwc.log", start.OUT + "hunt.log"] + [STEAM + n for n in os.listdir(STEAM)]:
        if os.path.getmtime(path) >= since:
            shutil.copy(path, to)
    with open(to + "tops", "w", encoding="utf-8") as f:
        f.write("\n".join(repr(t) for t in desk.tops.values()) + "\n")
    with open(to + "picture.png", "wb") as f:
        f.write(desk.capture().png())


def shown(size):
    """Whether Steam's log, of `size` bytes before the start, says since then
    that the sign-in window is shown."""
    try:
        with open(STEAM + "webhelper.txt", "rb") as f:
            f.seek(size if os.fstat(f.fileno()).st_size >= size else 0)
            return bool(SHOWN.search(f.read().decode("utf-8", "replace")))
    except OSError:
        return False


def wait(desk, before, t0, limit, size=None):
    """Wait for the sign-in window; its time, None, or -1 when somebody
    signed in. With `size`, no longer than 60 s after `shown` says yes."""
    look, said = t0 + 5, None
    while time.monotonic() - t0 < limit:
        desk.wl.dispatch(0.25)
        for h, top in desk.tops.items():
            if before.get(h) is not top and re.search("Sign in", top["title"]):
                return time.monotonic() - t0
        if time.monotonic() > look:
            look += 5
            if not alone():
                return -1
            if said is None and size is not None and shown(size):
                said = time.monotonic()
        if said and time.monotonic() - said > 60:
            say("Steam's log has the window shown at %.0f s" % (said - t0))
            break
    return None


def hunt(a, load):
    """The starts. Sets `a.missing` once a window is missing, after which
    nothing is ended, by a fault of this program either."""
    env = dict(x.split("=", 1) for x in start.text(start.RUN + "/env").split("\0") if "=" in x)
    desk = zoom.Desktop({k: env[k] for k in ("XDG_RUNTIME_DIR", "WAYLAND_DISPLAY")})
    args = argparse.Namespace(n=False, tag="hunt", command="steam")
    for n in range(1, a.n + 1):
        if not alone():
            say("somebody is signed in: stopped")
            return
        before, since, t0 = dict(desk.tops), time.time(), time.monotonic()
        size = os.path.getsize(STEAM + "webhelper.txt")
        p = start.launch(args, env)
        at = wait(desk, before, t0, a.w, size)
        if at == -1:
            say("somebody signed in: stopped")
            return
        if at is None:
            a.missing = True
            signal.signal(signal.SIGTERM, signal.SIG_IGN)
            say("start %d: NO WINDOW after %d s, windows %s" % (n, time.monotonic() - t0, [t["title"] for t in desk.tops.values()]))
            collect("missing-%d" % n, since, desk)
            for q in load:
                q.send_signal(signal.SIGSTOP)
            at = wait(desk, before, time.monotonic(), 30)
            say("start %d: 30 s without the load: %s" % (n, "the window came" if at else "still none"))
            collect("missing-%d-quiet" % n, since, desk)
            return
        time.sleep(2)
        say("start %d: window after %.1f s, load %s, %d byte values in the picture"
            % (n, at, start.text("/proc/loadavg").split()[0], len(set(desk.capture().rgb))))
        if n == 1 and not os.path.exists(start.OUT + "good-1"):
            collect("good-1", since, desk)
        start.close(desk, before)
        p.wait()
        time.sleep(1)


def main():
    """Set up the desktop and the load, hunt, and end both unless a window
    was missing."""
    ap = argparse.ArgumentParser()
    ap.add_argument("-l", type=int, default=6)
    ap.add_argument("-n", type=int, default=30)
    ap.add_argument("-w", type=float, default=400)
    a = ap.parse_args()
    a.missing = False
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    if not alone():
        sys.exit("hunt: somebody is signed in")
    here = start.HERE + "/"
    load = []
    try:
        subprocess.run(["sh", here + "desk.sh", "up"], env=dict(os.environ, START_DEBUG="1"), check=True)
        load = [subprocess.Popen(["sh", "-c", "while :; do :; done"], start_new_session=True) for _ in range(a.l)]
        hunt(a, load)
    finally:
        if a.missing:
            say("everything is left as it is; the load is stopped: %s" % " ".join(str(q.pid) for q in load))
        else:
            for q in load:
                q.kill()
            subprocess.run(["sh", here + "desk.sh", "down"], check=False)
    return 1 if a.missing else 0


if __name__ == "__main__":
    sys.exit(main())
